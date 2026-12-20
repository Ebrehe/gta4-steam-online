// GTAIV.Steamworks.ini next to GTAIV.exe: switches for the ASI's features (settings.cpp).
// Missing keys use the defaults below; a missing file is written with them, so players can see
// what there is. Read once at start.
#pragma once

namespace g12 {

struct Settings {
    // [fixes]
    bool background = true;      // a network game keeps running while the window is in the background
    bool lobbySound = true;      // players who joined hear cars, crashes and weapons
    bool matchEnd = true;        // players who joined get past the results screen
    bool missingTexture = true;  // a missing loose texture uses a placeholder instead of IMG10
    bool phoneEntry = true;      // "Multiplayer" on FusionFix's phone
    bool steamLabel = true;      // the phone's network choice reads STEAM instead of LIVE
    bool hostAgain = true;       // a PC that left a session can host joinable rooms again
    bool hostClosed = true;      // leave the room at once when its host closes the game
    bool playerClosed = true;    // drop a player at once when they close the game
    // [voice]
    bool voice = true;           // voice chat (F1 opens its settings)
    // [debug]
    bool traces = true;          // log the network functions the port watches (large log)
};

void SettingsLoad();
const Settings& Cfg();

}  // namespace g12
