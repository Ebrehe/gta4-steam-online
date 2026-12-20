// Voice chat for 1.2.0.59. 1.2 still has the game's voice UI (talking icon, the pause menu's
// Microphone switch, the match's Voice option) and the game's own decision who hears whom, but no
// voice transport. We open that UI with four small patches and carry our Opus voice
// (sdk/src/core/opusvoice.cpp: WASAPI, Opus 48 kHz, jitter buffer) on a Steam channel of its own:
//   - who hears whom is the game's: 0x489D00 keeps the talker list (0x14E6EC4) up to date every frame
//     with the match's Voice option, teams, phone calls and mutes; we send to and accept voice from
//     exactly the remote talkers in that list, at full volume;
//   - the game's talking icon (talker +0x70, a countdown) is set while a talker's packets arrive.
// Settings are in the window on F1 (games/gtaiv/src/gtaiv_voice_window.cpp, shared with 1.0.8.0).
#include <windows.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/opusvoice.h"
#include "gtaiv12.h"
#include "gtaiv_voice.h"
#include "settings.h"

// The SDK files log through xls::LogWrite: into our log, info and above.
namespace xls {
namespace {
LogLevel g_level = LogLevel::Info;
}
void LogInit(const std::wstring&, LogLevel level, bool) { g_level = level; }
void LogShutdown() {}
void LogSetLevel(LogLevel level) { g_level = level; }
LogLevel LogGetLevel() { return g_level; }
void LogWrite(LogLevel level, const char* format, ...) {
    if (level == LogLevel::Off || level > g_level) return;
    char text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    Log("%s", text);
}
// config.cpp's name lookups of the SPA (achievements / leaderboards): none in 1.2.
bool ExtAchievementName(unsigned int, std::string*) { return false; }
bool ExtLeaderboardName(unsigned int, std::string*) { return false; }
}  // namespace xls

namespace {

namespace voice = xls::opusvoice;

// Game data (RVAs in 1.2.0.59).
constexpr uint32_t kNetGame = 0x13F5EB0;        // byte: in a network game
constexpr uint32_t kPlayersReady = 0x14E7790;   // byte, bit 0: the player list below is valid
constexpr uint32_t kPlayers = 0x14E6EC4;        // talker*[32], kept by the game (0x489D00)
constexpr uint32_t kPlayerCount = 0x14E6F40;
constexpr uint32_t kLocalPlayer = 0x14E6F44;    // netPlayer*
constexpr uint32_t kMicPref = 0xD60ED0;         // dword, the pause menu's Audio > Microphone
// Talker: +0x40 gamer handle (8 bytes), +0x70 talking countdown, +0x74 may talk, +0x78 peer
// (+0x08 IPv4 host order, +0x0C port).

// Patches that open the voice UI: "a headset is there" (0x489EA4 and 0x489F98 push 0 -> push 1),
// "voice is allowed" (0x489E61 setnz -> mov 1), and the talking query 0x4884E0 -> ours.
constexpr uint32_t kHeadsetPushA = 0x89EA4, kHeadsetPushB = 0x89F98, kVoiceAllowed = 0x89E61, kIsTalking = 0x884E0;

uint8_t* Base() { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)); }
template <class T>
T& At(uintptr_t p, uint32_t off) { return *reinterpret_cast<T*>(p + off); }

bool Same(uint32_t rva, const uint8_t* bytes, size_t n) { return memcmp(Base() + rva, bytes, n) == 0; }

bool Write(uint32_t rva, const void* bytes, size_t n) {
    uint8_t* at = Base() + rva;
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

bool g_installed = false;

// The game asks whether the gamer with this handle is talking (its icons): our countdown.
bool __fastcall Hook_IsGamerTalking(void*, void*, const uint32_t* handle) {
    uint8_t* b = Base();
    if (!(b[kPlayersReady] & 1) || !handle) return false;
    uint32_t count = At<uint32_t>(uintptr_t(b), kPlayerCount);
    for (uint32_t i = 0; i < count && i < 32; ++i) {
        uintptr_t p = At<uintptr_t>(uintptr_t(b), kPlayers + i * 4);
        if (p && At<uint32_t>(p, 0x40) == handle[0] && At<uint32_t>(p, 0x44) == handle[1]) return At<int32_t>(p, 0x70) > 0;
    }
    return false;
}

// Shared between the game thread (VoiceTick, writer) and the voice thread.
struct Peer {
    uint64_t id;
    float gain;  // always 1: the game's list already decides who is heard
};
std::mutex g_lock;
std::vector<Peer> g_peers;
bool g_sendAllowed = false;
bool g_wantCapture = false;  // in a network game with someone to talk to
volatile LONG g_lastSent = 0;  // GetTickCount() of our last frame out

// Diagnostics, logged every 5 s by the voice thread while there is anything to report.
std::atomic<uint32_t> g_rxFrames{0}, g_rxIgnored{0}, g_rxBad{0};
std::set<uint64_t> g_heard;  // voice thread only

void Receive(uint64_t from, const uint8_t* data, int len) {
    if (!voice::IsFrame(data, len)) {
        ++g_rxBad;
        return;
    }
    float gain = -1.0f;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (const Peer& p : g_peers)
            if (p.id == from) gain = p.gain;
    }
    if (g_heard.insert(from).second)
        Log("voice: first voice packet from %llu%s", from, gain < 0.0f ? " (not in the game's talker list: ignored)" : "");
    if (gain < 0.0f) {
        ++g_rxIgnored;
        return;
    }
    ++g_rxFrames;
    voice::Submit(from, data, len);
    voice::SetTalkerGain(from, gain);
}

DWORD WINAPI VoiceThread(void*) {
    std::vector<uint8_t> frame;
    std::vector<Peer> peers;
    std::set<uint64_t> talkers;
    uint32_t sent = 0, logged = 0;
    bool capturing = false;
    for (;;) {
        bool allowed, want;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            peers = g_peers;
            allowed = g_sendAllowed;
            want = g_wantCapture;
        }
        if (want != capturing) {  // here, not on the game thread: stopping joins the capture thread
            capturing = want;
            if (capturing) voice::StartCapture();
            else voice::StopCapture();
            Log("voice: microphone %s", capturing ? "open (another player is in the game)" : "closed");
        }
        while (voice::PopFrame(frame)) {
            if (!allowed || peers.empty()) continue;
            for (const Peer& p : peers) TunnelVoiceSend(p.id, frame.data(), static_cast<int>(frame.size()));
            InterlockedExchange(&g_lastSent, static_cast<LONG>(GetTickCount()));
            if (++sent == 1 || (sent % 3000 == 0 && logged < 50)) {
                ++logged;
                Log("voice: sending to %u player(s) (%u frames so far)", static_cast<unsigned>(peers.size()), sent);
            }
        }
        TunnelVoiceReceive(Receive);
        // Volumes follow the game; talkers who left go.
        std::set<uint64_t> now;
        for (const Peer& p : peers) {
            now.insert(p.id);
            voice::SetTalkerGain(p.id, p.gain);
        }
        for (uint64_t id : talkers)
            if (!now.count(id)) voice::RemoveTalker(id);
        talkers.swap(now);
        static DWORD lastReport = GetTickCount();
        static uint32_t sentAtReport = 0, reports = 0;
        if (GetTickCount() - lastReport >= 5000) {
            lastReport = GetTickCount();
            voice::Stats st = voice::TakeStats();
            uint32_t rx = g_rxFrames.exchange(0), ign = g_rxIgnored.exchange(0), bad = g_rxBad.exchange(0);
            uint32_t tx = sent - sentAtReport;
            sentAtReport = sent;
            if ((capturing || !peers.empty() || rx || ign || st.decoded) && reports < 400) {
                ++reports;
                char list[256] = "";
                size_t used = 0;
                for (const Peer& p : peers)
                    if (used < sizeof list - 40) used += sprintf_s(list + used, sizeof list - used, " %llu:%.2f", p.id, p.gain);
                Log("voice: 5 s: talkers %u [%s ], may talk %d, mic %s | captured %u, past the gate %u, gated %u, loudest %.0f dB | "
                    "sent %u | received %u, ignored %u, bad %u, decoded %u, concealed %u, underruns %u, errors %u",
                    static_cast<unsigned>(peers.size()), list, allowed ? 1 : 0, capturing ? "on" : "off", st.captured, st.encoded, st.gated,
                    st.peakDb, tx, rx, ign, bad, st.decoded, st.concealed, st.underruns, st.errors);
            }
        }
        Sleep(10);
    }
}

}  // namespace

void VoiceInstall() {
    if (!g12::Cfg().voice) {
        Log("voice: off ([voice] enabled=0)");
        return;
    }
    const uint8_t pushOld[] = {0x6A, 0x00, 0x6A, 0x01}, pushNew[] = {0x6A, 0x01};
    const uint8_t allowedOld[] = {0x0F, 0x95, 0x44, 0x24, 0x14}, allowedNew[] = {0xC6, 0x44, 0x24, 0x14, 0x01};
    const uint8_t talkingOld[] = {0xF6, 0x81, 0xA8, 0x25, 0x00, 0x00, 0x01};
    if (!Same(kHeadsetPushA, pushOld, 4) || !Same(kHeadsetPushB, pushOld, 4) || !Same(kVoiceAllowed, allowedOld, 5) ||
        !Same(kIsTalking, talkingOld, 7)) {
        Log("voice: the game's voice code is not the 1.2.0.59 code, voice chat off");
        return;
    }
    if (!voice::Enabled()) {
        Log("voice: Opus voice is not built in, voice chat off");
        return;
    }
    uint8_t jmp[5] = {0xE9};
    *reinterpret_cast<int32_t*>(jmp + 1) =
        static_cast<int32_t>(reinterpret_cast<uint8_t*>(&Hook_IsGamerTalking) - (Base() + kIsTalking + 5));
    if (!Write(kHeadsetPushA, pushNew, 2) || !Write(kHeadsetPushB, pushNew, 2) || !Write(kVoiceAllowed, allowedNew, 5) ||
        !Write(kIsTalking, jmp, 5)) {
        Log("voice: could not change the game's code, voice chat off");
        return;
    }
    gtaiv::VoiceSettingsInit(VK_F1);  // loads GTAIV.Steamworks.voice.json, devices, levels; the window thread
    CloseHandle(CreateThread(nullptr, 0, VoiceThread, nullptr, 0, nullptr));
    g_installed = true;
    Log("voice: ready (proximity voice over Steam, F1 opens the voice settings)");
}

// Game thread, every network frame.
void VoiceTick() {
    if (!g_installed) return;
    uintptr_t b = uintptr_t(Base());
    static bool inGame = false, prefWanted = true;
    bool net = At<uint8_t>(b, kNetGame) != 0;
    if (net && !inGame) {
        At<uint32_t>(b, kMicPref) = prefWanted ? 1 : 0;  // the game starts with it off: no Xbox headset
        Log("voice: network game, microphone switch %s", prefWanted ? "on" : "off");
    } else if (net) {
        prefWanted = At<uint32_t>(b, kMicPref) != 0;
    }
    inGame = net;

    std::vector<Peer> peers;
    std::string reasons;  // remote talkers we cannot reach, for the log
    uintptr_t local = 0;
    DWORD now = GetTickCount();
    if (net && (At<uint8_t>(b, kPlayersReady) & 1)) {
        local = At<uintptr_t>(b, kLocalPlayer);
        uint32_t count = At<uint32_t>(b, kPlayerCount);
        for (uint32_t i = 0; i < count && i < 32; ++i) {
            uintptr_t p = At<uintptr_t>(b, kPlayers + i * 4);
            if (!p || p == local) continue;
            uintptr_t peer = At<uintptr_t>(p, 0x78);
            uint32_t ip = peer ? At<uint32_t>(peer, 0x08) : 0;
            uint64_t id = 0;
            if (!peer) reasons += " no-address";
            else if (ip == 0 || ip == 0xFFFFFFFFu || !At<uint16_t>(peer, 0x0C)) reasons += " bad-address";
            else if (!(id = TunnelSteamIdForIp(_byteswap_ulong(ip)))) {
                char t[48];
                sprintf_s(t, " unknown-%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
                reasons += t;
            }
            if (!id) continue;
            peers.push_back({id, 1.0f});
            uint32_t last = voice::TalkerLastPacket(id);
            if (last && now - last < 250) At<int32_t>(p, 0x70) = 300;
        }
    }
    {
        static int lastCount = -1, lastPeers = -1, lastLocal = -1;
        int count = net ? static_cast<int>(At<uint32_t>(b, kPlayerCount)) : -1, nPeers = static_cast<int>(peers.size());
        int localTalk = local ? At<uint8_t>(local, 0x74) : -1;
        static int changes = 0;
        if ((count != lastCount || nPeers != lastPeers || localTalk != lastLocal) && changes < 200) {
            ++changes;
            Log("voice: game talker list %d entr%s (ready %d), %d reachable over Steam%s%s, own may-talk flag %d, mic switch %d",
                count, count == 1 ? "y" : "ies", net ? At<uint8_t>(b, kPlayersReady) & 1 : 0, nPeers,
                reasons.empty() ? "" : ", not reachable:", reasons.c_str(), localTalk, prefWanted ? 1 : 0);
            lastCount = count, lastPeers = nPeers, lastLocal = localTalk;
        }
    }
    bool mayTalk = local && At<uint8_t>(local, 0x74) && prefWanted;
    if (local && mayTalk && now - static_cast<DWORD>(g_lastSent) < 250) At<int32_t>(local, 0x70) = 300;
    bool wantCapture = net && prefWanted && !peers.empty();
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_peers.swap(peers);
        g_sendAllowed = mayTalk;
        g_wantCapture = wantCapture;
    }
}
