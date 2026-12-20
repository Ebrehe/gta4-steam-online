#pragma once

#include <string>

namespace gtaiv {

// Takes the voice rows and texts of earlier builds out of FusionFix's menu and text files
// (gtaiv_menu_cleanup.cpp). Only file I/O, safe while the dll loads; the game reads the files later.
void RemoveMenuRows();
extern std::string g_menuCleanupReport;   // what it did, for the log once it is open

// Voice chat settings window (gtaiv_voice_window.cpp). Loads xlive_steamworks_voice.json (next to
// the exe) over the config's voice keys, applies it, and starts the window's thread; hotkey (a
// virtual key) opens and closes the window while the game has the focus. After ConfigLoad.
void VoiceSettingsInit(int hotkey);
// Logs where the game's threads are when it stops rendering for 5 s (gtaiv_watchdog.cpp).
void HangWatchStart();

// The window on the calling thread, shown at once; returns when it is closed (tests).
void RunVoiceWindow();

}
