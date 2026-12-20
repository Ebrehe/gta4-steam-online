// Direct addressing for 1.2.0.59's peer networking.
//
// 1.2 reaches other players through Rockstar's relay / NAT services: a peer address carries a relay
// address and a NAT-mapped address learned from those servers, and connecting to a peer first asks
// the tunneler (rage::netTunneler) to negotiate a route through the relay. The servers are gone, so
// peer addresses are empty, tunnels never complete and the game's own UDP socket is never even
// created. Over the Steam tunnel every player is directly reachable at its synthetic 10.x address, so:
//   1. create the game's main socket (the one the connection manager sends on) ourselves,
//   2. put "10.x.y.z:port" into the local peer address as both mapped and LAN address,
//   3. let the tunneler's address-cache lookup answer every request for such a peer at once, which
//      makes it skip the relay negotiation and connect directly.
#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <intrin.h>

#include "internal.h"

namespace g12 {
namespace {

bool IsSynthetic(uint32_t hostIp) { return (hostIp >> 24) == 10; }

// The main socket's bound port, 0 while it has no handle.
uint16_t MainPort() {
    SOCKET s = Field<SOCKET>(Base() + kMainSocket, 4);
    if (s == INVALID_SOCKET || static_cast<int>(s) < 0) return 0;
    sockaddr_in a{};
    int len = sizeof a;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) != 0) return 0;
    return ntohs(a.sin_port);
}

using PFN_GetLocal = bool(__cdecl*)(uint8_t*);
PFN_GetLocal Orig_GetLocalPeerAddress = nullptr;

bool __cdecl Hook_GetLocalPeerAddress(uint8_t* out) {
    bool ok = Orig_GetLocalPeerAddress(out);
    uint32_t ip = ntohl(TunnelSelfIp());
    uint16_t port = MainPort();
    if (ok && ip && port) {
        Field<uint32_t>(out, kMappedIp) = ip;
        Field<uint16_t>(out, kMappedPort) = port;
        Field<uint32_t>(out, kLanIp) = ip;
        Field<uint16_t>(out, kLanPort) = port;
        static uint16_t logged = 0;
        if (logged != port) {
            logged = port;
            Log("direct: local peer address is %u.%u.%u.%u:%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port);
        }
    }
    return ok;
}

using PFN_CacheLookup = bool(__fastcall*)(void*, void*, const uint8_t*, uint8_t*);
PFN_CacheLookup Orig_TunnelCacheLookup = nullptr;

// The tunneler asks this before negotiating a route; answering means "known route, use it".
bool __fastcall Hook_TunnelCacheLookup(void* self, void* edx, const uint8_t* peer, uint8_t* out) {
    const size_t offsets[] = {kMappedIp, kLanIp};
    for (size_t off : offsets) {
        uint32_t ip = Field<uint32_t>(const_cast<uint8_t*>(peer), off);
        uint16_t port = Field<uint16_t>(const_cast<uint8_t*>(peer), off + 4);
        if (!IsSynthetic(ip) || !port) continue;
        for (int i = 0; i < 2; ++i) {  // {direct, relay} pair: both the peer's address
            Field<uint32_t>(out, 8 * i) = ip;
            Field<uint16_t>(out, 8 * i + 4) = port;
        }
        static uint32_t lastIp = 0;
        if (lastIp != ip) {
            lastIp = ip;
            Log("direct: route to peer %u.%u.%u.%u:%u (no relay)", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port);
        }
        return true;
    }
    return Orig_TunnelCacheLookup(self, edx, peer, out);
}

bool CallCreateSocket(void* fn, void* sock, uint16_t port) {
    uint8_t r = 0;
    uint32_t p = port;
    __asm {
        push 0
        push 0
        push 0
        push 0
        mov ecx, sock
        mov edx, p
        call fn
        add esp, 16
        mov r, al
    }
    return r != 0;
}

bool g_installed = false;

// 1.2 never reads the main socket: peer packets normally come in through Rockstar's relay, which
// hands them to connmgr as relay event 2 -> connmgr::OnPacket(pair*, data, len) (0x6CF560, it
// decrypts and dispatches frames, e.g. key-exchange offers and answers). With no relay we read the
// main socket ourselves (netSocket::Receive, 0x6F1AE0: thiscall(from*, buf, len, err*) ret 0x10)
// and feed connmgr the same way, with the sender as the direct half of the pair.

int CallSocketRecv(void* fn, void* sock, void* from, void* buf, int len) {
    int r = 0, err = 0;
    int* perr = &err;
    __asm {
        push perr
        push len
        push buf
        push from
        mov ecx, sock
        call fn
        mov r, eax
    }
    return r;
}

void CallOnPacket(void* fn, void* mgr, void* pair, void* data, int len) {
    __asm {
        push len
        push data
        push pair
        mov ecx, mgr
        call fn
    }
}

// Runs on the game thread at the top of the per-frame network update (0x481B20), so packets reach
// connmgr from the same thread that updates it, as the relay would deliver them.
void* Orig_NetFrame = nullptr;
void DumpTimeSync();

// Log access violations inside the game (first chance, the first 8) with the exe return addresses
// on the stack, so that a crash on leaving or exiting shows where it happened.
LONG CALLBACK CrashLogger(EXCEPTION_POINTERS* x) {
    static LONG count = 0;
    DWORD code = x->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != 0xC0000374 /* heap corruption */ && code != STATUS_STACK_BUFFER_OVERRUN)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&count) > 8) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t base = reinterpret_cast<uintptr_t>(Base()), at = reinterpret_cast<uintptr_t>(x->ExceptionRecord->ExceptionAddress);
    HMODULE mod = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(at), &mod))
        GetModuleFileNameA(mod, name, sizeof name);
    const char* shortName = strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name;
    char buf[800];
    // ExceptionInformation[0] of an access violation: 0 read, 1 write, 8 execute (DEP: a call into
    // freed or unloaded code, e.g. steamclient after SteamAPI_Shutdown). Other codes carry none.
    const auto* rec = x->ExceptionRecord;
    ULONG_PTR kind = rec->NumberParameters > 1 ? rec->ExceptionInformation[0] : ~ULONG_PTR(0);
    const char* access = kind == 0 ? "reading" : kind == 1 ? "writing" : kind == 8 ? "executing" : "-";
    DWORD tid = GetCurrentThreadId();
    int len = sprintf_s(buf, "crash?: exception %08X at %s+%X (%s %08X), thread %u%s, exe return addresses:", code,
                        mod ? shortName : "no module", static_cast<unsigned>(at - (mod ? reinterpret_cast<uintptr_t>(mod) : 0)),
                        access, rec->NumberParameters > 1 ? static_cast<unsigned>(rec->ExceptionInformation[1]) : 0, tid,
                        tid == g_gameThread ? " (game thread)" : tid == TunnelThreadId() ? " (tunnel thread)" : "");
    const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(x->ContextRecord->Esp);
    for (int i = 0, found = 0; i < 1024 && found < 16 && len < 650; ++i) {
        uintptr_t v;
        if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, sizeof v, nullptr)) break;
        if (v > base + 0x1000 && v < base + 0xA73000) len += sprintf_s(buf + len, sizeof buf - len, " %X", static_cast<unsigned>(v - base)), ++found;
    }
    Log("%s", buf);
    const CONTEXT* c = x->ContextRecord;
    Log("crash?: our phase on the game thread: %s; eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X "
        "(exe base %08X)", tid == g_gameThread ? g_phase : "-", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp,
        static_cast<unsigned>(base));
    // The raw stack top, every value that points into a module named: after a bad call [esp] is the
    // caller (in any module, ours included); after a smashed return it shows the stack around it.
    len = sprintf_s(buf, "crash?: stack:");
    for (int i = 0; i < 24 && len < 700; ++i) {
        uintptr_t v;
        if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, sizeof v, nullptr)) break;
        HMODULE m = nullptr;
        char mn[MAX_PATH];
        if (v >= 0x10000 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCSTR>(v), &m) &&
            GetModuleFileNameA(m, mn, sizeof mn)) {
            const char* sn = strrchr(mn, '\\') ? strrchr(mn, '\\') + 1 : mn;
            len += sprintf_s(buf + len, sizeof buf - len, " %.12s+%X", sn, static_cast<unsigned>(v - reinterpret_cast<uintptr_t>(m)));
        } else {
            len += sprintf_s(buf + len, sizeof buf - len, " %X", static_cast<unsigned>(v));
        }
    }
    Log("%s", buf);
    return EXCEPTION_CONTINUE_SEARCH;
}

// netHardware's sockets: the main one must be in its list (head at kSocketList, linked through +8).
// Register it again when it has been missing for 3 s while netHardware is up (after a shutdown the
// game removes the sockets first and clears "initialised" a moment later).
void TickMainSocket() {
    static DWORD lastCheck = 0, missingSince = 0;
    DWORD now = GetTickCount();
    if (now - lastCheck < 500) return;
    lastCheck = now;
    if (!g_installed || !Base()[kNetHwInitialised] || !TunnelSelfIp()) {
        missingSince = 0;
        return;
    }
    uint8_t* sock = Base() + kMainSocket;
    for (uint8_t* s = Field<uint8_t*>(Base(), kSocketList); s; s = Field<uint8_t*>(s, 8))
        if (s == sock) {
            missingSince = 0;
            return;
        }
    if (!missingSince) missingSince = now;
    if (now - missingSince < 3000) return;
    missingSince = 0;
    Field<uint8_t>(sock, 0xA0) &= ~0x20;  // stale "registered" bit after a netHardware shutdown
    bool ok = CallCreateSocket(Base() + kCreateSocket, sock, kPreferredPort);
    Log("direct: main socket registered (%s), handle %d", ok ? "ok" : "failed", Field<int>(sock, 4));
}

LONG g_pumpLogged = 0, g_pumpDropped = 0;  // log caps, reset with the traces (DirectRearm)

void __cdecl PumpOnce() {
    g_gameThread = GetCurrentThreadId();
    g_lastPump = GetTickCount();
    static uint8_t buf[0x800];
    LONG& logged = g_pumpLogged;
    LONG& dropped = g_pumpDropped;
    static bool busy = false;
    if (busy) return;
    g_phase = "main socket";
    TickMainSocket();
    g_phase = "watches";
    AudioWatch();
    BackgroundTick();
    RenewDetailHandlers();
    VoiceTick();
    LeaveWatch();
    HostGoneTick();
    PeerGoneTick();
    OpPendingWatch();
    SessionSync();
    g_phase = "invite";
    InviteTick();
    g_phase = "dumps";
    BrowseTick();
    QuickMatchTick();
    DumpTimeSync();
    g_phase = "game";
    uint8_t* sock = Base() + kMainSocket;
    int handle = Field<int>(sock, 4);
    if (handle < 0 || !Base()[kNetHwInitialised]) return;
    g_phase = "receive";
    busy = true;
    for (int i = 0; i < 64 && TunnelReadable(static_cast<uintptr_t>(handle)); ++i) {
        uint8_t from[8];
        memset(from, 0, sizeof from);
        int n = CallSocketRecv(Base() + kSocketRecv, sock, from, buf, 0x400);  // 0x6F1AE0 reads at most 0x400 whatever we pass
        if (n <= 0) break;
        uint32_t ip = Field<uint32_t>(from, 0);
        bool ready = (Base()[kConnMgrFlags] & 1) != 0;
        if (ready) {
            // {X, X}: the same spelling the tunnel cache hook gives (Hook_TunnelCacheLookup). Key
            // exchange answers are matched against the request's pair field by field (0x7011F0).
            uint8_t pair[16];
            memcpy(pair, from, 8);
            memcpy(pair + 8, from, 8);
            CallOnPacket(Base() + kConnMgrOnPacket, Base() + kConnMgr, pair, buf, n);
        }
        if (ready ? logged++ < 200 : dropped++ < 20) {
            Log("direct: main socket %d B from %u.%u.%u.%u:%u%s", n, ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255,
                Field<uint16_t>(from, 4), ready ? " -> connmgr" : " dropped (connmgr not up)");
        }
    }
    busy = false;
    g_phase = "game";
}

__declspec(naked) void Hook_NetFrame() {
    __asm {
        pushad
        pushfd
        call PumpOnce
        popfd
        popad
        jmp Orig_NetFrame
    }
}

// connmgr's raw send (0x6D2600, thiscall(pair*, packet, a3, len) ret 0x10) takes the relay route
// whenever the first half of the address pair ({relay route, direct address}) is valid, and that
// route needs Rockstar's relay. Hand it a pair with only the direct half set: the direct address
// itself, or the relay half when that is all the caller knows (it is a plain ip:port for us).

using PFN_RawSend = int(__fastcall*)(void*, void*, const uint8_t*, const void*, int, int);
PFN_RawSend Orig_RawSend = nullptr;

bool ValidHalf(const uint8_t* half) {
    uint32_t ip = Field<uint32_t>(const_cast<uint8_t*>(half), 0);
    return Field<uint16_t>(const_cast<uint8_t*>(half), 4) && ip && ip != 0xFFFFFFFF;
}

int __fastcall Hook_RawSend(void* self, void* edx, const uint8_t* pair, const void* packet, int len, int keyOverride) {
    uint8_t direct[16];
    memset(direct, 0, sizeof direct);
    Field<uint32_t>(direct, 0) = 0xFFFFFFFF;
    const uint8_t* src = ValidHalf(pair + 8) ? pair + 8 : ValidHalf(pair) ? pair : nullptr;
    if (src) memcpy(direct + 8, src, 8);
    else memcpy(direct, pair, 16);
    int r = Orig_RawSend(self, edx, direct, packet, len, keyOverride);
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 150) {
        uint32_t ip = Field<uint32_t>(direct, 8);
        Log("direct: raw send to %u.%u.%u.%u:%u -> %d", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255,
            Field<uint16_t>(direct, 12), r);
    }
    return r;
}

// Per-peer packet keys are stored under the address pair seen when the key was agreed, and the same
// peer can show up as {X, X} (tunnel result), {-, X} (our direct sends, received packets) or {X, -}.
// When a lookup misses, retry the other spellings of the same address.
using PFN_KeyLookup = bool(__fastcall*)(const uint8_t*, uint8_t*);
PFN_KeyLookup Orig_KeyExchange = nullptr, Orig_KeyTunnel = nullptr;

bool LookupAnySpelling(PFN_KeyLookup orig, const uint8_t* pair, uint8_t* out) {
    if (orig(pair, out)) return true;
    const uint8_t* x = ValidHalf(pair + 8) ? pair + 8 : ValidHalf(pair) ? pair : nullptr;
    if (!x) return false;
    uint8_t v[16];
    memcpy(v, x, 8), memcpy(v + 8, x, 8);  // {X, X}
    if (orig(v, out)) return true;
    memset(v, 0, 8), Field<uint32_t>(v, 0) = 0xFFFFFFFF;  // {-, X}
    if (orig(v, out)) return true;
    memcpy(v, x, 8), memset(v + 8, 0, 8), Field<uint32_t>(v, 8) = 0xFFFFFFFF;  // {X, -}
    return orig(v, out);
}

bool __fastcall Hook_KeyExchange(const uint8_t* pair, uint8_t* out) { return LookupAnySpelling(Orig_KeyExchange, pair, out); }
bool __fastcall Hook_KeyTunnel(const uint8_t* pair, uint8_t* out) { return LookupAnySpelling(Orig_KeyTunnel, pair, out); }

// Address pair equality (0x6C71A0 ==, 0x6C71D0 !=; 9 callers, among them netTimeSync's reply check
// at 0x6BE671). The same peer shows up as {X,X}, {-,X} or {X,-} depending on where the pair came
// from, and every tunnel peer has exactly one address, so compare the address, not the spelling.
// (Without this, time sync replies from the host are ignored and the joiner never syncs its clock.)

const uint8_t* Effective(const uint8_t* p) { return ValidHalf(p + 8) ? p + 8 : ValidHalf(p) ? p : nullptr; }

bool PairsSame(const uint8_t* a, const uint8_t* b) {
    auto F32 = [](const uint8_t* p, int o) { return *reinterpret_cast<const uint32_t*>(p + o); };
    auto F16 = [](const uint8_t* p, int o) { return *reinterpret_cast<const uint16_t*>(p + o); };
    if (F16(a, 4) == F16(b, 4) && F32(a, 0) == F32(b, 0) && F16(a, 12) == F16(b, 12) && F32(a, 8) == F32(b, 8)) return true;
    const uint8_t *ea = Effective(a), *eb = Effective(b);
    return ea && eb && F32(ea, 0) == F32(eb, 0) && F16(ea, 4) == F16(eb, 4);
}

bool __fastcall Hook_PairEq(const uint8_t* a, void*, const uint8_t* b) { return PairsSame(a, b); }
bool __fastcall Hook_PairNe(const uint8_t* a, void*, const uint8_t* b) { return !PairsSame(a, b); }

// Search condition matcher (0x6D9CD0, thiscall(filter, attrs) ret 4): filter game mode (+0x20) must
// equal attrs +0; then each enabled condition (attr index +0x3A8[i], operator +0x420[i] as text
// '==' '<' '>=' ..., value +0x588[i]) must hold for attrs value +0x388[index]. The Custom Match list
// rebuilds the host's attrs from its QoS config and the filter from this player's search settings;
// the mode there was already compared by the list (0x4790C0, "any" = -1), so ignore it here.
using PFN_FilterMatch = bool(__fastcall*)(uint8_t*, void*, const uint8_t*);
PFN_FilterMatch Orig_FilterMatch = nullptr;

void LogConditions(const char* who, const uint8_t* f, const uint8_t* a, bool r, int fmode, int amode, bool retried);

bool __fastcall Hook_FilterMatch(uint8_t* f, void* edx, const uint8_t* a) {
    bool r = Orig_FilterMatch(f, edx, a);
    if (r) return true;
    LogConditions("match", f, a, r, Field<int>(f, 0x20), Field<int>(const_cast<uint8_t*>(a), 0), false);
    return r;
}

void LogConditions(const char* who, const uint8_t* fc, const uint8_t* a, bool r, int fmode, int amode, bool retried) {
    uint8_t* f = const_cast<uint8_t*>(fc);
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 40) {
        char buf[1024];
        int len = sprintf_s(buf, "%s: conditions %s: mode %d/%d%s, %u conditions:", who, r ? "match" : "FAIL", fmode, amode,
                            retried ? " (mode ignored)" : "", Field<uint32_t>(f, 0x1C));
        uint32_t count = Field<uint32_t>(f, 0x1C), acount = Field<uint32_t>(const_cast<uint8_t*>(a), 4),
                 amask = Field<uint32_t>(const_cast<uint8_t*>(a), 0x408), fmask = Field<uint32_t>(f, 0x600);
        for (uint32_t i = 0; i < count && i < 32 && len < 900; ++i) {
            uint32_t idx = Field<uint32_t>(f, 0x3A8 + 4 * i), op = Field<uint32_t>(f, 0x420 + 4 * i);
            int val = Field<int>(f, 0x588 + 4 * i);
            if (!(fmask >> i & 1)) continue;
            bool set = idx < acount && (amask >> idx & 1);
            char ops[3] = {static_cast<char>(op >> 8 ? op >> 8 : op), static_cast<char>(op >> 8 ? op & 255 : 0), 0};
            len += sprintf_s(buf + len, sizeof buf - len, " [%08X %s %d: has %d%s]",
                             idx < acount ? Field<uint32_t>(const_cast<uint8_t*>(a), 8 + 4 * idx) : 0, ops, val,
                             set ? Field<int>(const_cast<uint8_t*>(a), 0x388 + 4 * idx) : 0, set ? "" : " unset");
        }
        Log("%s", buf);
    }
}

// netTimeSync (live 0x2111FA8): the joiner asks the host for its clock and ignores replies from
// any other address than +8. Log its state when it changes.

void DumpTimeSync() {
    static uint32_t last[5] = {~0u, ~0u, ~0u, ~0u, ~0u};
    static LONG logged = 0;
    if (logged > 60) return;
    uint8_t* t = Base() + kTimeSync;
    uint32_t now[5] = {Field<uint32_t>(t, 4) != 0, t[0x5C], t[0x68], Field<uint32_t>(t, 0x4C), Field<uint32_t>(t, 0x50)};
    if (memcmp(now, last, sizeof now) == 0) return;
    memcpy(last, now, sizeof now);
    ++logged;
    Log("timesync: active %u flags %02X state %02X (synced: %s) rtt %u retries %u seq %u, host %u.%u.%u.%u:%u / %u.%u.%u.%u:%u",
        now[0], now[1], now[2], (now[2] & 2) ? "yes" : "no", now[3], now[4], Field<uint32_t>(t, 0x54), t[0xB], t[0xA], t[9],
        t[8], Field<uint16_t>(t, 0xC), t[0x13], t[0x12], t[0x11], t[0x10], Field<uint16_t>(t, 0x14));
}

bool ForceDirectSends() {
    if (!Hookable(kRawSend, "81ec14040000")) return false;
    Orig_RawSend = reinterpret_cast<PFN_RawSend>(Detour(kRawSend, 6, reinterpret_cast<void*>(Hook_RawSend)));
    if (Hookable(kKeyLookupExchange, "83ec10833d") && Hookable(kKeyLookupTunnel, "5356578b3d")) {
        Orig_KeyExchange = reinterpret_cast<PFN_KeyLookup>(Detour(kKeyLookupExchange, 10, reinterpret_cast<void*>(Hook_KeyExchange)));
        Orig_KeyTunnel = reinterpret_cast<PFN_KeyLookup>(Detour(kKeyLookupTunnel, 9, reinterpret_cast<void*>(Hook_KeyTunnel)));
    }
    if (Hookable(kPairEq, "8b542404668b4104") && Hookable(kPairNe, "8b542404668b4104")) {
        Detour(kPairEq, 8, reinterpret_cast<void*>(Hook_PairEq));
        Detour(kPairNe, 8, reinterpret_cast<void*>(Hook_PairNe));
        Log("direct: address pair compare relaxed");
    }
    if (Hookable(kFilterMatch, "518b41205356"))
        Orig_FilterMatch = reinterpret_cast<PFN_FilterMatch>(Detour(kFilterMatch, 6, reinterpret_cast<void*>(Hook_FilterMatch)));
    return Orig_RawSend && Orig_KeyExchange && Orig_KeyTunnel;
}

}  // namespace

volatile DWORD g_gameThread = 0, g_lastPump = 0;
const char* volatile g_phase = "game";

}  // namespace g12

using namespace g12;

// Called from the tunnel thread: if the game thread stopped running its network frame for 5 s while
// a network game was up, log where it is (EIP and the exe return addresses on its stack).
void DirectWatchdog() {
    // Also covers the minute after a network game ends (leaving it tears the socket down first), and
    // reports a stall again every 10 s (up to 6 times) to show whether it stays in one place.
    static DWORD lastReport = 0, inGameAt = 0, stallOf = 0;
    static int reports = 0;
    DWORD now = GetTickCount(), last = g_lastPump, tid = g_gameThread;
    if (Field<int>(Base() + kMainSocket, 4) >= 0) inGameAt = now;
    if (!tid || !last || now - last < 5000) return;
    if (!inGameAt || now - inGameAt > 60000) return;
    if (stallOf != last) stallOf = last, reports = 0, lastReport = 0;
    if (reports >= 6 || (lastReport && now - lastReport < 10000)) return;
    ++reports, lastReport = now;
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!th) return;
    // Nothing that takes a lock (Log, heap) while the game thread is suspended: it may hold it, and
    // then neither thread ever runs again. Read what we need, resume, then log.
    SuspendThread(th);
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    char buf[900];
    buf[0] = 0;
    if (GetThreadContext(th, &c)) {
        uintptr_t base = reinterpret_cast<uintptr_t>(Base());
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
        int len = sprintf_s(buf, "watchdog: game thread stuck %u ms: eip %08X%s", GetTickCount() - last, c.Eip,
                            c.Eip >= base && c.Eip < end ? "" : " (outside exe)");
        if (c.Eip >= base && c.Eip < end) len += sprintf_s(buf + len, sizeof buf - len, " (exe+%X)", c.Eip - base);
        len += sprintf_s(buf + len, sizeof buf - len, " stack:");
        const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(c.Esp);
        int found = 0;
        for (int i = 0; i < 2048 && found < 24 && len < 850; ++i) {
            uintptr_t v;
            if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, sizeof v, nullptr)) break;
            if (v > base + 0x1000 && v < base + 0xA73000) len += sprintf_s(buf + len, sizeof buf - len, " %X", v - base), ++found;
        }
    }
    ResumeThread(th);
    CloseHandle(th);
    if (buf[0]) Log("%s", buf);
}

void DirectRearm() {
    InterlockedExchange(&g_pumpLogged, 0);
    InterlockedExchange(&g_pumpDropped, 0);
}

bool DirectFilterMatch(const uint8_t* filter, const uint8_t* attrs) {
    if (!Orig_FilterMatch) return true;
    static uint8_t f[0x604];
    memcpy(f, filter, sizeof f);
    // Quick Match asks for attribute 0x1000005B (network game config +0x24) == 1, which sessions
    // created from the Custom Match screen do not carry. Rockstar's servers were the only judge of
    // that; let Quick Match find every session of the right mode and version.
    uint32_t count = Field<uint32_t>(f, 0x1C), acount = Field<uint32_t>(const_cast<uint8_t*>(attrs), 4);
    for (uint32_t i = 0; i < count && i < 32; ++i) {
        uint32_t idx = Field<uint32_t>(f, 0x3A8 + 4 * i);
        if (idx < acount && Field<uint32_t>(const_cast<uint8_t*>(attrs), 8 + 4 * idx) == 0x1000005B) Field<uint32_t>(f, 0x600) &= ~(1u << i);
    }
    bool r = Orig_FilterMatch(f, nullptr, attrs);
    LogConditions("mm", f, attrs, r, Field<int>(f, 0x20), Field<int>(const_cast<uint8_t*>(attrs), 0), false);
    return r;
}

void DirectInstallHooks() {
    CheckSites();        // one summary line; each feature still checks its own sites
    InstallGameFixes();  // each checks its own bytes
    if (!Hookable(kGetLocalPeerAddress, "558bec83e4f883ec18") || !Hookable(kTunnelCacheLookup, "83790c0053558d690c") ||
        !Hookable(kCreateSocket, "83ec10833d")) {
        Log("direct: not 1.2.0.59 code, direct addressing off");
        return;
    }
    Orig_GetLocalPeerAddress = reinterpret_cast<PFN_GetLocal>(Detour(kGetLocalPeerAddress, 6, reinterpret_cast<void*>(Hook_GetLocalPeerAddress)));
    Orig_TunnelCacheLookup = reinterpret_cast<PFN_CacheLookup>(Detour(kTunnelCacheLookup, 5, reinterpret_cast<void*>(Hook_TunnelCacheLookup)));
    g_installed = Orig_GetLocalPeerAddress && Orig_TunnelCacheLookup;
    Log(ForceDirectSends() ? "direct: raw sends forced onto the direct route" : "direct: raw send patch NOT applied");
    if (g_installed && Hookable(kSocketRecv, "81ec8c000000") && Hookable(kConnMgrOnPacket, "558bec83e4f8") &&
        Hookable(kNetFrame, "558bec83e4f8")) {
        Orig_NetFrame = Detour(kNetFrame, 6, reinterpret_cast<void*>(Hook_NetFrame));
        Log(Orig_NetFrame ? "direct: receive pump on the network frame" : "direct: network frame hook FAILED");
        AddVectoredExceptionHandler(0, CrashLogger);
        // Own thread, so it still runs when the tunnel thread is the one that is stuck.
        CloseHandle(CreateThread(nullptr, 0, [](void*) -> DWORD { for (;;) Sleep(1000), DirectWatchdog(); }, nullptr, 0, nullptr));
        LobbyInstallHooks();
    } else {
        Log("direct: receive pump NOT installed");
    }
    Log(g_installed ? "direct: hooks installed" : "direct: hook install failed");
}

// Called periodically by the tunnel thread: (re)register the main socket whenever the network
// hardware is up and the socket is not registered (netHardware forgets it on shutdown).
// The socket is (re)registered from the game thread (PumpOnce), never from ours: netHardware takes
// its sockets down when a network game ends (e.g. the host quits), and creating one from another
// thread in the middle of that froze or crashed the game.
void DirectTick() {}

void DirectLogSocket() {
    static uint16_t last = 0;
    uint16_t port = MainPort();
    if (port != last) {
        last = port;
        Log("direct: main socket bound to port %u", port);
    }
}
