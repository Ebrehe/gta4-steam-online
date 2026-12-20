// GTA IV 1.2.0.59: every game address the ASI's game-side files use, in one place.
// RVAs (preferred VA - 0x400000). "live" values are the same address in our memory dump
// (loaded at 0xB90000 + RVA). The expected bytes of the code sites are in
// game.cpp (CheckSites); each feature checks its own sites again before it uses them.
#pragma once

#include <cstddef>
#include <cstdint>

namespace g12 {

// ---- network state ----------------------------------------------------------------------------
constexpr uint32_t kNetState = 0x13F5EA4;        // dword: 0 off, 1 hosting, 2-4 joining, 5 hosting, 6 joined,
                                                 // 7 loading, 8 lobby / playing, 9-10 match started,
                                                 // 12-16 leaving (14 kicked), 17 join failed, 18 lobby list
constexpr uint32_t kNetGameActive = 0x13F5EB0;   // byte: a network game is running
constexpr uint32_t kIsHost = 0x13F5FC7;          // byte (live 0x1F85FC7)

// ---- direct addressing (net_direct.cpp) ---------------------------------------------------------
constexpr uint32_t kGetLocalPeerAddress = 0x2C7480;  // bool __cdecl (rlPeerAddress* out)
constexpr uint32_t kTunnelCacheLookup = 0x2E8F50;    // bool __thiscall netTunneler::?(const rlPeerAddress*, netAddressPair* out)
constexpr uint32_t kCreateSocket = 0x2C7E20;         // bool netHardware::CreateSocket(ecx netSocket*, edx port)
constexpr uint32_t kMainSocket = 0x15F7E80;          // netSocket the connection manager sends on
constexpr uint32_t kNetHwInitialised = 0x14B82CD;    // byte
constexpr uint32_t kSocketList = 0x15F3224;          // netHardware's registered netSocket list head
constexpr uint16_t kPreferredPort = 6672;
// rlPeerAddress (0x38 bytes): +0x14/+0x18 relay ip:port, +0x1C/+0x20 mapped ip:port,
// +0x24/+0x28 LAN ip:port. IPs in host byte order, -1 = none.
constexpr size_t kMappedIp = 0x1C, kMappedPort = 0x20, kLanIp = 0x24, kLanPort = 0x28;
constexpr uint32_t kSocketRecv = 0x2F1AE0;           // netSocket::Receive, thiscall(from*, buf, len, err*) ret 0x10
constexpr uint32_t kConnMgr = 0x14E49D8;             // connmgr global (live 0x20749D8)
constexpr uint32_t kConnMgrFlags = 0x14E5088;        // bit 0: initialised
constexpr uint32_t kConnMgrOnPacket = 0x2CF560;      // connmgr::OnPacket(pair*, data, len)
// connmgr endpoints (one per peer address): a list at connmgr +0x38 (head; count at +0x40), next at
// endpoint +0xE8, the peer's address pair at +0xD4 (ip, port, ip, port), and a countdown at +0xFC
// (60000 ms, reset by every packet from the peer). The connmgr update (0x6CFB80 -> 0x6D0420 ->
// 0x6CEEB0) checks the first endpoint each frame: when its countdown reaches 0 it closes its
// connections as timed out (0x6D1CD0, reason 2) and removes it (0x6D1360).
constexpr size_t kEndpointHead = 0x38, kEndpointNext = 0xE8, kEndpointPair = 0xD4, kEndpointCountdown = 0xFC;
constexpr uint32_t kNetFrame = 0x81B20;              // per-frame network update (0x481B20)
constexpr uint32_t kRawSend = 0x2D2600;              // connmgr raw send, thiscall(pair*, packet, a3, len) ret 0x10
constexpr uint32_t kKeyLookupExchange = 0x301700;    // bool fastcall(pair*, key16* out)
constexpr uint32_t kKeyLookupTunnel = 0x309290;
constexpr uint32_t kPairEq = 0x2C71A0, kPairNe = 0x2C71D0;  // netAddressPair == / !=
constexpr uint32_t kFilterMatch = 0x2D9CD0;          // search condition matcher, thiscall(filter, attrs) ret 4
constexpr uint32_t kTimeSync = 0x1581FA8;            // netTimeSync (live 0x2111FA8)

// ---- lobby list and Quick Match (lobby.cpp) -----------------------------------------------------
constexpr uint32_t kLobbyList = 0x1435FDC;       // browser object pointer (live 0x1FC5FDC)
constexpr uint32_t kBrowsePending = 0x1508E00;   // NETWORK_START_EXTENDED_SEARCH status (live 0x2098E00)
constexpr uint32_t kHostDesc = 0x1508E08;        // our list description (live 0x2098E08)
constexpr uint32_t kHostConfig = 0xD0E2B0;       // network game config, 0x78 bytes (live 0x189E2B0)
constexpr uint32_t kResultCount = 0x14DE1B4;     // search results count (live 0x206E1B4)
constexpr uint32_t kBrowseQuery = 0x7AE20;       // lobby list online query (0x47AE20)
constexpr uint32_t kBrowseTick = 0x798A0;        // lobby list collect / QoS (0x4798A0)
constexpr uint32_t kFindGame = 0x7ACA0;          // NETWORK_FIND_GAME (0x47ACA0)
constexpr uint32_t kFindResults = 0x14E0978, kFindResultsPtr = 0x14DE1AC, kFindResultsCap = 0x14DE1B0;
constexpr uint32_t kSearchState = 0x14E5094;     // NETWORK_FIND_GAME status, 1 pending (live 0x2075094)
constexpr size_t kResultSize = 0x670, kRecordSize = 0xF88, kDescSize = 0xBC, kMaxGames = 50;

// ---- session (session.cpp) ----------------------------------------------------------------------
constexpr uint32_t kFrontendRadioOff = 0xE845C9;     // byte, DISABLE/ENABLE_FRONTEND_RADIO
constexpr uint32_t kMutePositionedRadio = 0x5CD110;  // cdecl(bool), MUTE_POSITIONED_RADIO's body
constexpr uint32_t kStopStream = 0x5CDE90;           // cdecl(), STOP_STREAM's body
constexpr uint32_t kNetStats = 0x1581A58;            // network stats manager (live 0x2111A58)
constexpr uint32_t kExtSearchStatus = 0x1508E00;     // same as kBrowsePending
constexpr uint32_t kHostJoinStatus = 0x1506A80;      // live 0x2096A80
constexpr uint32_t kSessionOpStatus = 0x158B558;     // live 0x211B558
constexpr uint32_t kOpPending = 0x7B780;             // NETWORK_IS_OPERATION_PENDING's body
constexpr uint32_t kStartSession = 0x7BBD0;          // NETWORK_START_SESSION's body
constexpr uint32_t kDetailSlots = 0x15F36A0, kDetailSlotSize = 0x1C, kDetailLink = 0x15F33B4;
constexpr uint32_t kSlotClear = 0x2E0A00;            // empty one detail slot, thiscall
constexpr uint32_t kKickPlayer = 0x7E640, kKickPeerLost = 2;  // thiscall(ecx reason): MP_KICK_PEER

// ---- invites (invite.cpp) -----------------------------------------------------------------------
constexpr uint32_t kLocalGamerInfo = 0x15F3230;  // live 0x2183230
constexpr uint32_t kCurrentEpisode = 0xDD6FD0;   // dword 0 IV, 1 TLAD, 2 TBoGT (live 0x1966FD0)
constexpr uint32_t kPendingInvite = 0x158B680;   // live 0x211B680
constexpr uint32_t kSetPendingInvite = 0x80B60;  // 0x480B60
constexpr uint32_t kPendingBusy = 0x80B00;       // 0x480B00: thiscall, true while one is pending
constexpr uint32_t kInviteFlow = 0x14B6148;      // live 0x2046148: 0 none, 1 accepted, 2 switching

// ---- small game fixes (fixes.cpp) ---------------------------------------------------------------
constexpr uint32_t kSfxDuckJump = 0x4C31AF;      // mixer 0x8C2F10: jnz that ducks SFX in network games
constexpr uint32_t kMatchEndCall = 0x7DB8B0;     // native 0xBDB8B0: call "net state == 10"
constexpr uint32_t kNetGameRunning = 0x7C2D0;    // 0x47C2D0: "a network game is running"
constexpr uint32_t kIsIconicIat = 0xA733DC;      // GTAIV.exe's import of USER32!IsIconic
constexpr uint32_t kFocusBlock = 0xC5B48F;       // byte, set by the window proc on focus loss
constexpr uint32_t kFocusActive = 0x13ED8D1;     // byte, the focus is lost (0x59D4C0 pauses then)
constexpr uint32_t kApplyFocus = 0x19D4C0;       // cdecl(), pause / resume from the two above
constexpr uint32_t kSlowSeconds = 0x17B5558;     // byte, seconds below 10 fps (kick at 15)
constexpr uint32_t kKeyState = 0x14B7A90, kKeyStateSize = 0x300;
constexpr uint32_t kDdsLoadCall = 0x34780, kDdsFatalJump = 0x34790, kDdsLoad = 0x33A40;
constexpr uint32_t kControlValue = 0x798280;     // GET_CONTROL_VALUE's handler (0xB98280)
constexpr uint32_t kTextGet = 0x4C5BE0;          // CText::Get, thiscall(const char* label) -> const wchar_t*
constexpr uint32_t kTextByKey = 0x4C5AE0;        // CText::Get by hash, thiscall(uint32_t hash, int) -> const wchar_t*

}  // namespace g12
