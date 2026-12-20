// GTA IV 1.2.0.59 port: helpers shared by the ASI's game-side files (game.cpp).
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

#include "addresses.h"
#include "gtaiv12.h"

namespace g12 {

// GTAIV.exe's load address; every RVA in addresses.h is relative to it.
uint8_t* Base();

template <class T>
T& Field(void* p, size_t off) {
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + off);
}

// The bytes at rva are these (hex text, two digits per byte).
bool Matches(uint32_t rva, const char* hex);
// fn starts with a jmp rel32 that another plugin (FusionFix, a newer version of it, another ASI) put
// there: we then chain behind that hook instead of giving up on the function.
bool HookedByOther(uint32_t rva);
// The function's original first bytes are these, or another plugin has hooked it (see Detour).
bool Hookable(uint32_t rva, const char* hex);
// Detour fn to `to`; returns a trampoline running the original (stolen bytes must be whole
// instructions without relative operands). If another plugin already jumps away from fn, the
// trampoline jumps where it did, so both hooks run (ours first) and the original still runs last.
void* Detour(uint32_t rva, size_t stolen, void* to);
// Replace n code bytes after checking the original ones; logs "fix: <name> ...".
bool PatchBytes(const char* name, uint32_t rva, const char* expect, const uint8_t* bytes, size_t n);

// "module+offset" for a code address, or false when it is in no loaded module.
bool ModuleOffset(uintptr_t a, char* out, size_t n);
// Logs the return addresses on the current stack (module+offset), innermost first.
void LogCallers(const char* what);
// Class name of a polymorphic object from its RTTI, "?" if unreadable.
const char* RttiName(const void* obj);

uint32_t NetState();  // 0 off ... 8 lobby / playing, 10 match started (see addresses.h)
bool InNetGame();     // a network game is running (started, or the net state is not 0)

// Checks every function and patch site the ASI uses against 1.2.0.59 and logs one summary line,
// plus one line per site that differs. Each feature still checks its own sites before using them.
void CheckSites();

// Game thread bookkeeping (net_direct.cpp), for the crash log and the watchdog.
extern volatile DWORD g_gameThread, g_lastPump;
extern const char* volatile g_phase;  // what our code on the game thread is doing; "game" otherwise

}  // namespace g12
