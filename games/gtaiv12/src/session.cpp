// Watches over the network session: stuck lobby audio, leaving, pending operations, the joiner's
// session start, hosting again after a session, and a host that closed the game.
#include <cstdlib>

#include "internal.h"
#include "settings.h"

namespace g12 {
namespace {

volatile LONG g_hostStarted = -1;
volatile LONG64 g_hostGone = 0;
volatile LONG g_hostGoneAt = 0;

struct GonePeer {
    unsigned long long id;
    uint32_t ip;  // host order, as in the game's addresses
    DWORD at;
};
SRWLOCK g_goneLock = SRWLOCK_INIT;
GonePeer g_gone[8];
int g_goneCount = 0;

// The endpoint of this peer in the connection manager's list, or null.
uint8_t* FindEndpoint(uint32_t ip) {
    uint8_t* cm = Base() + kConnMgr;
    int guard = 0;
    for (uint8_t* ep = Field<uint8_t*>(cm, kEndpointHead); ep && guard < 64; ep = Field<uint8_t*>(ep, kEndpointNext), ++guard)
        if (Field<uint32_t>(ep, kEndpointPair) == ip || Field<uint32_t>(ep, kEndpointPair + 8) == ip) return ep;
    return nullptr;
}

}  // namespace

// Joining a game in progress left the joiner with the lobby countdown music and no world sound: the
// network scripts (freemode_cr 0x21BAB) play the MP_COUNTDOWN stream with PLAY_STREAM_FRONTEND,
// MUTE_POSITIONED_RADIO(1) and DISABLE_FRONTEND_RADIO, and only the match start sequence (0x22EF3:
// ENABLE_FRONTEND_RADIO, MUTE_POSITIONED_RADIO(0)) undoes it, which a joiner in progress never runs.
// A real countdown lasts under 30 s, so when we are playing (net state 8) and the frontend radio has
// been disabled for 40 s, stop the stream and undo the rest, as that sequence would.
void AudioWatch() {
    static DWORD stuckSince = 0, lastState = ~0u, lastOff = ~0u;
    static LONG logged = 0;
    DWORD now = GetTickCount();
    uint32_t state = NetState();
    uint8_t off = Base()[kFrontendRadioOff];
    if ((state != lastState || off != lastOff) && logged < 300) {
        ++logged;
        Log("audio: net state %u, frontend radio %s", state, off ? "OFF" : "on");
        lastState = state, lastOff = off;
    }
    if (state != 8 || !off) {
        stuckSince = 0;
        return;
    }
    if (!stuckSince) stuckSince = now;
    if (now - stuckSince < 40000) return;
    stuckSince = 0;
    reinterpret_cast<void(__cdecl*)()>(Base() + kStopStream)();
    reinterpret_cast<void(__cdecl*)(int)>(Base() + kMutePositionedRadio)(0);
    Base()[kFrontendRadioOff] = 0;
    Log("audio: lobby countdown audio was stuck while playing; stopped the stream and turned the sound back on");
}

// Leaving a network game: 0x4D18D0 (the network stats manager at 0x2111A58, called while its
// "leave requested" byte +0x54C is set) waits until the manager's pending stats operation ([+0]) has
// finished (byte +0x1A) before it moves the net state on (10 -> 11, 0x47BC60) and tells the others.
// 1.0.8.0 sent those stats through XSessionWriteStats / XSessionFlushStats, which our xlive finished
// at once; 1.2 sends them to Rockstar's servers, which no longer answer, so the host sat in net state
// 10 and the others only noticed it gone a minute after it closed the game. Give the operation 5 s,
// then mark it finished.
void LeaveWatch() {
    static DWORD pendingSince = 0;
    static uint8_t* lastOp = nullptr;
    static LONG logged = 0;
    uint8_t* mgr = Base() + kNetStats;
    uint8_t* op = Field<uint8_t*>(mgr, 0);
    bool leaving = Field<uint8_t>(mgr, 0x54C) != 0;
    bool busy = op && !Field<uint8_t>(op, 0x1A);
    if (op != lastOp && logged < 40) {
        ++logged;
        lastOp = op;
        if (op) Log("leave: stats operation %p (%.60s), finished %u, leave requested %u, net state %u", op, RttiName(op),
                    Field<uint8_t>(op, 0x1A), leaving, NetState());
    }
    if (!leaving || !busy) {
        pendingSince = 0;
        return;
    }
    DWORD now = GetTickCount();
    if (!pendingSince) {
        pendingSince = now;
        Log("leave: leaving waits for stats operation %p (%.60s), net state %u", op, RttiName(op), NetState());
    }
    if (now - pendingSince < 5000) return;
    pendingSince = 0;
    Field<uint8_t>(op, 0x1A) = 1;
    Log("leave: stats operation %p never finished (Rockstar's servers); marked it finished so the game can leave", op);
}

// Joining from the Custom Match list left NETWORK_START_EXTENDED_SEARCH's status (0x2098E00, set to 1
// at 0x47AF7D) at "pending". NETWORK_IS_OPERATION_PENDING (0x47B780) then stays true, and the network
// scripts only call NETWORK_START_SESSION when no operation is pending (races_cr 0xB11F), so the
// joiner never reached net state 10: NETWORK_START_SESSION_SUCCEEDED stayed false, UPLOAD_NET_SCORES
// never finished and the results screen never offered CONTINUE (and the race start sequence, which
// also switches the lobby music off, did not run). Nobody searches while playing in a session: clear it.
void OpPendingWatch() {
    static DWORD pendingSince = 0, lastLog = 0;
    uint32_t state = NetState();
    if (state == 8 && Field<int32_t>(Base() + kExtSearchStatus, 0) == 1) {
        Field<int32_t>(Base() + kExtSearchStatus, 0) = 0;
        Log("session: the lobby list search was still marked pending while playing; cleared it");
    }
    if (state != 8 && state != 10) {
        pendingSince = 0;
        return;
    }
    bool pending = reinterpret_cast<bool(__cdecl*)()>(Base() + kOpPending)();
    DWORD now = GetTickCount();
    if (!pending) {
        if (pendingSince && now - pendingSince >= 5000) Log("session: network operation no longer pending (net state %u)", state);
        pendingSince = 0;
        return;
    }
    if (!pendingSince) pendingSince = now;
    if (now - pendingSince < 5000 || now - lastLog < 15000) return;
    lastLog = now;
    Log("session: a network operation has been pending for %u s in net state %u: host/join %d, list search %d, "
        "search state %d, session op %d",
        (now - pendingSince) / 1000, state, Field<int32_t>(Base() + kHostJoinStatus, 0),
        Field<int32_t>(Base() + kExtSearchStatus, 0), Field<int32_t>(Base() + kSearchState, 0),
        Field<int32_t>(Base() + kSessionOpStatus, 0));
}

// A joiner never reached net state 10 (session started): the race script's client path never called
// NETWORK_START_SESSION, so NETWORK_START_SESSION_SUCCEEDED stayed false, UPLOAD_NET_SCORES never
// finished and the results screen never offered CONTINUE. The host publishes its own session state
// in its Steam lobby (net_tunnel SyncSessionStarted); when the host's session is started and ours has
// not been for 2 s, start ours with NETWORK_START_SESSION's body (0x47BBD0: on a client it only marks
// the start done and moves to net state 9, which the state machine turns into 10).
void SessionSync() {
    static DWORD since = 0;
    static LONG lastHost = -2;
    LONG host = g_hostStarted;
    uint32_t state = NetState();
    if (host != lastHost && Base()[kIsHost] == 0 && state >= 6 && state <= 11) {
        lastHost = host;
        Log("session: host's session %s (our net state %u)", host == 1 ? "started" : host == 0 ? "not started" : "unknown", state);
    }
    if (Base()[kIsHost] || state != 8 || host != 1) {
        since = 0;
        return;
    }
    DWORD now = GetTickCount();
    if (!since) since = now;
    if (now - since < 2000) return;
    since = 0;
    bool ok = reinterpret_cast<bool(__cdecl*)()>(Base() + kStartSession)();
    Log("session: the host's session is started but ours was not; started it (%s), net state now %u", ok ? "ok" : "refused",
        NetState());
}

// Host again: a joiner first asks the host for the session details. 0x6CA3D0 registers the function that
// answers them with the connection manager, but only while the first of 16 detail slots (0x15F36A0,
// 0x1C each) is empty. Leaving a session destroys the connection manager and its registrations
// (registration 0x15F33B4 back to 0) and leaves the slots filled, so a PC that has been in any session
// hosts rooms nobody can join (about 13 s, then "unable to join") until a restart. Empty the slots with
// the game's own 0x6E0A00 (thiscall), as the full network shutdown 0x6CA2C0 does; the game registers
// again in the same frame.
void RenewDetailHandlers() {
    if (!Cfg().hostAgain) return;
    uint8_t* b = Base();
    static int ok = -1;
    if (ok < 0) {
        ok = Hookable(kSlotClear, "558bec83e4f85153568bf157833e00") ? 1 : 0;
        if (!ok) Log("fix: host_again bytes differ, not applied");
    }
    if (!ok || !Field<uint32_t>(b + kDetailSlots, 0) || Field<uint32_t>(b + kDetailLink, 0)) return;
    auto clear = reinterpret_cast<void(__fastcall*)(void*)>(b + kSlotClear);
    for (uint32_t i = 0; i < 16; ++i) clear(b + kDetailSlots + i * kDetailSlotSize);
    Log("fix: host_again: left the last session, rooms hosted from now on can be joined");
}

// Host closed the game (Alt+F4, crash): it sends no goodbye, and the game only notices when its
// connection times out after 60 s (endpoint countdown +0xFC = 60000), so the others sat in a dead
// room. Steam tells us at once when the host leaves its lobby (DirectHostClosedGame, tunnel thread).
// Then take the game's own path for "connection to the other players lost": 0x47E640 with reason 2
// (thiscall, ecx = reason) shows MP_KICK_PEER, sets the kick flag 0x13F5FC3, and the next network
// update leaves the session (net state 14), exactly what the timeout would do a minute later.
void HostGoneTick() {
    LONG64 host = g_hostGone;
    if (!host) return;
    uint32_t state = NetState();
    if (Base()[kIsHost] || state < 6 || state > 10) {  // we are the host now, or no longer in that session
        InterlockedExchange64(&g_hostGone, 0);
        Log("session: host %llu closed the game; nothing to do (net state %u, host %d)", host, state, Base()[kIsHost]);
        return;
    }
    if (GetTickCount() - static_cast<DWORD>(g_hostGoneAt) < 2000) return;  // let a normal leave finish first
    InterlockedExchange64(&g_hostGone, 0);
    if (!Cfg().hostClosed) {
        Log("session: host %llu closed the game; host_closed is off, the game notices in 60 s", host);
        return;
    }
    static int ok = -1;
    if (ok < 0) ok = Hookable(kKickPlayer, "568bf1b9") ? 1 : 0;
    if (!ok) {
        Log("session: host %llu closed the game; kick path not found (bytes differ), the game notices in 60 s", host);
        return;
    }
    Log("session: host %llu closed the game (left its Steam lobby); leaving the room as if the connection timed out", host);
    reinterpret_cast<void(__fastcall*)(uint32_t, uint32_t)>(Base() + kKickPlayer)(kKickPeerLost, 0);
}

// A player closed the game (Alt+F4, crash): it sends no goodbye, so everyone else kept it in the room
// until its connection timed out a minute later. Steam tells us at once when it leaves the lobby
// (DirectPeerLeft, tunnel thread). After 2 s (a normal leave is over by then) run the game's own
// timeout early: set that endpoint's countdown to 0, and the connection manager's next check closes
// its connections as timed out and the session drops the player, exactly as after the 60 s.
void PeerGoneTick() {
    GonePeer due[8];
    int n = 0;
    DWORD now = GetTickCount();
    AcquireSRWLockExclusive(&g_goneLock);
    for (int i = 0; i < g_goneCount;) {
        if (now - g_gone[i].at >= 2000) {
            due[n++] = g_gone[i];
            g_gone[i] = g_gone[--g_goneCount];
        } else {
            ++i;
        }
    }
    ReleaseSRWLockExclusive(&g_goneLock);
    for (int i = 0; i < n; ++i) {
        uint32_t ip = due[i].ip;
        if (!Cfg().playerClosed || !(Base()[kConnMgrFlags] & 1)) continue;
        uint8_t* ep = nullptr;
        __try {
            ep = FindEndpoint(ip);
            if (ep) Field<int32_t>(ep, kEndpointCountdown) = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ep = nullptr;
        }
        if (ep)
            Log("session: player %llu (%u.%u.%u.%u) closed the game (left the Steam lobby); its connection times out now "
                "instead of in 60 s", due[i].id, ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
    }
}

}  // namespace g12

void DirectPeerLeft(unsigned long long id, unsigned ipNet) {
    using namespace g12;
    AcquireSRWLockExclusive(&g_goneLock);
    if (g_goneCount < 8) g_gone[g_goneCount++] = {id, _byteswap_ulong(ipNet), GetTickCount()};
    ReleaseSRWLockExclusive(&g_goneLock);
}

int DirectSessionRole() {
    using namespace g12;
    if (!Base()[kIsHost]) return 0;
    return NetState() == 10 ? 1 : 2;
}

void DirectHostClosedGame(unsigned long long host) {
    InterlockedExchange(&g12::g_hostGoneAt, static_cast<LONG>(GetTickCount()));
    InterlockedExchange64(&g12::g_hostGone, static_cast<LONG64>(host));
}

void DirectHostSessionStarted(int started) { InterlockedExchange(&g12::g_hostStarted, started); }

int DirectCurrentEpisode() {
    using namespace g12;
    int e = Field<int>(Base() + kCurrentEpisode, 0);
    return e >= 0 && e <= 2 ? e : -1;
}
