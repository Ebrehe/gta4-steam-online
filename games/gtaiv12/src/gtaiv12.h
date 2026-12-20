// GTA IV 1.2.0.59 port: shared bits of the ASI.
#pragma once

void Log(const char* fmt, ...);

// Steam virtual LAN + matchmaking (net_tunnel.cpp).
void TunnelInstallHooks();       // DllMain: patch GTAIV.exe's ws2_32 imports
void MatchmakingInstallHooks();  // after the .text unpack: rlRosMatchmaking -> Steam lobbies
void TunnelRun();                // worker thread: waits for the game's Steam, then manages the lobby
bool TunnelReadable(uintptr_t s);  // recv would return data now (tunnel inbox or real socket)
unsigned TunnelSelfIp();         // our synthetic IPv4, network order (0 before Steam is up)
unsigned long TunnelThreadId();  // for the crash log
unsigned long long TunnelSteamIdForIp(unsigned ipNet);  // synthetic IPv4 (network order) -> SteamID, 0 unknown
bool TunnelVoiceSend(unsigned long long id, const void* data, int len);  // voice channel
int TunnelVoiceReceive(void (*sink)(unsigned long long from, const unsigned char* data, int len));
void TunnelBrowse(long gen);     // Custom Match: list the sessions in Steam lobbies (answer: DirectBrowseResults)

// Direct addressing instead of Rockstar's relay (net_direct.cpp).
void DirectInstallHooks();
void DirectTick();
void DirectLogSocket();
void DirectWatchdog();                  // tunnel thread: log where the game thread hangs
void DirectQueueInvite(const unsigned char* info, int episode);  // host rlSessionInfo (0x48 bytes), its episode (-1 unknown)
int DirectCurrentEpisode();
void DirectRearm();                     // reset the receive log caps
void DirectHostDescription(unsigned char* out);  // 0xBC-byte lobby list description of our session
void DirectBrowseResults(const unsigned char* games, int count, long gen);  // {info 0x48, desc 0xBC} each              // 0 IV, 1 TLAD, 2 TBoGT
void DirectHostClosedGame(unsigned long long host);
void DirectPeerLeft(unsigned long long id, unsigned ipNet);  // tunnel thread: a player left our session's Steam lobby  // tunnel thread: the session host left its Steam lobby
int DirectSessionRole();                // 1 host with its session started, 2 host not started, 0 not host
void DirectHostSessionStarted(int started);  // joiner: the host's lobby says its session is (1) / is not (0) started
bool DirectFilterMatch(const unsigned char* filter, const unsigned char* attrs);  // rage condition match

// Diagnostics (net_trace.cpp).
void TraceInstallHooks();
void TraceDumpState();
void TraceRearm();  // log the next calls of every trace again (a new session or search)

// Proximity voice chat (voice12.cpp): Opus over Steam, settings window on F1.
void VoiceInstall();   // after the unpack: the game's voice UI patches, the window, the voice thread
void VoiceTick();      // game thread, every network frame
