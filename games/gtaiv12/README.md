# GTA IV Complete Edition 1.2.0.59: online over Steam

`GTAIV.Steamworks.asi` brings multiplayer back to the current Steam version of GTA IV. The game still
contains its multiplayer engine; the plugin opens the phone's Multiplayer entry again and replaces
Rockstar's matchmaking with Steam lobbies and the connection with Steam P2P (relay included, so no
port forwarding).

## Install

1. Install [FusionFix](https://github.com/ThirteenAG/GTAIV.EFLC.FusionFix) first. Any current version
   works (it brings `dinput8.dll` and the `plugins` folder), and this mod keeps working when FusionFix is updated.
2. Extract the zip into the `GTAIV` folder, next to `GTAIV.exe`. It contains `plugins\GTAIV.Steamworks.asi`.
   Coming from an older build of this mod: **delete** `update\!xls_mp`. It is no longer needed and
   overrides FusionFix's newer phone scripts.
3. Start the game through Steam. On the phone choose **Multiplayer**, then **STEAM** (not LAN):
   - one player opens a room with Custom Match;
   - the others find it with Custom Match or Quick Match, or join through a Steam invite.

Every player needs the same build of this plugin. To uninstall, delete `plugins\GTAIV.Steamworks.asi`.

## Voice chat

- **F1** in game opens the voice settings: microphone, speakers, open mic or push-to-talk and its key,
  threshold, volumes, and a "Hear myself" test.
- Who hears whom follows the game's own rules: the match's Voice option, teams and phone calls.
- The microphone opens only while another player is in the game. The game's own microphone switch
  in the pause menu's audio settings applies too.
- Settings are saved to `GTAIV.Steamworks.voice.json` next to `GTAIV.exe`.
- The window opens on top of the game: use windowed or borderless mode (FusionFix), not exclusive fullscreen.
- There is no echo cancellation, so use headphones.

## Settings

The first start creates `GTAIV.Steamworks.ini` next to `GTAIV.exe`. `1` is on, `0` is off.

| Section | Key | What it does |
| --- | --- | --- |
| `fixes` | `background` | The network game keeps running while the window is in the background |
| `fixes` | `lobby_sound` | Players who joined hear cars, crashes and weapons |
| `fixes` | `match_end` | Players who joined get past the results screen |
| `fixes` | `missing_texture` | A placeholder instead of the IMG10 crash |
| `fixes` | `phone_entry` | The Multiplayer entry on FusionFix's phone |
| `fixes` | `steam_label` | The phone shows STEAM instead of LIVE |
| `fixes` | `host_again` | Rooms hosted after an earlier session can be joined |
| `fixes` | `host_closed` | Leave the room when its host closes the game |
| `fixes` | `player_closed` | Drop a player quickly when they close the game |
| `voice` | `enabled` | Voice chat |
| `debug` | `traces` | Detailed log; `0` makes the log much smaller |

## Known limits

- When the host closes the game the room ends; no new host is chosen.
- A player who lost the connection cannot rejoin until the host's game ends.
- Quick Match looks only at the game mode and episode, not at free slots or ping.
- There is no version check between players.
- Leaving a game takes at least 5 seconds.
- Ranked matches, leaderboards and online statistics needed Rockstar's servers and are gone.
- Not tested yet: The Lost and Damned, The Ballad of Gay Tony, rooms with 3 or more players, and the
  phone's LAN entry.

When reporting a problem, attach `GTAIV.Steamworks.log` from the `GTAIV` folder (and the previous
run's `GTAIV.Steamworks.prev.log`). The log contains Steam IDs and names of the players.
