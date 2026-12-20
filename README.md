# GTA IV online over Steam

Two mods that bring Grand Theft Auto IV multiplayer back on PC, with Steam lobbies, Steam P2P,
Steam invites and Opus voice chat in place of the discontinued services.

| Your game | Mod | Guide |
| --- | --- | --- |
| **1.2.0.59**, the current Steam Complete Edition | `GTAIV.Steamworks.asi`, a plugin that runs beside FusionFix | [games/gtaiv12](games/gtaiv12/README.md) |
| **1.0.7.0 / 1.0.8.0**, the Games for Windows LIVE versions | a replacement `xlive.dll` | [games/gtaiv](games/gtaiv/README.md) |

Players on the two versions cannot play together. Steam must be running and the account needs GTA IV
(app 12210).

## Build

Needs Visual Studio with the C++ desktop tools, and CMake. Both mods are 32-bit. CMake downloads Opus
and the Steamworks SDK on the first run.

```powershell
cmake -S . -B build -A Win32
cmake --build build --config Release
```

The results are assembled in `release\gtaiv12` (1.2.0.59) and `release\gtaiv-gfwl` (1.0.8.0).

## Layout

- `games/gtaiv12`: the 1.2.0.59 plugin
- `games/gtaiv`: the 1.0.7.0 / 1.0.8.0 patches, the install scripts, and the voice window both mods use
- `sdk`: [xlive-steamworks](https://github.com/sokie/xlive-steamworks) (MIT) at commit `16be70b`, with our
  Opus voice, voice settings, session and user changes on top
- `tests`: an offline microphone test for the voice path

## License and credits

MIT, see [LICENSE](LICENSE). The GFWL replacement is built on xlive-steamworks by its contributors.
Voice uses [Opus](https://opus-codec.org). The Steamworks SDK is Valve's and is licensed separately.

This is a fan project, not affiliated with Rockstar Games, Take-Two, Valve or Microsoft. No game files
are included; you need your own copy of the game.
