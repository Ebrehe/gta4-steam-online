// Helpers shared by the ASI's game-side files: code checks, hooks, patches, stack logging.
#include "game.h"

#include <cstdio>
#include <cstring>

namespace g12 {

uint8_t* Base() { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)); }

bool Matches(uint32_t rva, const char* hex) {
    const uint8_t* p = Base() + rva;
    for (; hex[0] && hex[1]; hex += 2, ++p) {
        unsigned v;
        sscanf_s(hex, "%2x", &v);
        if (*p != v) return false;
    }
    return true;
}

bool HookedByOther(uint32_t rva) { return Base()[rva] == 0xE9; }

bool Hookable(uint32_t rva, const char* hex) { return Matches(rva, hex) || HookedByOther(rva); }

void* Detour(uint32_t rva, size_t stolen, void* to) {
    uint8_t* fn = Base() + rva;
    auto tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;
    if (HookedByOther(rva)) {
        uint8_t* theirs = fn + 5 + *reinterpret_cast<int32_t*>(fn + 1);
        tramp[0] = 0xE9;
        *reinterpret_cast<int32_t*>(tramp + 1) = static_cast<int32_t>(theirs - (tramp + 5));
        Log("hook: exe+0x%X was already hooked by another plugin; chained behind it", rva);
    } else {
        memcpy(tramp, fn, stolen);
        tramp[stolen] = 0xE9;
        *reinterpret_cast<int32_t*>(tramp + stolen + 1) = static_cast<int32_t>(fn + stolen - (tramp + stolen + 5));
    }
    DWORD old;
    VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    *reinterpret_cast<int32_t*>(fn + 1) = static_cast<int32_t>(static_cast<uint8_t*>(to) - (fn + 5));
    VirtualProtect(fn, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    return tramp;
}

bool PatchBytes(const char* name, uint32_t rva, const char* expect, const uint8_t* bytes, size_t n) {
    uint8_t* at = Base() + rva;
    if (memcmp(at, bytes, n) == 0) return Log("fix: %s already applied", name), true;
    if (!Matches(rva, expect)) return Log("fix: %s bytes differ, not applied", name), false;
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    Log("fix: %s applied", name);
    return true;
}

bool ModuleOffset(uintptr_t a, char* out, size_t n) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(a), &mod) || !mod)
        return false;
    char path[MAX_PATH] = "?";
    GetModuleFileNameA(mod, path, MAX_PATH);
    const char* file = strrchr(path, '\\');
    sprintf_s(out, n, "%s+%X", file ? file + 1 : path, static_cast<unsigned>(a - reinterpret_cast<uintptr_t>(mod)));
    return true;
}

// Return addresses on the stack: values right after a call instruction in executable memory.
void LogCallers(const char* what) {
    uintptr_t sp = reinterpret_cast<uintptr_t>(&what);
    char line[1024] = "";
    size_t used = 0;
    int found = 0;
    __try {
        for (uintptr_t at = sp; at < sp + 0x1000 && found < 14; at += 4) {
            uintptr_t v = *reinterpret_cast<const uintptr_t*>(at);
            if (v < 0x10000) continue;
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(reinterpret_cast<void*>(v - 6), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
                !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
                continue;
            const uint8_t* c = reinterpret_cast<const uint8_t*>(v);
            if (!(c[-5] == 0xE8 || c[-2] == 0xFF || c[-3] == 0xFF || c[-6] == 0xFF)) continue;
            char m[96];
            if (!ModuleOffset(v, m, sizeof m)) continue;
            used += sprintf_s(line + used, sizeof line - used, " %s", m);
            ++found;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    Log("%s called from:%s", what, line);
}

const char* RttiName(const void* obj) {
    __try {
        auto vt = *reinterpret_cast<const uintptr_t* const*>(obj);
        auto col = reinterpret_cast<const uintptr_t*>(vt[-1]);
        return reinterpret_cast<const char*>(col[3] + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}

uint32_t NetState() { return Field<uint32_t>(Base() + kNetState, 0); }

bool InNetGame() { return Base()[kNetGameActive] || NetState() != 0; }

namespace {

struct Site {
    const char* name;
    uint32_t rva;
    const char* bytes;  // original bytes at rva (absolute addresses left out)
};

// Everything the ASI hooks, patches or calls in GTAIV.exe. The voice sites belong to voice12.cpp.
const Site kSites[] = {
    {"local peer address", kGetLocalPeerAddress, "558bec83e4f883ec18"},
    {"tunnel cache lookup", kTunnelCacheLookup, "83790c0053558d690c"},
    {"create socket", kCreateSocket, "83ec10833d"},
    {"socket receive", kSocketRecv, "81ec8c000000"},
    {"connmgr on packet", kConnMgrOnPacket, "558bec83e4f8"},
    {"network frame", kNetFrame, "558bec83e4f8"},
    {"raw send", kRawSend, "81ec14040000"},
    {"key lookup (exchange)", kKeyLookupExchange, "83ec10833d"},
    {"key lookup (tunnel)", kKeyLookupTunnel, "5356578b3d"},
    {"address pair ==", kPairEq, "8b542404668b4104"},
    {"address pair !=", kPairNe, "8b542404668b4104"},
    {"search condition matcher", kFilterMatch, "518b41205356"},
    {"lobby list query", kBrowseQuery, "81ec08060000"},
    {"lobby list collect", kBrowseTick, "a1"},
    {"find game", kFindGame, "558bec83e4f8"},
    {"start session", kStartSession, "803d"},
    {"operation pending", kOpPending, "833d"},
    {"detail slot clear", kSlotClear, "558bec83e4f85153568bf157833e00"},
    {"kick player", kKickPlayer, "568bf1b9"},
    {"set pending invite", kSetPendingInvite, "568bf1e8"},
    {"pending invite busy", kPendingBusy, "83b9d400000002"},
    {"focus changed", kApplyFocus, "51ff35"},
    {"control value", kControlValue, "568b742408"},
    {"text get", kTextGet, "83ec44a1"},
    {"text get by hash", kTextByKey, "83ec48a1"},
    {"dds load", kDdsLoad, "558bec83e4f8"},
    {"lobby_sound site", kSfxDuckJump, "7504"},
    {"match_end site", kMatchEndCall, "e82b008aff"},
    {"missing_texture call", kDdsLoadCall, "e8bbf2ffff85c0752f833d"},
    {"missing_texture jump", kDdsFatalJump, "7c0f"},
    {"voice headset A", 0x89EA4, "6a006a01"},
    {"voice headset B", 0x89F98, "6a006a01"},
    {"voice allowed", 0x89E61, "0f95442414"},
    {"voice talking", 0x884E0, "f681a825000001"},
};

}  // namespace

void CheckSites() {
    int ok = 0, chained = 0, bad = 0;
    for (const Site& s : kSites) {
        if (Matches(s.rva, s.bytes)) {
            ++ok;
        } else if (HookedByOther(s.rva)) {
            ++chained;
            Log("sites: %s (exe+0x%X) is hooked by another plugin; ours will chain behind it", s.name, s.rva);
        } else {
            ++bad;
            Log("sites: %s (exe+0x%X) differs from 1.2.0.59; that feature stays off", s.name, s.rva);
        }
    }
    Log("sites: %d of %d match GTAIV.exe 1.2.0.59, %d hooked by another plugin, %d differ", ok,
        static_cast<int>(sizeof kSites / sizeof kSites[0]), chained, bad);
}

}  // namespace g12
