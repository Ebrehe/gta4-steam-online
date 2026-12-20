// GTA IV Complete Edition (1.2.0.59) multiplayer port: ASI plugin, loaded by the Ultimate ASI Loader
// that ships with FusionFix (dinput8.dll). See README.md.
//
// Step 1: re-enable the phone's Multiplayer entry. In 1.2 Rockstar gated it (spcellphonemain,
// spcellphonenetwork, spcellphonetutorial; TLAD/TBoGT copies and TLAD billy2) behind a new script
// native, hash 0x2C89A1F9, whose handler calls a function that is just `jmp <xor al,al; ret>`.
// We make that handler answer true. Nothing else in the exe calls the gate function.
#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "gtaiv12.h"
#include "settings.h"

FILE* g_log = nullptr;

void Log(const char* fmt, ...) {
    static CRITICAL_SECTION cs;
    static bool init = (InitializeCriticalSection(&cs), true);
    (void)init;
    if (!g_log) return;
    EnterCriticalSection(&cs);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&cs);
}

namespace {

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

struct Image {
    uint8_t* base = nullptr;
    uint8_t* text = nullptr;
    size_t textSize = 0;
    DWORD textRaw = 0;  // file offset of .text
};

bool GetImage(Image& img) {
    img.base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(img.base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(img.base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 6) == 0) {
            img.text = img.base + sec->VirtualAddress;
            img.textSize = sec->Misc.VirtualSize;
            img.textRaw = sec->PointerToRawData;
            return true;
        }
    }
    return false;
}

// Pattern with -1 as wildcard.
uint8_t* Find(const Image& img, const int* pat, size_t n) {
    for (size_t i = 0; i + n <= img.textSize; ++i) {
        size_t k = 0;
        while (k < n && (pat[k] < 0 || img.text[i + k] == static_cast<uint8_t>(pat[k]))) ++k;
        if (k == n) return img.text + i;
    }
    return nullptr;
}

uint8_t* CallTarget(uint8_t* at) { return at + 5 + *reinterpret_cast<int32_t*>(at + 1); }

bool Write(uint8_t* at, const void* bytes, size_t n) {
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// The first .text pages are encrypted on disk and unpacked by the .rkstr stub after start. Patch only
// once that happened, so we never race the unpacker; the bytes we patch are plaintext either way.
bool WaitForUnpack(const Image& img) {
    uint8_t disk[64] = {};
    std::wstring exe = ExeDir() + L"GTAIV.exe";
    if (FILE* f = _wfopen(exe.c_str(), L"rb")) {
        fseek(f, static_cast<long>(img.textRaw), SEEK_SET);
        fread(disk, 1, sizeof disk, f);
        fclose(f);
    }
    for (int i = 0; i < 1200; ++i) {  // up to 2 minutes
        if (memcmp(img.text, disk, sizeof disk) != 0) return true;
        Sleep(100);
    }
    return false;
}

void EnableMultiplayerGate(const Image& img) {
    // push <handler>; push 0x2C89A1F9; call <register>
    const int reg[] = {0x68, -1, -1, -1, -1, 0x68, 0xF9, 0xA1, 0x89, 0x2C, 0xE8};
    uint8_t* site = Find(img, reg, sizeof reg / sizeof *reg);
    if (!site) {
        Log("MP gate: native 0x2C89A1F9 registration not found (unsupported exe?)");
        return;
    }
    uint8_t* handler = *reinterpret_cast<uint8_t**>(site + 1);
    Log("MP gate: native 0x2C89A1F9 handler at exe+0x%X", static_cast<unsigned>(handler - img.base));
    if (handler[0] == 0xB0 && handler[1] == 0x01) {
        Log("MP gate: already patched");
        return;
    }
    if (handler[0] != 0xE8) {
        Log("MP gate: handler does not start with a call (%02X), left alone", handler[0]);
        return;
    }
    uint8_t* gate = CallTarget(handler);
    uint8_t* body = gate[0] == 0xE9 ? CallTarget(gate) : gate;
    bool isFalse = (body[0] == 0x32 || body[0] == 0x30) && body[1] == 0xC0 && body[2] == 0xC3;
    if (!isFalse) {
        Log("MP gate: gate function is not a constant false (%02X %02X %02X), left alone", body[0], body[1], body[2]);
        return;
    }
    const uint8_t patch[5] = {0xB0, 0x01, 0x90, 0x90, 0x90};  // mov al,1 (the handler then stores al)
    Log(Write(handler, patch, sizeof patch) ? "MP gate: patched, phone Multiplayer entry enabled"
                                            : "MP gate: VirtualProtect failed");
}

DWORD WINAPI Main(LPVOID) {
    Image img;
    if (!GetImage(img)) {
        Log("no .text section");
        return 0;
    }
    if (!WaitForUnpack(img)) Log("unpack not observed after 2 minutes, patching anyway");
    g12::SettingsLoad();
    EnableMultiplayerGate(img);
    MatchmakingInstallHooks();
    DirectInstallHooks();  // before the traces: they skip functions that are already patched
    if (g12::Cfg().traces) TraceInstallHooks();
    else Log("trace: off ([debug] traces=0)");
    VoiceInstall();
    TunnelRun();
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        std::wstring log = ExeDir() + L"GTAIV.Steamworks.log";
        // Keep the previous run's log: after a crash the player usually restarts before sending it.
        MoveFileExW(log.c_str(), (ExeDir() + L"GTAIV.Steamworks.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
        g_log = _wfopen(log.c_str(), L"w");
        Log("GTAIV.Steamworks (1.2 port) loaded, base %p", GetModuleHandleW(nullptr));
        TunnelInstallHooks();
        if (HANDLE t = CreateThread(nullptr, 0, Main, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
