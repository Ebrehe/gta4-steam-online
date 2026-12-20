// Small game fixes, each behind its own switch in GTAIV.Steamworks.ini (settings.h).
//
// lobby_sound: the audio mixer (0x8C2F10) ducks the SFX category to silence while 0x47C140 says we
// are in a network game and byte 0x11618FB is clear; players who joined stayed without car, crash and
// weapon sounds. Skip the duck: jnz -> jmp at 0x8C31AF.
// match_end: script native at 0xBDB8B0 answers "session started" with net state == 10 (0x47B8E0);
// a joiner that never reached 10 waits forever on the results screen. Ask "in a network game"
// (0x47C2D0, byte 0x17F5EB0) instead.
// background: on focus loss the window proc sets the block byte 0xC5B48F, and 0x59D4C0 (which also
// asks IsIconic) then pauses the game, so a match stops and the player is kicked. While unfocused in
// a network game keep the byte clear, answer IsIconic with FALSE and drop the stale input.
#include <cstring>
#include <cwchar>

#include "internal.h"
#include "settings.h"

namespace g12 {
namespace {

volatile LONG g_bgActive = 0;  // unfocused in a network game: keep running
BOOL(WINAPI* Orig_IsIconic)(HWND) = nullptr;

// The window loop (0x420E90) sleeps and repeats while the focus-lost byte and the block byte are both
// set, without coming back to our frame hook. A display reset can set the block byte mid-frame, so clear
// it here too: answering TRUE once makes the loop sleep 100 ms, see the 0 and return.
BOOL WINAPI Hook_IsIconic(HWND w) {
    if (!InNetGame()) return Orig_IsIconic(w);
    uint8_t* b = Base();
    if (!b[kFocusBlock] || !b[kFocusActive]) return FALSE;
    b[kFocusBlock] = 0;
    return TRUE;
}

// missing_texture: 0x434780 loads a loose "<name>.dds" for a texture referenced by name (ecx) through
// 0x433A40. When that fails and the level byte 0x1108354 is >= 2 it raises "FATAL ERROR: IMG10" and
// the game exits; below that level it silently uses a placeholder texture. A player whose install lacks
// one of these files could not host. Keep the placeholder path in every case and log the name.
int LoadDdsChecked(const char* name, uintptr_t edx) {
    int r = reinterpret_cast<int(__fastcall*)(const char*, uintptr_t)>(Base() + kDdsLoad)(name, edx);
    static LONG logged = 0;
    if (!r && InterlockedIncrement(&logged) <= 20) {
        char buf[128] = "?";
        __try {
            strncpy_s(buf, name, _TRUNCATE);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Log("fix: missing_texture: \"%s.dds\" could not be loaded (IMG10), placeholder used; net state %u", buf, NetState());
        static LONG traced = 0;
        if (InterlockedIncrement(&traced) <= 5) LogCallers("fix: missing_texture:");
    }
    return r;
}

int __fastcall Hook_LoadDds(const char* name, uintptr_t edx) { return LoadDdsChecked(name, edx); }

// Phone "Multiplayer" entry with FusionFix, whatever its version: FusionFix ships its own phone scripts,
// which hide the entry while GET_CONTROL_VALUE(99, 98) is non-zero, and FusionFix answers 1 there (pad
// 99 does not exist; the game never asks it). Answer 0 at the native's handler (0xB98280, cdecl ctx:
// +0 result pointer, +8 arguments) so FusionFix's own current scripts show the entry; no copies of
// its scripts are shipped any more. FusionFix redirects a call inside this handler, we take the
// entry, so the order of the two does not matter. The stock scripts ask native 0x2C89A1F9 instead
// (MP gate in gtaiv12_main.cpp).
void(__cdecl* Orig_ControlValue)(uint32_t**) = nullptr;

void __cdecl Hook_ControlValue(uint32_t** ctx) {
    if (ctx && ctx[2] && ctx[2][0] == 99) {
        static LONG logged = 0;
        if (InterlockedIncrement(&logged) <= 3) Log("phone: control value (99, %u) asked by a script", ctx[2][1]);
        if (ctx[2][1] == 98) {
            *ctx[0] = 0;
            return;
        }
    }
    Orig_ControlValue(ctx);
}

// steam_label: the phone's Multiplayer menu offers "LIVE" and "LAN" (labels CPGO_ONLINE_0 and _1 in
// every language and episode); our online play goes through Steam, so show STEAM for the first. The
// scripts ask CText::Get (0x8C5BE0) by label, other code may ask the hash lookup (0x8C5AE0) directly;
// answer both. FusionFix hooks the same two functions for its own texts: whoever comes first, both
// hooks run (see Detour). Their first 8 bytes are sub esp,imm8 and mov eax,[cookie]: no relative operands.
uint32_t TextHash(const char* s) {  // rage's atStringHash (Jenkins one-at-a-time, lower case), as the GXT keys
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        h += static_cast<uint8_t>(c), h += h << 10, h ^= h >> 6;
    }
    h += h << 3, h ^= h >> 11, h += h << 15;
    return h;
}

const uint32_t kOnlineLiveHash = TextHash("CPGO_ONLINE_0");
const wchar_t kSteamText[] = L"STEAM";
const wchar_t*(__fastcall* Orig_TextGet)(void*, void*, const char*) = nullptr;
const wchar_t*(__fastcall* Orig_TextByKey)(void*, void*, uint32_t, int) = nullptr;

const wchar_t* __fastcall Hook_TextGet(void* text, void* edx, const char* label) {
    __try {
        if (label && TextHash(label) == kOnlineLiveHash) return kSteamText;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return Orig_TextGet(text, edx, label);
}

const wchar_t* __fastcall Hook_TextByKey(void* text, void* edx, uint32_t hash, int a3) {
    if (hash == kOnlineLiveHash) return kSteamText;
    return Orig_TextByKey(text, edx, hash, a3);
}

void InstallSteamLabel() {
    if (!Hookable(kTextGet, "83ec44a1") || !Hookable(kTextByKey, "83ec48a1")) {
        Log("fix: steam_label: the game's text lookup differs, the phone keeps LIVE");
        return;
    }
    Orig_TextGet = reinterpret_cast<const wchar_t*(__fastcall*)(void*, void*, const char*)>(Detour(kTextGet, 8, reinterpret_cast<void*>(Hook_TextGet)));
    Orig_TextByKey = reinterpret_cast<const wchar_t*(__fastcall*)(void*, void*, uint32_t, int)>(Detour(kTextByKey, 8, reinterpret_cast<void*>(Hook_TextByKey)));
    Log(Orig_TextGet && Orig_TextByKey ? "fix: steam_label: the phone shows STEAM instead of LIVE" : "fix: steam_label hook FAILED");
}

// Script copies from older builds of this mod override FusionFix's own (newer) phone scripts.
void WarnOldScriptCopies() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return;
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"update\\!xls_mp");
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
        Log("WARNING: update\\!xls_mp from an older build of this mod is still installed: it overrides FusionFix's own "
            "phone scripts. Delete that folder; this build no longer needs it.");
}

void InstallBackground() {
    auto slot = reinterpret_cast<void**>(Base() + kIsIconicIat);
    void* isIconic = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "IsIconic"));
    if (*slot == reinterpret_cast<void*>(Hook_IsIconic)) return;
    if (!*slot) {
        Log("fix: background: IsIconic import not where expected, not applied");
        return;
    }
    if (*slot != isIconic) Log("fix: background: IsIconic was already redirected by another plugin; chained behind it");
    Orig_IsIconic = reinterpret_cast<BOOL(WINAPI*)(HWND)>(*slot);
    DWORD old;
    if (VirtualProtect(slot, 4, PAGE_READWRITE, &old)) {
        *slot = reinterpret_cast<void*>(Hook_IsIconic);
        VirtualProtect(slot, 4, old, &old);
        Log("fix: background applied (multiplayer keeps running without focus)");
    }
}

}  // namespace

void InstallGameFixes() {
    const Settings& s = Cfg();
    if (s.lobbySound) {
        const uint8_t jmp[] = {0xEB, 0x04};
        PatchBytes("lobby_sound", kSfxDuckJump, "7504", jmp, sizeof jmp);
    }
    if (s.matchEnd) {
        uint8_t call[5] = {0xE8};
        *reinterpret_cast<int32_t*>(call + 1) = static_cast<int32_t>(kNetGameRunning - (kMatchEndCall + 5));
        PatchBytes("match_end", kMatchEndCall, "e82b008aff", call, sizeof call);
    }
    if (s.phoneEntry) {
        if (Hookable(kControlValue, "568b742408")) {
            Orig_ControlValue = reinterpret_cast<void(__cdecl*)(uint32_t**)>(Detour(kControlValue, 5, reinterpret_cast<void*>(Hook_ControlValue)));
            Log(Orig_ControlValue ? "fix: phone: Multiplayer entry shown with FusionFix's own phone scripts (any version)"
                                  : "fix: phone: control value hook FAILED");
        } else {
            Log("fix: phone: control value handler differs, FusionFix's phone may hide Multiplayer");
        }
    }
    WarnOldScriptCopies();
    if (s.steamLabel) InstallSteamLabel();
    if (s.missingTexture) {
        if (Matches(kDdsLoadCall, "e8bbf2ffff85c0752f833d") && Matches(kDdsFatalJump, "7c0f")) {
            uint8_t hook[5] = {0xE8};
            *reinterpret_cast<int32_t*>(hook + 1) = static_cast<int32_t>(
                reinterpret_cast<uintptr_t>(&Hook_LoadDds) - reinterpret_cast<uintptr_t>(Base() + kDdsLoadCall + 5));
            const uint8_t jmp2[] = {0xEB, 0x0F};
            PatchBytes("missing_texture (log)", kDdsLoadCall, "e8bbf2ffff", hook, sizeof hook);
            PatchBytes("missing_texture (not fatal)", kDdsFatalJump, "7c0f", jmp2, sizeof jmp2);
        } else {
            Log("fix: missing_texture bytes differ, not applied");
        }
    }
    if (s.background) InstallBackground();
}

// Game thread, every network frame. The block byte is held at 0 for the whole network game (a change of
// display mode sets it again) and restored afterwards, so story mode still pauses.
void BackgroundTick() {
    if (!Orig_IsIconic) return;
    uint8_t* b = Base();
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    bool lost = b[kFocusActive] || !fg || pid != GetCurrentProcessId();
    bool inNet = InNetGame();
    static bool wasNet = false;
    static uint8_t savedBlock = 0;
    static DWORD since = 0, frames = 0;
    if (inNet != wasNet) {
        if (inNet) savedBlock = b[kFocusBlock];
        b[kFocusBlock] = inNet ? 0 : savedBlock;
        wasNet = inNet;
        if (b[kFocusActive]) reinterpret_cast<void(__cdecl*)()>(b + kApplyFocus)();  // sound, "joinable" follow
    }
    if (inNet) b[kFocusBlock] = 0;
    if (inNet && lost) {
        if (!g_bgActive) {
            InterlockedExchange(&g_bgActive, 1);
            since = GetTickCount(), frames = 0;
            Log("background: focus lost in a network game, keeps running");
        }
        // The slow-PC kick counter stays 0 (a hidden window may be slowed down), and keys held when the
        // focus went away would stay down: clear the game's input state.
        b[kSlowSeconds] = 0;
        memset(b + kKeyState, 0, kKeyStateSize);
        static const uint32_t kInputWords[] = {0x14B7A68, 0x14B7A6C, 0x14B7A70, 0x14B7A74, 0x14B7A7C, 0x14B7A84, 0x14B7A88};
        for (uint32_t off : kInputWords) Field<uint32_t>(b + off, 0) = 0;
        ++frames;
    } else if (g_bgActive) {
        InterlockedExchange(&g_bgActive, 0);
        Log("background: back after %lu ms, %lu frames", GetTickCount() - since, frames);
    }
}

}  // namespace g12
