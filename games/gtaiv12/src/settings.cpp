// GTAIV.Steamworks.ini: see settings.h.
#include "settings.h"

#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <string>

#include "gtaiv12.h"

namespace g12 {
namespace {

Settings g_settings;

std::wstring IniPath() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    return s.substr(0, s.find_last_of(L"\\/") + 1) + L"GTAIV.Steamworks.ini";
}

struct Key {
    const wchar_t* section;
    const wchar_t* name;
    bool Settings::*field;
    const wchar_t* comment;
};

const Key kKeys[] = {
    {L"fixes", L"background", &Settings::background, L"network game keeps running in the background"},
    {L"fixes", L"lobby_sound", &Settings::lobbySound, L"players who joined hear cars, crashes, weapons"},
    {L"fixes", L"match_end", &Settings::matchEnd, L"players who joined get past the results screen"},
    {L"fixes", L"missing_texture", &Settings::missingTexture, L"placeholder instead of the IMG10 crash"},
    {L"fixes", L"phone_entry", &Settings::phoneEntry, L"Multiplayer on FusionFix's phone"},
    {L"fixes", L"steam_label", &Settings::steamLabel, L"the phone shows STEAM instead of LIVE"},
    {L"fixes", L"host_again", &Settings::hostAgain, L"host joinable rooms again after a session"},
    {L"fixes", L"host_closed", &Settings::hostClosed, L"leave the room when its host closes the game"},
    {L"fixes", L"player_closed", &Settings::playerClosed, L"drop a player at once when they close the game"},
    {L"voice", L"enabled", &Settings::voice, L"voice chat (F1: settings)"},
    {L"debug", L"traces", &Settings::traces, L"log the watched network functions (large log)"},
};

}  // namespace

void SettingsLoad() {
    std::wstring ini = IniPath();
    bool exists = GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!exists) {
        // A commented default file; GetPrivateProfileInt ignores the ';' lines.
        if (FILE* f = _wfopen(ini.c_str(), L"w")) {
            fputs("; GTAIV.Steamworks settings: 1 on, 0 off. Read when the game starts.\n", f);
            const wchar_t* section = L"";
            for (const Key& k : kKeys) {
                if (wcscmp(section, k.section) != 0) {
                    section = k.section;
                    fwprintf(f, L"\n[%s]\n", section);
                }
                fwprintf(f, L"; %s\n%s=%d\n", k.comment, k.name, (g_settings.*k.field) ? 1 : 0);
            }
            fclose(f);
        }
    }
    std::wstring off;
    for (const Key& k : kKeys) {
        int def = (g_settings.*k.field) ? 1 : 0;
        g_settings.*k.field = GetPrivateProfileIntW(k.section, k.name, def, ini.c_str()) != 0;
        if (!(g_settings.*k.field)) off += std::wstring(L" ") + k.section + L"." + k.name;
    }
    char text[512];
    WideCharToMultiByte(CP_UTF8, 0, off.empty() ? L" none" : off.c_str(), -1, text, sizeof text, nullptr, nullptr);
    Log("settings: GTAIV.Steamworks.ini %s; switched off:%s", exists ? "read" : "created with the defaults", text);
}

const Settings& Cfg() { return g_settings; }

}  // namespace g12
