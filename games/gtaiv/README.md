# GTA IV on xlive-steamworks

Replaces the dead GFWL `xlive.dll` of GTA IV **1.0.7.0 / 1.0.8.0** (the GFWL builds, EFLC included
through the same exe) with [xlive-steamworks](https://github.com/sokie/xlive-steamworks), so
multiplayer runs on Steam lobbies and Steam P2P under app **12210** (GTA IV: The Complete Edition).
For the current Steam version (1.2.0.59) use the plugin in [`games/gtaiv12`](../gtaiv12) instead.

| GTA IV (GFWL) | On Steam |
| --- | --- |
| Sign-in, gamertag | Steam account and persona name |
| Session create/search/join (`XSession*`, 115 ordinals imported by GTAIV.exe, all exported) | Steam lobbies of app 12210, worldwide distance filter |
| Secure net (`XNet*`, VDP sockets, QoS) | `ISteamNetworkingMessages`, Steam relay when direct fails |
| Invites, join friend | Steam overlay invite, "Join game" |
| Voice | Our own Opus voice (or Steam voice), settings window on F1 |
| Achievements | 55 of 65 mapped to the Steam CE achievements; the 10 GFWL multiplayer ones stay local |
| Leaderboards | not created (app 12210 has none) |

## Install

1. Steam running, game folder is the `GTAIV` folder with `GTAIV.exe` 1.0.8.0.
2. From this folder: `powershell -ExecutionPolicy Bypass -File install.ps1 -GameDir "<...>\Grand Theft Auto IV\GTAIV"`
   - backs up `xlive.dll`, `steam_api.dll`, `steam_appid.txt` into `xlive-steamworks-backup\`
   - renames `GFWLActivator.asi` / `GFWLProtectionDisabler2019.asi` to `.asi.off` (they patch the real GFWL dll)
   - copies `xlive.dll`, `steam_api.dll`, `xlive_steamworks.json`
3. `uninstall.ps1` restores everything.

## Saves

Saves live in `%LOCALAPPDATA%\Rockstar Games\GTA IV\savegames\user_<XUID>`. The XUID becomes
`0009000000000000 | SteamAccountId`, so the game starts on an empty profile. `import-save.ps1`
copies the `SGTA*` files of an old profile over. Keep ZolikaPatch `SavegameFix=1`.

## Multiplayer notes

- Every player needs the same exe version (1.0.8.0) and the same `xlive.dll` build.
- ZolikaPatch MP fixes (`BetterMPSync`, `MPNikoCrashFix`, `BadPlayerModelCrashFix`) can stay on.
- Log: `xlive_steamworks.log` next to the exe; set `log.level` to `debug` in the json when reporting a problem.

## GTA IV extras (`xlive_steamworks.json`)

| Key | Default | What it does |
| --- | --- | --- |
| `gtaiv.voice_window_key` | `F1` | Opens and closes the voice chat settings window (see below). `F1`-`F24`, a letter, or a virtual-key number. |
| `voice.push_to_talk` / `voice.push_to_talk_key` | `false` / `CAPSLOCK` | Defaults until the window saves its own choices. |

## Voice (Opus)

`voice.engine = "opus"` (default) replaces Steam voice with our own path: WASAPI microphone and
output, Opus 48 kHz mono in 20 ms frames (about 24-32 kbps, in-band FEC), a jitter buffer per
talker (60 ms start, 300 ms cap) and lost-frame concealment, all talkers mixed into one output.
The packets travel inside the game's own voice messages; packets from a Steam-voice client are
still played. Every player needs this build to hear the others' Opus voice.

## Voice chat settings window (F1)

F1 in game (the game window has the focus) opens a window of its own over the game; F1 again,
Esc or Close shuts it and gives the focus back to the game. The game runs `-windowed` (or FusionFix
borderless) for this; in exclusive fullscreen the game minimizes while the window is up.

| Setting | What it does |
| --- | --- |
| Nickname | Your name in game instead of the Steam name (15 characters, empty = Steam name). The game reads it when a match starts, so it shows from the next match; other players with this build see it too |
| Microphone device | Default (Windows' communications device) or any connected microphone |
| Level / Threshold | Live microphone level; in open-mic mode frames under the orange line are not sent, the left end sends always. Green = being sent |
| Mic volume | Microphone gain, 0-300% |
| Mode, Talk key | Open mic or push-to-talk; click the key button and press any key or mouse button (Esc cancels) |
| Mute | Sends nothing |
| Speakers device, Volume | Where the other players are heard, 0-300% |
| Hear myself | Plays your own encoded voice back while the window is open (microphone test) |

Every change applies at once and is saved to `xlive_steamworks_voice.json` next to the exe (over
the json's `voice` keys at the next start). A saved device that is unplugged keeps its place and the
default plays until it is back. The game's own Microphone switch (`PREF_MICROPHONE`, hidden by
FusionFix) is kept on; Mute is the switch now.

Builds before this one added voice rows to FusionFix's Audio menu (`update\...\frontend_menus.xml`,
`update\common\text\*FF.gxt`). xlive.dll takes them out again at start: a file whose only change was
ours gets its `*.xls-backup` back byte for byte, otherwise only our rows go and the stock Microphone
row is commented out again as FusionFix ships it.
