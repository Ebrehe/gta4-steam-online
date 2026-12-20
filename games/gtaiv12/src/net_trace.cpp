// Diagnostics for 1.2.0.59's peer networking: logs entry and result of the functions between a
// session search result and the first UDP socket (session detail query, NAT tunnel, relay socket),
// and the globals they test. Only 1.2.0.59: every hook checks its original bytes first.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "gtaiv12.h"

namespace {

struct Trace {
    const char* name;
    uint32_t rva;
    uint8_t stolen[12];
    uint8_t len;
    LONG count;          // calls seen
    int lastResult;
    int kind;            // 1: args[0] is a netAddress to print; 2: log only calls returning > 0
};

Trace g_traces[] = {
    {"connmgr::Init", 0x2CD2C0, {0x83, 0xEC, 0x2C, 0xF6, 0x05}, 10},
    {"QueryDetails", 0x2CAAF0, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0}, 6},
    {"IsOwnOrKnownSession", 0x2CABE0, {0x80, 0x3D}, 7},
    {"QueryTask::Start", 0x2C9990, {0xA1}, 5},
    {"QueryTask::Queue", 0x2D8660, {0x53, 0x57, 0x8B, 0xF9, 0x8B, 0xDA}, 6},
    {"connmgr::OpenTunnel", 0x2CDAE0, {0x8B, 0x44, 0x24, 0x28, 0x83, 0xEC, 0x0C}, 7},
    {"Tunneler::Request", 0x2E85F0, {0x83, 0xEC, 0x14, 0x53, 0x55}, 5},
    {"Tunneler::Open", 0x309910, {0x83, 0x3D}, 7},
    {"Tunnel::CanStart", 0x307210, {0x83, 0xEC, 0x54, 0x83, 0xB9}, 10},
    {"Tunnel::CreateSocket", 0x307270, {0x51, 0x56, 0x8B, 0xF1, 0x57}, 5},
    {"TunnelReq::State6", 0x2E78E0, {0x51, 0x56, 0x8B, 0xF1, 0x57}, 5},
    {"TunnelReq::State7", 0x2E7B30, {0x83, 0xEC, 0x54, 0x56, 0x8B, 0xF1}, 6},
    {"TunnelReq::State8", 0x2E7DE0, {0x56, 0x8B, 0xF1, 0x8B, 0x86}, 9},
    {"TunnelReq::Complete", 0x2E7F00, {0x83, 0xEC, 0x14, 0x53, 0x8B, 0x5C, 0x24, 0x1C}, 8},
    {"TunnelReq::Handshake", 0x2E7E50, {0x51, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x10}, 7},
    {"AddressProbe", 0x2DCD20, {0x51, 0x83, 0x3D}, 8},
    {"netSocket::Send", 0x2F1A60, {0x81, 0xEC, 0x84, 0x00, 0x00, 0x00}, 6, 0, 0, 1},
    {"connmgr::SendOOB", 0x2CFF80, {0x81, 0xEC, 0x14, 0x04, 0x00, 0x00}, 6},
    {"P2pCrypt::Encrypt", 0x2D2020, {0x81, 0xEC, 0x64, 0x02, 0x00, 0x00}, 6},
    {"connmgr::Rekey", 0x2D2C50, {0x81, 0xEC, 0xC8, 0x03, 0x00, 0x00}, 6},
    {"connmgr::Decrypt", 0x2D2320, {0x81, 0xEC, 0x60, 0x02, 0x00, 0x00}, 6},
    {"QueryTask::Update", 0x2C9AD0, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8}, 6},
    {"QueryTask::ConnectStep", 0x2C9E00, {0x83, 0xEC, 0x18, 0x8B, 0x54, 0x24, 0x1C}, 7},
    {"QueryTask::SendStep", 0x2C9EA0, {0x56, 0x57, 0x8B, 0xF9, 0x8B, 0x0D}, 10},
    {"connmgr::OpenConnection", 0x2CCAF0, {0x81, 0xEC, 0x20, 0x03, 0x00, 0x00}, 6},
    {"connmgr::OnReceive", 0x2D2D90, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8}, 6},
    {"KeyExchange::Ctor", 0x300DF0, {0x56, 0x8B, 0xF1, 0x8D, 0x4E, 0x10}, 6},
    {"KeyExchange::Start", 0x3010D0, {0x51, 0x53, 0x56, 0x57, 0x8B, 0xF9}, 6},
    {"KeyExchange::Send", 0x301010, {0x81, 0xEC, 0xEC, 0x03, 0x00, 0x00}, 6},
    {"KeyExchange::Succeeded", 0x301190, {0x83, 0xEC, 0x10, 0x8D, 0x14, 0x24}, 6},
    {"KeyExchange::OnFrame", 0x3011F0, {0x83, 0xEC, 0x38, 0x56, 0x8B, 0x74, 0x24, 0x40}, 8},
    {"Tunneler::OnMessage", 0x309BE0, {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8}, 6},
    {"netSocket::Receive", 0x2F1AE0, {0x81, 0xEC, 0x8C, 0x00, 0x00, 0x00}, 6, 0, 0, 2},
    {"socketMgr::Send", 0x2D5D60, {0x83, 0xEC, 0x08, 0x53, 0x56}, 5},
    {"Qos::SendPing", 0x2DAD30, {0x83, 0xEC, 0x5C, 0x56, 0x8B, 0xF1}, 6},
    {"Qos::Send", 0x2DB360, {0x81, 0xEC, 0x98, 0x03, 0x00, 0x00}, 6},
    {"Qos::Complete", 0x2DB0B0, {0x83, 0xEC, 0x14, 0x56, 0x8B, 0xF1}, 6},
};

uint8_t* Base() { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)); }

// pushad frame: edi esi ebp esp ebx edx ecx eax, then the caller's return address, then the args.
void __cdecl OnEnter(int id, const uint32_t* r) {
    Trace& t = g_traces[id];
    LONG n = InterlockedIncrement(&t.count);
    if (t.kind == 2) return;                       // logged on return when it got data
    if (n > (t.kind == 1 ? 150 : 40)) return;
    const uint32_t* args = r + 9;
    if (t.kind == 1 && args[0]) {
        uint32_t ip = *reinterpret_cast<const uint32_t*>(args[0]);
        uint16_t port = *reinterpret_cast<const uint16_t*>(args[0] + 4);
        Log("trace: %s #%ld socket %08X to %u.%u.%u.%u:%u, %u bytes", t.name, n, r[6], ip >> 24, ip >> 16 & 255,
            ip >> 8 & 255, ip & 255, port, args[2]);
        return;
    }
    Log("trace: %s #%ld ecx %08X edx %08X args %08X %08X %08X %08X (from exe+%X)", t.name, n, r[6], r[5], args[0],
        args[1], args[2], args[3], r[8] - static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Base())));
}

// The caller's return address, kept per thread while the original runs.
thread_local uint32_t t_ret[64];
thread_local int t_depth = 0;
void __cdecl PushRet(uint32_t r) { t_ret[t_depth++ & 63] = r; }
uint32_t __cdecl PopRet() { return t_ret[--t_depth & 63]; }

void __cdecl OnLeave(int id, uint32_t eax) {
    Trace& t = g_traces[id];
    int res = static_cast<int>(eax & 0xFF);
    if (t.kind == 2) {
        static LONG got[64];
        if (static_cast<int>(eax) > 0 && InterlockedIncrement(&got[id & 63]) <= 150)
            Log("trace: %s -> %d bytes", t.name, static_cast<int>(eax));
        return;
    }
    if (t.count <= (t.kind == 1 ? 150 : 40) || res != t.lastResult) Log("trace: %s -> %d", t.name, res);
    t.lastResult = res;
}

// thunk:  pushad; push esp; push id; call OnEnter; add esp,8; popad
//         pushad; push [esp+32]; call PushRet; add esp,4; popad; add esp,4   (return address off the stack)
//         call tramp                                                         (same args, ecx, edx)
//         pushad; push eax; push id; call OnLeave; add esp,8; popad
//         sub esp,4; pushad; call PopRet; mov [esp+32],eax; popad; ret
// tramp:  <stolen bytes>; jmp fn+len
bool Install(int id, uint8_t*& cursor) {
    Trace& t = g_traces[id];
    uint8_t* fn = Base() + t.rva;
    if (t.len < 5) return false;
    for (int i = 0; i < t.len && t.stolen[i]; ++i)
        if (fn[i] != t.stolen[i]) {
            Log("trace: %s bytes differ, not hooked", t.name);
            return false;
        }
    memcpy(t.stolen, fn, t.len);  // the full instructions (some contain absolute addresses)

    auto rel = [](uint8_t* at, const void* to) { *reinterpret_cast<int32_t*>(at) = static_cast<int32_t>(static_cast<const uint8_t*>(to) - (at + 4)); };
    auto u32 = [](uint8_t* at, uint32_t v) { memcpy(at, &v, 4); };

    uint8_t* tramp = cursor;
    memcpy(tramp, t.stolen, t.len);
    tramp[t.len] = 0xE9;
    rel(tramp + t.len + 1, fn + t.len);
    uint8_t* p = tramp + t.len + 5;

    uint8_t* thunk = p;
    *p++ = 0x60;                                   // pushad
    *p++ = 0x54;                                   // push esp
    *p++ = 0x68; u32(p, id); p += 4;               // push id
    *p++ = 0xE8; rel(p, reinterpret_cast<void*>(OnEnter)); p += 4;
    *p++ = 0x83; *p++ = 0xC4; *p++ = 0x08;         // add esp,8
    *p++ = 0x61;                                   // popad
    *p++ = 0x60;
    *p++ = 0xFF; *p++ = 0x74; *p++ = 0x24; *p++ = 0x20;  // push [esp+32]
    *p++ = 0xE8; rel(p, reinterpret_cast<void*>(PushRet)); p += 4;
    *p++ = 0x83; *p++ = 0xC4; *p++ = 0x04;
    *p++ = 0x61;
    *p++ = 0x83; *p++ = 0xC4; *p++ = 0x04;         // drop the return address
    *p++ = 0xE8; rel(p, tramp); p += 4;            // call tramp
    *p++ = 0x60;
    *p++ = 0x50;                                   // push eax
    *p++ = 0x68; u32(p, id); p += 4;
    *p++ = 0xE8; rel(p, reinterpret_cast<void*>(OnLeave)); p += 4;
    *p++ = 0x83; *p++ = 0xC4; *p++ = 0x08;
    *p++ = 0x61;
    *p++ = 0x83; *p++ = 0xEC; *p++ = 0x04;         // room for the return address
    *p++ = 0x60;
    *p++ = 0xE8; rel(p, reinterpret_cast<void*>(PopRet)); p += 4;
    *p++ = 0x89; *p++ = 0x44; *p++ = 0x24; *p++ = 0x20;  // mov [esp+32],eax
    *p++ = 0x61;
    *p++ = 0xC3;
    cursor = p;

    DWORD old;
    VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    rel(fn + 1, thunk);
    VirtualProtect(fn, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    return true;
}

template <class T>
T At(uint32_t rva) {
    T v;
    memcpy(&v, Base() + rva, sizeof v);
    return v;
}

}  // namespace

static bool g_tracesOn = false;  // TraceInstallHooks ran ([debug] traces=1)

void TraceInstallHooks() {
    g_tracesOn = true;
    auto mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16384, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!mem) return;
    uint8_t* cursor = mem;
    int n = 0;
    for (int i = 0; i < static_cast<int>(sizeof g_traces / sizeof g_traces[0]); ++i) n += Install(i, cursor);
    Log("trace: %d hooks installed", n);
}

void TraceRearm() {
    for (auto& t : g_traces) InterlockedExchange(&t.count, 0);
    DirectRearm();
    if (g_tracesOn) Log("trace: rearmed (new session or search)");
}

// Called every second by the tunnel thread; logs the network globals when they change.
void TraceDumpState() {
    if (!g_tracesOn) return;
    char line[512];
    auto addr = [](uint32_t rva, char* out, size_t size) {
        const uint8_t* a = Base() + rva;
        uint32_t ip1, ip2;
        uint16_t p1, p2;
        memcpy(&ip1, a, 4), memcpy(&p1, a + 4, 2), memcpy(&ip2, a + 8, 4), memcpy(&p2, a + 12, 2);
        sprintf_s(out, size, "%u.%u.%u.%u:%u/%u.%u.%u.%u:%u", ip1 & 255, ip1 >> 8 & 255, ip1 >> 16 & 255, ip1 >> 24, p1,
                  ip2 & 255, ip2 >> 8 & 255, ip2 >> 16 & 255, ip2 >> 24, p2);
    };
    char a1[64], a2[64];
    addr(0xD10340, a1, sizeof a1);
    addr(0xD103A0, a2, sizeof a2);
    uint32_t lan = At<uint32_t>(0xD1035C);
    sprintf_s(line,
              "state: netHW init %u state %u | connmgr %08X flags %02X | sockets %08X | relay sel %u addrs %s %s | lan %u.%u.%u.%u "
              "flags %X | relayOk %u mode %u state9 %u | relayMode %u",
              At<uint8_t>(0x14B82CD), At<uint32_t>(0x14B82D4), At<uint32_t>(0x14B82E4), At<uint8_t>(0x14E5088),
              At<uint32_t>(0x15F3224), At<uint8_t>(0x14B872F), a1, a2, lan & 255, lan >> 8 & 255, lan >> 16 & 255, lan >> 24,
              At<uint32_t>(0xD10350), At<uint8_t>(0xD10454), At<uint32_t>(0xD1043C), At<uint32_t>(0xD09A88),
              At<uint8_t>(0x17B3C1C));
    static char last[512];
    if (strcmp(line, last) != 0) {
        strcpy_s(last, line);
        Log("%s", line);
    }
}
