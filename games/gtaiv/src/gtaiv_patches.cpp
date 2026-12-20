// GTA IV 1.0.7.0 / 1.0.8.0 specific code, compiled into xlive.dll for this title only.
//
// Voice chat settings are in a window of their own (gtaiv_voice_window.cpp, F1). PREF_MICROPHONE
// stays on: the game sends voice only while it is, and FusionFix hides its menu row. The log gets
// every change of the game mode (1 while a network game runs), and gtaiv_watchdog.cpp writes where
// the game's threads are when it stops rendering.
//
// Addresses are the exe's preferred ones (image base 0x400000); the exe is DYNAMIC_BASE, so Rebase()
// moves them to where it was loaded. The exe is checked against expected bytes first; any other
// version is left alone.

#include "core/config.h"
#include "core/json.h"
#include "core/steam.h"
#include "core/log.h"
#include "api/xlive.h"
#include "gtaiv_voice.h"

#include <windows.h>
#include <stdint.h>
#include <string>

namespace {

uintptr_t kRequestGameMode = 0x7D4520;      // void __cdecl(int mode): 1 = network
uintptr_t kCurrentGameMode = 0x112D77C;     // int, 1 while a network game runs
uintptr_t kPendingGameMode = 0x112D780;
uint8_t kRequestGameModeBytes[] = { 0x8B, 0x44, 0x24, 0x04, 0xA3, 0x80, 0xD7, 0x12, 0x01 }; // mov eax,[esp+4] ; mov [0x112D780],eax

// The game keeps PREF_* values in one int array (0x10FC0B8) and saves it whole to SETTINGS.CFG.
uintptr_t kPrefs = 0x10FC0B8;
const int kPrefMicrophone = 162;  // PREF_MICROPHONE: the game sends voice only while it is on

int g_voiceWindowKey = VK_F1;   // gtaiv.voice_window_key
const char* g_status = nullptr;
bool g_patched = false;

int Pref(int index)
{
	return ((volatile int*)kPrefs)[index];
}

// The exe's preferred addresses to the loaded ones, and the absolute address inside an expected
// instruction with them.
void Rebase()
{
	const uintptr_t delta = (uintptr_t)GetModuleHandleW(nullptr) - 0x400000;
	for (uintptr_t* address : { &kRequestGameMode, &kCurrentGameMode, &kPendingGameMode, &kPrefs }) {
		*address += delta;
	}
	*(uint32_t*)(kRequestGameModeBytes + 5) = (uint32_t)kPendingGameMode;  // mov [kPendingGameMode],eax
}

bool BytesMatch(uintptr_t address, const uint8_t* expected, size_t size)
{
	MEMORY_BASIC_INFORMATION info = {};
	if (!VirtualQuery((const void*)address, &info, sizeof(info)) || info.State != MEM_COMMIT) {
		return false;
	}
	return memcmp((const void*)address, expected, size) == 0;
}

// Logs the status once the SDK log is open, then every change of the game mode, and keeps the
// game's Microphone setting on.
DWORD WINAPI ModeWatch(void*)
{
	// The log opens in XLiveInitialize, which the game calls a while after it loaded us
	for (int i = 0; i < 240 && !xls::SteamReady(); i++) {
		Sleep(500);
	}
	Sleep(1000);
	if (g_status) {
		XLS_LOG_INFO("%s", g_status);
	}
	if (!gtaiv::g_menuCleanupReport.empty()) {
		XLS_LOG_INFO("gtaiv: %s.", gtaiv::g_menuCleanupReport.c_str());
	}
	if (!g_patched) {
		return 0;
	}
	int last = *(volatile int*)kCurrentGameMode;
	bool micForced = false;
	for (;;) {
		Sleep(200);
		int now = *(volatile int*)kCurrentGameMode;
		if (now != last) {
			XLS_LOG_INFO("gtaiv: game mode %d -> %d (pending %d).", last, now, *(volatile int*)kPendingGameMode);
			last = now;
		}
		// Muting is the voice window's business; the game's own switch stays on
		if (Pref(kPrefMicrophone) == 0) {
			((volatile int*)kPrefs)[kPrefMicrophone] = 1;
			if (!micForced) {
				XLS_LOG_INFO("gtaiv: the game's Microphone setting was off, turned on (mute is in the voice window).");
				micForced = true;
			}
		}
	}
}

// End of XLiveInitialize, on the game's thread: the config is loaded
void OnTitleInit()
{
	gtaiv::VoiceSettingsInit(g_voiceWindowKey);
	gtaiv::HangWatchStart();
}

void ReadSettings()
{
	wchar_t path[MAX_PATH] = {};
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&ReadSettings, &self);
	GetModuleFileNameW(self, path, MAX_PATH);
	std::wstring file = path;
	file = file.substr(0, file.find_last_of(L"\\/") + 1) + L"xlive_steamworks.json";
	HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return;
	}
	std::string text;
	char buffer[4096];
	DWORD read = 0;
	while (ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) && read) {
		text.append(buffer, read);
	}
	CloseHandle(handle);
	xls::Json root;
	if (xls::Json::Parse(text, root, nullptr)) {
		g_voiceWindowKey = xls::ParseVirtualKey(root["gtaiv"]["voice_window_key"], g_voiceWindowKey);
	}
}

struct Installer {
	Installer()
	{
		wchar_t exe[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		std::wstring name = exe;
		name = name.substr(name.find_last_of(L"\\/") + 1);
		if (_wcsicmp(name.c_str(), L"GTAIV.exe") != 0) {
			return;
		}
		ReadSettings();
		gtaiv::RemoveMenuRows();
		Rebase();
		xls::SetTitleInitHook(&OnTitleInit);
		// Same exe as the addresses: the mode switch and the settings array are where we expect them
		g_patched = BytesMatch(kRequestGameMode, kRequestGameModeBytes, sizeof(kRequestGameModeBytes));
		if (!g_patched) {
			g_status = "gtaiv: exe is not 1.0.7.0/1.0.8.0 as expected, the game mode log and the Microphone setting are left alone.";
		}
		CloseHandle(CreateThread(nullptr, 0, ModeWatch, nullptr, 0, nullptr));
	}
};

Installer g_installer;

}
