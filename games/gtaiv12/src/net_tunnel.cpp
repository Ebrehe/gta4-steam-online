// Steam virtual LAN for GTA IV 1.2.0.59.
//
// 1.2 talks raw IPv4/UDP through one non-blocking socket (rage::netSocket: socket/bind/sendto/recvfrom,
// a zero-timeout select() before each receive) and finds LAN games with broadcasts on that socket.
// We hook GTAIV.exe's ws2_32 imports and turn a Steam lobby into that LAN:
//   * every lobby member gets a synthetic address 10.x.y.z derived from its SteamID; the game is told
//     that its own host address is ours (getaddrinfo(<hostname>)), so session info carries it;
//   * sendto() to a member's address or to a broadcast address goes out over ISteamNetworkingMessages;
//   * packets from members are queued per destination port and handed out by recvfrom()/select().
// Everything else (real IPs, HTTP sockets) passes through untouched.
//
// Lobby: on start we create a friends-only lobby (16 slots). Steam's "Invite to game" / "Join game"
// moves the friend into ours (GameLobbyJoinRequested_t). steam_api.dll is the game's own (old) copy,
// loaded and initialised by the game, so nothing here links against it: exports are resolved at run
// time and interfaces fetched by version string through the flat GetISteamGenericInterface.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <steam/steam_api_common.h>
#include <steam/isteamclient.h>
#include <steam/isteamfriends.h>
#include <steam/isteammatchmaking.h>
#include <steam/isteamnetworkingmessages.h>
#include <steam/isteamuser.h>
#include <steam/isteamutils.h>

#include "gtaiv12.h"

namespace {

// ---- Steam, resolved at run time ---------------------------------------------------------------
using PFN_GetHSteamUser = HSteamUser(__cdecl*)();
using PFN_GetHSteamPipe = HSteamPipe(__cdecl*)();
using PFN_SteamClient = void*(__cdecl*)();
using PFN_GetGeneric = void*(__cdecl*)(void* client, HSteamUser, HSteamPipe, const char*);
using PFN_RegisterCallback = void(__cdecl*)(CCallbackBase*, int);

struct Steam {
    ISteamUser* user = nullptr;
    ISteamFriends* friends = nullptr;
    ISteamUtils* utils = nullptr;
    ISteamMatchmaking* mm = nullptr;
    ISteamNetworkingMessages* msgs = nullptr;
    PFN_RegisterCallback registerCallback = nullptr;
    CSteamID self;
} g_steam;

std::atomic<bool> g_ready{false};  // interfaces above are valid
// The game shuts Steam down (SteamAPI_Shutdown unloads steamclient) when it exits. Our tunnel thread
// must not be inside a Steam call then, or it jumps into unloaded code (seen as an "executing"
// access violation outside every module on exit). The tunnel thread holds g_steamUse while it uses
// Steam; the shutdown hook clears g_ready and waits for it.
std::mutex g_steamUse;
std::atomic<bool> g_shutdown{false};
std::atomic<unsigned long> g_tunnelTid{0};
std::mutex g_voiceUse;  // the voice thread's Steam calls (see Hook_SteamShutdown)
// One thread at a time drains Steam: two threads receiving batches at once could queue them out of order.
std::mutex g_pumpLock;

constexpr int kChannel = 12;
constexpr int kMaxMembers = 16;
constexpr uint16_t kHelloPort = 0;  // keep-alive: opens the Steam session both ways
constexpr int kSendFlags = k_nSteamNetworkingSend_UnreliableNoNagle | k_nSteamNetworkingSend_AutoRestartBrokenSession;

#pragma pack(push, 1)
struct Header {
    uint16_t srcPort;  // host order
    uint16_t dstPort;
};
#pragma pack(pop)

// ---- peers --------------------------------------------------------------------------------------
std::mutex g_lock;  // guards everything below
CSteamID g_lobby;
std::map<uint64_t, uint32_t> g_ipOf;  // member SteamID -> synthetic IPv4 (network order)
std::map<uint32_t, uint64_t> g_idOf;  // and back
std::map<uint64_t, uint32_t> g_dynamic;   // session peers met through matchmaking, outside our lobby
std::map<uint32_t, uint64_t> g_hostLobby; // advertised host address -> the lobby it advertises in
struct Packet {
    uint32_t fromIp;  // network order
    uint16_t fromPort;
    std::vector<uint8_t> data;
};
std::map<uint16_t, std::deque<Packet>> g_inbox;  // by destination port
std::map<SOCKET, uint16_t> g_portOf;              // socket -> bound port (host order)
uint32_t g_selfIp = 0;

// First packet to a host found through matchmaking: move into the lobby it advertises in, so every
// player of that session ends up in one lobby (and can reach the others, not just the host).
void JoinHostLobbyOnce(uint32_t ip);


// Traffic counters for the log.
std::atomic<uint32_t> g_txPkts{0}, g_txBytes{0}, g_txBcast{0}, g_rxPkts{0}, g_rxBytes{0}, g_rxDelivered{0}, g_rxDropped{0};

uint32_t SyntheticIp(CSteamID id) {
    uint32_t acct = id.GetAccountID();
    uint8_t z = static_cast<uint8_t>(1 + acct % 254);  // never .0 / .255
    acct /= 254;
    uint8_t y = static_cast<uint8_t>(acct % 256);
    uint8_t x = static_cast<uint8_t>((acct / 256) % 256);
    return htonl((10u << 24) | (uint32_t(x) << 16) | (uint32_t(y) << 8) | z);
}

std::string IpText(uint32_t ip) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&ip);
    char s[20];
    sprintf_s(s, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return s;
}

bool IsBroadcast(uint32_t ip) {
    uint32_t h = ntohl(ip);
    return h == 0xFFFFFFFFu || (h & 0xFF) == 0xFF;
}

SteamNetworkingIdentity Identity(uint64_t id) {
    SteamNetworkingIdentity who;
    who.Clear();
    who.SetSteamID64(id);
    return who;
}

void SendTo(uint64_t id, uint16_t srcPort, uint16_t dstPort, const void* data, int len) {
    std::vector<uint8_t> buf(sizeof(Header) + len);
    Header h{srcPort, dstPort};
    memcpy(buf.data(), &h, sizeof h);
    if (len) memcpy(buf.data() + sizeof h, data, len);
    SteamNetworkingIdentity who = Identity(id);
    EResult r = g_steam.msgs->SendMessageToUser(who, buf.data(), static_cast<uint32>(buf.size()), kSendFlags, kChannel);
    if (dstPort != kHelloPort) {
        ++g_txPkts;
        g_txBytes += len;
    }
    if (r != k_EResultOK) {
        static std::atomic<int> errors{0};
        if (errors++ < 20) Log("tunnel: SendMessageToUser(%llu, %d bytes) -> %d", id, len, r);
    }
}

// Drain Steam into the per-port inbox. Caller holds no lock.
// Wire log: every game packet through the tunnel (first kWireLogMax each way).
constexpr int kWireLogMax = 400;
std::atomic<int> g_wireTx{0}, g_wireRx{0}, g_wireDeliver{0};

std::string HeadHex(const void* p, int n) {
    static const char d[] = "0123456789abcdef";
    std::string out;
    auto b = static_cast<const uint8_t*>(p);
    for (int i = 0; i < n && i < 24; ++i) out += d[b[i] >> 4], out += d[b[i] & 15];
    return out;
}

void Pump() {
    if (!g_ready) return;
    std::lock_guard<std::mutex> pl(g_pumpLock);
    SteamNetworkingMessage_t* m[32];
    for (;;) {
        if (!g_ready) return;
        int n = g_steam.msgs->ReceiveMessagesOnChannel(kChannel, m, 32);
        if (n <= 0) return;
        std::lock_guard<std::mutex> lk(g_lock);
        for (int i = 0; i < n; ++i) {
            uint64_t from = m[i]->m_identityPeer.GetSteamID64();
            auto ip = g_ipOf.find(from);
            if (ip == g_ipOf.end() && from) {  // a session peer that is not in our lobby
                uint32_t a = SyntheticIp(CSteamID(from));
                g_dynamic[from] = a;
                g_ipOf[from] = a;
                g_idOf[a] = from;
                ip = g_ipOf.find(from);
                Log("tunnel: new session peer %llu at %s", from, IpText(a).c_str());
            }
            if (ip != g_ipOf.end() && m[i]->m_cbSize >= static_cast<int>(sizeof(Header))) {
                Header h;
                memcpy(&h, m[i]->m_pData, sizeof h);
                if (h.dstPort != kHelloPort) {
                    const uint8_t* p = static_cast<const uint8_t*>(m[i]->m_pData) + sizeof h;
                    ++g_rxPkts;
                    g_rxBytes += m[i]->m_cbSize - sizeof h;
                    if (g_wireRx++ < kWireLogMax)
                        Log("wire: <- %s:%u -> port %u, %d B, %s", IpText(ip->second).c_str(), h.srcPort, h.dstPort,
                            static_cast<int>(m[i]->m_cbSize - sizeof h), HeadHex(p, static_cast<int>(m[i]->m_cbSize - sizeof h)).c_str());
                    auto& q = g_inbox[h.dstPort];
                    if (q.size() >= 512) ++g_rxDropped;
                    else q.push_back({ip->second, h.srcPort, std::vector<uint8_t>(p, p + m[i]->m_cbSize - sizeof h)});
                }
            }
            m[i]->Release();
        }
    }
}

// ---- ws2_32 hooks --------------------------------------------------------------------------------
decltype(&::sendto) Real_sendto = nullptr;
decltype(&::recvfrom) Real_recvfrom = nullptr;
decltype(&::select) Real_select = nullptr;
decltype(&::getaddrinfo) Real_getaddrinfo = nullptr;
decltype(&::gethostname) Real_gethostname = nullptr;
decltype(&::closesocket) Real_closesocket = nullptr;
decltype(&::socket) Real_socket = nullptr;
decltype(&::bind) Real_bind = nullptr;

uint16_t PortOf(SOCKET s) {
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_portOf.find(s);
        if (it != g_portOf.end()) return it->second;
    }
    sockaddr_storage a{};
    int len = sizeof a;
    uint16_t port = 0;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0 && a.ss_family == AF_INET)
        port = ntohs(reinterpret_cast<sockaddr_in*>(&a)->sin_port);
    if (port) {
        std::lock_guard<std::mutex> lk(g_lock);
        g_portOf[s] = port;
    }
    return port;
}

// Diagnostics: log each distinct destination / source once (first 64).
void NoteAddress(const char* what, SOCKET s, const sockaddr* a, int len) {
    static std::mutex m;
    static std::map<std::string, int> seen;
    char key[96];
    if (a && a->sa_family == AF_INET) {
        auto in = reinterpret_cast<const sockaddr_in*>(a);
        sprintf_s(key, "%s %s:%u", what, IpText(in->sin_addr.s_addr).c_str(), ntohs(in->sin_port));
    } else {
        sprintf_s(key, "%s family %d", what, a ? a->sa_family : -1);
    }
    std::lock_guard<std::mutex> lk(m);
    if (seen.size() >= 64 || seen.count(key)) return;
    seen[key] = 1;
    Log("tunnel: %s (socket %u, %d bytes)", key, static_cast<unsigned>(s), len);
}

int WSAAPI Hook_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) {
    NoteAddress("sendto", s, to, len);
    if (g_ready && to && to->sa_family == AF_INET && tolen >= static_cast<int>(sizeof(sockaddr_in))) {
        auto in = reinterpret_cast<const sockaddr_in*>(to);
        uint32_t ip = in->sin_addr.s_addr;
        uint16_t dst = ntohs(in->sin_port);
        bool bcast = IsBroadcast(ip);
        std::vector<uint64_t> targets;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            if (bcast) {
                for (auto& [id, peerIp] : g_ipOf)
                    if (peerIp != g_selfIp) targets.push_back(id);
            } else if (auto it = g_idOf.find(ip); it != g_idOf.end() && ip != g_selfIp) {
                targets.push_back(it->second);
            }
        }
        if (bcast && !targets.empty()) ++g_txBcast;
        if (!bcast) JoinHostLobbyOnce(ip);
        if (!bcast && targets.empty() && (ntohl(ip) >> 24) == 10) {
            static std::atomic<int> unknown{0};
            if (unknown++ < 20) Log("tunnel: sendto %s:%u has no lobby member, dropped", IpText(ip).c_str(), dst);
        }
        if (!targets.empty() || (ntohl(ip) >> 24) == 10) {
            uint16_t src = PortOf(s);
            if (!bcast && g_wireTx++ < kWireLogMax)
                Log("wire: -> %s:%u from port %u, %d B%s, %s", IpText(ip).c_str(), dst, src, len,
                    targets.empty() ? " (NO PEER, dropped)" : "", HeadHex(buf, len).c_str());
            for (uint64_t id : targets) SendTo(id, src, dst, buf, len);
            if (!bcast) return len;  // a synthetic address: Steam only
        }
    }
    return Real_sendto(s, buf, len, flags, to, tolen);
}

bool PopFor(SOCKET s, Packet& out) {
    uint16_t port = PortOf(s);
    if (!port) return false;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_inbox.find(port);
    if (it == g_inbox.end() || it->second.empty()) return false;
    out = std::move(it->second.front());
    it->second.pop_front();
    return true;
}

bool HasFor(SOCKET s) {
    uint16_t port = PortOf(s);
    if (!port) return false;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_inbox.find(port);
    return it != g_inbox.end() && !it->second.empty();
}

int WSAAPI Hook_recvfrom(SOCKET s, char* buf, int len, int flags, sockaddr* from, int* fromlen) {
    if (g_ready) {
        Pump();
        Packet p;
        if (PopFor(s, p)) {
            int n = static_cast<int>(p.data.size()) < len ? static_cast<int>(p.data.size()) : len;
            ++g_rxDelivered;
            memcpy(buf, p.data.data(), n);
            if (g_wireDeliver++ < kWireLogMax)
                Log("wire: delivered to game socket %u (port %u): %d B from %s:%u", static_cast<unsigned>(s), PortOf(s), n,
                    IpText(p.fromIp).c_str(), p.fromPort);
            if (from && fromlen && *fromlen >= static_cast<int>(sizeof(sockaddr_in))) {
                auto in = reinterpret_cast<sockaddr_in*>(from);
                memset(from, 0, *fromlen);
                in->sin_family = AF_INET;
                in->sin_port = htons(p.fromPort);
                in->sin_addr.s_addr = p.fromIp;
                *fromlen = sizeof(sockaddr_in);
            }
            return n;
        }
    }
    int r = Real_recvfrom(s, buf, len, flags, from, fromlen);
    if (r > 0) NoteAddress("recvfrom", s, from, r);
    return r;
}

int WSAAPI Hook_select(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds, const timeval* timeout) {
    if (!g_ready || !readfds) return Real_select(nfds, readfds, writefds, exceptfds, timeout);
    Pump();
    std::vector<SOCKET> ours;
    for (u_int i = 0; i < readfds->fd_count; ++i)
        if (HasFor(readfds->fd_array[i])) ours.push_back(readfds->fd_array[i]);
    if (ours.empty()) return Real_select(nfds, readfds, writefds, exceptfds, timeout);
    static const timeval zero{0, 0};
    int r = Real_select(nfds, readfds, writefds, exceptfds, &zero);
    if (r < 0) r = 0, FD_ZERO(readfds);
    for (SOCKET s : ours) {
        if (!FD_ISSET(s, readfds)) {
            FD_SET(s, readfds);
            ++r;
        }
    }
    return r;
}

char g_hostname[256] = {};

// netHardware finds its own IPv4 with gethostname() + getaddrinfo(<hostname>, AF_INET). Answer with
// our synthetic address so session info and LAN replies carry an address the tunnel knows.
int WSAAPI Hook_getaddrinfo(PCSTR node, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* result) {
    if (node && g_hostname[0] && _stricmp(node, g_hostname) == 0) {
        for (int i = 0; i < 100 && !g_ready; ++i) Sleep(50);  // the game may ask before Steam is up
        if (g_ready) {
            std::string ip = IpText(g_selfIp);
            Log("tunnel: local address -> %s", ip.c_str());
            return Real_getaddrinfo(ip.c_str(), service, hints, result);
        }
        Log("tunnel: local address asked before Steam was ready, real address used");
    }
    return Real_getaddrinfo(node, service, hints, result);
}

int WSAAPI Hook_gethostname(char* name, int namelen) {
    int r = Real_gethostname(name, namelen);
    if (r == 0) strncpy_s(g_hostname, name, _TRUNCATE);
    return r;
}

SOCKET WSAAPI Hook_socket(int af, int type, int protocol) {
    SOCKET s = Real_socket(af, type, protocol);
    Log("tunnel: socket(af %d, type %d, proto %d) -> %u", af, type, protocol, static_cast<unsigned>(s));
    return s;
}

int WSAAPI Hook_bind(SOCKET s, const sockaddr* a, int len) {
    int r = Real_bind(s, a, len);
    if (a && a->sa_family == AF_INET) {
        auto in = reinterpret_cast<const sockaddr_in*>(a);
        Log("tunnel: bind(socket %u, %s:%u) -> %d", static_cast<unsigned>(s), IpText(in->sin_addr.s_addr).c_str(), ntohs(in->sin_port), r);
    }
    return r;
}

int WSAAPI Hook_closesocket(SOCKET s) {
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_portOf.erase(s);
    }
    return Real_closesocket(s);
}

// Patch GTAIV.exe's import table entries for ws2_32 (imported by ordinal, a few by name).
void PatchImport(uint8_t* base, IMAGE_IMPORT_DESCRIPTOR* imp, WORD ordinal, const char* name, void* hook, void** real) {
    auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
    auto iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
    for (; names->u1.AddressOfData; ++names, ++iat) {
        bool match;
        if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
            match = ordinal && IMAGE_ORDINAL(names->u1.Ordinal) == ordinal;
        else
            match = name && strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name) == 0;
        if (!match) continue;
        DWORD old;
        VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
        *real = reinterpret_cast<void*>(iat->u1.Function);
        iat->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
        VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
        return;
    }
    Log("tunnel: import %s not found", name ? name : "?");
}

// ---- Steam callbacks ----------------------------------------------------------------------------
template <class T>
class Callback : public CCallbackBase {
public:
    using Fn = void (*)(T*);
    explicit Callback(Fn fn) : fn_(fn) { m_iCallback = T::k_iCallback; }
    void Run(void* p) override { fn_(static_cast<T*>(p)); }
    void Run(void* p, bool, SteamAPICall_t) override { fn_(static_cast<T*>(p)); }
    int GetCallbackSizeBytes() override { return sizeof(T); }
    void Register() { g_steam.registerCallback(this, T::k_iCallback); }

private:
    Fn fn_;
};

std::atomic<uint64_t> g_joinRequest{0};
std::atomic<bool> g_joinIsInvite{false};  // the player accepted a Steam invite / "Join game": also join the session

void OnJoinRequested(GameLobbyJoinRequested_t* e) {
    Log("tunnel: join requested, lobby %llu (from friend %llu)", e->m_steamIDLobby.ConvertToUint64(),
        e->m_steamIDFriend.ConvertToUint64());
    g_joinIsInvite = true;
    g_joinRequest = e->m_steamIDLobby.ConvertToUint64();
}

// Steam starts the game with "+connect_lobby <id>" when an invite is accepted while it is closed.
void CheckLaunchInvite() {
    const wchar_t* cmd = GetCommandLineW();
    const wchar_t* at = cmd ? wcsstr(cmd, L"+connect_lobby") : nullptr;
    if (!at) return;
    uint64_t id = _wcstoui64(at + wcslen(L"+connect_lobby"), nullptr, 10);
    if (!id) return;
    Log("tunnel: started from a Steam invite, lobby %llu", id);
    g_joinIsInvite = true;
    g_joinRequest = id;
}

void OnSessionRequest(SteamNetworkingMessagesSessionRequest_t* e) {
    // Session peers found through matchmaking are not in our lobby, so accept everybody: the
    // payload only reaches the game's own UDP socket, like any packet from the internet would.
    uint64_t id = e->m_identityRemote.GetSteamID64();
    g_steam.msgs->AcceptSessionWithUser(e->m_identityRemote);
    Log("tunnel: session request from %llu accepted", id);
}

void OnLobbyChatUpdate(LobbyChatUpdate_t* e) {
    const uint32_t gone = k_EChatMemberStateChangeLeft | k_EChatMemberStateChangeDisconnected |
                          k_EChatMemberStateChangeKicked | k_EChatMemberStateChangeBanned;
    Log("tunnel: lobby %llu member %llu %s (state change %X)", e->m_ulSteamIDLobby, e->m_ulSteamIDUserChanged,
        e->m_rgfChatMemberStateChange & gone ? "left" : "joined", e->m_rgfChatMemberStateChange);
    // The host of the session we joined left its Steam lobby: it closed the game (Alt+F4, crash).
    // A host that ends the match from the menu stays in its lobby, so this is not a normal leave.
    if (!(e->m_rgfChatMemberStateChange & gone)) return;
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    if (!lobby.IsValid() || lobby.ConvertToUint64() != e->m_ulSteamIDLobby) return;
    const char* hostText = g_steam.mm->GetLobbyData(lobby, "xls_host");
    uint64_t host = hostText && *hostText ? _strtoui64(hostText, nullptr, 10) : 0;
    if (host && host == e->m_ulSteamIDUserChanged && host != g_steam.self.ConvertToUint64()) DirectHostClosedGame(host);
    // Anyone who leaves the lobby of our session left the game (a player who only leaves the match from
    // the menu stays in it): let the game drop that player's connection now instead of in 60 s.
    if (e->m_ulSteamIDUserChanged != g_steam.self.ConvertToUint64())
        DirectPeerLeft(e->m_ulSteamIDUserChanged, SyntheticIp(CSteamID(e->m_ulSteamIDUserChanged)));
}

void OnSessionFailed(SteamNetworkingMessagesSessionFailed_t* e) {
    Log("tunnel: Steam session with %llu ended (state %d, reason %d: %s)", e->m_info.m_identityRemote.GetSteamID64(),
        e->m_info.m_eState, e->m_info.m_eEndReason, e->m_info.m_szEndDebug);
}

Callback<GameLobbyJoinRequested_t> g_cbJoin(OnJoinRequested);
Callback<SteamNetworkingMessagesSessionRequest_t> g_cbSession(OnSessionRequest);
Callback<LobbyChatUpdate_t> g_cbChat(OnLobbyChatUpdate);
Callback<SteamNetworkingMessagesSessionFailed_t> g_cbFailed(OnSessionFailed);

bool InitSteam() {
    HMODULE dll = GetModuleHandleW(L"steam_api.dll");
    if (!dll) return false;
    auto getUser = reinterpret_cast<PFN_GetHSteamUser>(GetProcAddress(dll, "SteamAPI_GetHSteamUser"));
    auto getPipe = reinterpret_cast<PFN_GetHSteamPipe>(GetProcAddress(dll, "SteamAPI_GetHSteamPipe"));
    auto client = reinterpret_cast<PFN_SteamClient>(GetProcAddress(dll, "SteamClient"));
    auto generic = reinterpret_cast<PFN_GetGeneric>(GetProcAddress(dll, "SteamAPI_ISteamClient_GetISteamGenericInterface"));
    g_steam.registerCallback = reinterpret_cast<PFN_RegisterCallback>(GetProcAddress(dll, "SteamAPI_RegisterCallback"));
    if (!getUser || !getPipe || !client || !generic || !g_steam.registerCallback) return false;
    HSteamUser hUser = getUser();
    HSteamPipe hPipe = getPipe();
    void* c = client();
    if (!hUser || !hPipe || !c) return false;
    g_steam.user = static_cast<ISteamUser*>(generic(c, hUser, hPipe, STEAMUSER_INTERFACE_VERSION));
    g_steam.friends = static_cast<ISteamFriends*>(generic(c, hUser, hPipe, STEAMFRIENDS_INTERFACE_VERSION));
    g_steam.utils = static_cast<ISteamUtils*>(generic(c, hUser, hPipe, STEAMUTILS_INTERFACE_VERSION));
    g_steam.mm = static_cast<ISteamMatchmaking*>(generic(c, hUser, hPipe, STEAMMATCHMAKING_INTERFACE_VERSION));
    g_steam.msgs = static_cast<ISteamNetworkingMessages*>(generic(c, hUser, hPipe, STEAMNETWORKINGMESSAGES_INTERFACE_VERSION));
    if (!g_steam.user || !g_steam.friends || !g_steam.utils || !g_steam.mm || !g_steam.msgs) {
        Log("tunnel: a Steam interface is missing (user %p friends %p utils %p mm %p msgs %p)", g_steam.user,
            g_steam.friends, g_steam.utils, g_steam.mm, g_steam.msgs);
        return false;
    }
    g_steam.self = g_steam.user->GetSteamID();
    return g_steam.self.IsValid();
}

// Wait for an async Steam call, polling (no CCallResult: the callbacks are pumped by the game).
template <class T>
bool Await(SteamAPICall_t call, T& out, DWORD timeoutMs = 15000) {
    if (call == k_uAPICallInvalid) return false;
    for (DWORD t = 0; t < timeoutMs; t += 50) {
        if (g_shutdown) return false;
        bool failed = false;
        if (g_steam.utils->IsAPICallCompleted(call, &failed)) {
            if (failed) return false;
            return g_steam.utils->GetAPICallResult(call, &out, sizeof out, T::k_iCallback, &failed) && !failed;
        }
        Sleep(50);
    }
    return false;
}

void SetLobby(CSteamID lobby) {
    std::lock_guard<std::mutex> lk(g_lock);
    g_lobby = lobby;
    g_ipOf.clear();
    g_idOf.clear();
    g_inbox.clear();
    g_ipOf[g_steam.self.ConvertToUint64()] = g_selfIp;
    g_idOf[g_selfIp] = g_steam.self.ConvertToUint64();
    for (auto& [id, ip] : g_dynamic) {
        g_ipOf[id] = ip;
        g_idOf[ip] = id;
    }
}

bool CreateOwnLobby() {
    LobbyCreated_t created{};
    if (!Await(g_steam.mm->CreateLobby(k_ELobbyTypeFriendsOnly, kMaxMembers), created) || created.m_eResult != k_EResultOK) {
        Log("tunnel: CreateLobby failed (result %d)", created.m_eResult);
        return false;
    }
    CSteamID lobby(created.m_ulSteamIDLobby);
    g_steam.mm->SetLobbyData(lobby, "xls_game", "gtaiv12");
    SetLobby(lobby);
    Log("tunnel: own lobby %llu created; friends join through Steam (Invite to game / Join game)", lobby.ConvertToUint64());
    return true;
}

void JoinLobby(uint64_t id) {
    CSteamID target(id);
    CSteamID old;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        old = g_lobby;
    }
    if (old == target) return;
    LobbyEnter_t entered{};
    if (!Await(g_steam.mm->JoinLobby(target), entered) || entered.m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess) {
        Log("tunnel: joining lobby %llu failed (response %u)", id, entered.m_EChatRoomEnterResponse);
        return;
    }
    if (old.IsValid()) g_steam.mm->LeaveLobby(old);
    SetLobby(target);
    Log("tunnel: joined lobby %llu (owner %llu)", id, g_steam.mm->GetLobbyOwner(target).ConvertToUint64());
}

// Refresh the member table from the lobby and keep the Steam sessions open.
void RefreshMembers() {
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    if (!lobby.IsValid()) return;
    int n = g_steam.mm->GetNumLobbyMembers(lobby);
    std::map<uint64_t, uint32_t> ips;
    ips[g_steam.self.ConvertToUint64()] = g_selfIp;
    for (int i = 0; i < n; ++i) {
        CSteamID m = g_steam.mm->GetLobbyMemberByIndex(lobby, i);
        if (m.IsValid()) ips[m.ConvertToUint64()] = SyntheticIp(m);
    }
    std::vector<uint64_t> joined, left;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (auto& kv : g_dynamic) ips.insert(kv);
        for (auto& [id, ip] : ips)
            if (!g_ipOf.count(id)) joined.push_back(id);
        for (auto& [id, ip] : g_ipOf)
            if (!ips.count(id)) left.push_back(id);
        g_ipOf = ips;
        g_idOf.clear();
        for (auto& [id, ip] : ips) g_idOf[ip] = id;
    }
    for (uint64_t id : joined) {
        const char* name = g_steam.friends->GetFriendPersonaName(CSteamID(id));
        Log("tunnel: %s (%llu) is at %s", name ? name : "?", id, IpText(SyntheticIp(CSteamID(id))).c_str());
    }
    for (uint64_t id : left) {
        Log("tunnel: %llu left", id);
        g_steam.msgs->CloseSessionWithUser(Identity(id));
    }
    for (auto& [id, ip] : ips)
        if (id != g_steam.self.ConvertToUint64()) SendTo(id, 0, kHelloPort, nullptr, 0);
}

// ---- Rockstar matchmaking over Steam lobbies ----------------------------------------------------
// 1.2 finds sessions only through Rockstar Online Services (rage::rlRosMatchmaking, HTTP to
// matchmaking.asmx), even in "LAN" mode, and that backend is gone. We replace its four entry points.
// They take the local gamer index in ecx and a second value in edx, the rest on the stack, caller
// cleans (MSVC's register convention for internal functions). Calls seen in rage::rlSession:
//   Advertise(ecx gamer, edx totalSlots, availSlots, attrs*, a3, a4, info*, handle*, status*)
//   Update   (ecx gamer, edx handle*, totalSlots, availSlots, info*, attrs*, status*)
//   Unadvertise(ecx gamer, edx handle*, status* or null)
//   Find     (ecx gamer, edx ?, filter*, maxResults, results*, count*, status*)
// info is the 0x48-byte rlSessionInfo (host peer address + session token), attrs the 0x40C-byte
// matching attributes, handle a 0x36-byte advertisement id the caller keeps (non-empty when one of
// bytes 0x26..0x35 is set), results an array of rlSessionInfo. status is a rage::netStatus.
constexpr size_t kInfoSize = 0x48, kAttrSize = 0x40C, kHandleSize = 0x36, kFilterSize = 0x604;
const char kSessionKey[] = "xls_sess12";  // not "xls_sess": the 1.0.8 xlive.dll uses app 12210 lobbies too

struct NetStatus {
    volatile LONG status;  // 0 none, 1 pending, 2 failed, 3 succeeded, 4 canceled
    int result;
};

void StatusPending(void* s) {
    if (!s) return;
    auto n = static_cast<NetStatus*>(s);
    n->result = 0;
    InterlockedExchange(&n->status, 1);
}

// The game still waits on this status (it may cancel or drop an operation while we work on it).
bool StillWaiting(void* s) { return !s || static_cast<NetStatus*>(s)->status == 1; }

void StatusDone(void* s, bool ok) {
    if (s) InterlockedCompareExchange(&static_cast<NetStatus*>(s)->status, ok ? 3 : 2, 1);
}

std::string Hex(const void* p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    auto b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) out[2 * i] = d[b[i] >> 4], out[2 * i + 1] = d[b[i] & 15];
    return out;
}

bool Unhex(const char* s, void* out, size_t n) {
    if (!s || strlen(s) != n * 2) return false;
    auto b = static_cast<uint8_t*>(out);
    auto v = [](char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; };
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(v(s[2 * i]) << 4 | v(s[2 * i + 1]));
    return true;
}

enum class Op { Advertise, Update, Unadvertise, Find, Browse };
struct MmOp {
    Op op;
    std::vector<uint8_t> info, attrs, filter;
    int total = 0, avail = 0;
    int mode = -1;  // host: game mode of the session (network game config +0); Find: mode searched for
    void* status = nullptr;
    uint8_t* results = nullptr;
    int max = 0;
    int* count = nullptr;
    long gen = 0;  // Browse: search number
};
std::mutex g_mmLock;
std::deque<MmOp> g_mmOps;
std::map<uint32_t, bool> g_hostJoinTried;

void Queue(MmOp op) {
    std::lock_guard<std::mutex> lk(g_mmLock);
    g_mmOps.push_back(std::move(op));
}

void JoinHostLobbyOnce(uint32_t ip) {
    // Only a player who is joining someone follows that host into its lobby. A host answering a joiner
    // also sends to an address it may know as a host from an earlier search: following it left the
    // host's own lobby, and the room it advertised there was withdrawn by the member who inherited it.
    if (DirectSessionRole() != 0) return;
    uint64_t lobby = 0;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_hostLobby.find(ip);
        if (it == g_hostLobby.end() || g_lobby.ConvertToUint64() == it->second) return;
        if (g_hostJoinTried[ip]) return;
        g_hostJoinTried[ip] = true;
        lobby = it->second;
    }
    Log("mm: contacting host %s, joining its lobby %llu", IpText(ip).c_str(), lobby);
    g_joinRequest = lobby;
}

void SetSessionData(CSteamID lobby, const MmOp& o) {
    char buf[64];
    g_steam.mm->SetLobbyData(lobby, "xls_game", "gtaiv12");
    g_steam.mm->SetLobbyData(lobby, "xls_host", std::to_string(g_steam.self.ConvertToUint64()).c_str());
    if (!o.info.empty()) g_steam.mm->SetLobbyData(lobby, "xls_info", Hex(o.info.data(), o.info.size()).c_str());
    if (!o.attrs.empty()) g_steam.mm->SetLobbyData(lobby, "xls_attr", Hex(o.attrs.data(), o.attrs.size()).c_str());
    sprintf_s(buf, "%d/%d", o.avail, o.total);
    g_steam.mm->SetLobbyData(lobby, "xls_slots", buf);
    g_steam.mm->SetLobbyData(lobby, "xls_mode", std::to_string(o.mode).c_str());
    g_steam.mm->SetLobbyData(lobby, "xls_ep", std::to_string(DirectCurrentEpisode()).c_str());
    uint8_t desc[0xBC];
    DirectHostDescription(desc);
    g_steam.mm->SetLobbyData(lobby, "xls_desc", Hex(desc, sizeof desc).c_str());
    g_steam.mm->SetLobbyData(lobby, kSessionKey, "1");
}

void DoAdvertise(const MmOp& o) {
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    if (!lobby.IsValid() || g_steam.mm->GetLobbyOwner(lobby) != g_steam.self) {
        // We host, so the session lives in a lobby we own (the old one may be a friend's).
        LobbyCreated_t created{};
        if (!Await(g_steam.mm->CreateLobby(k_ELobbyTypePublic, kMaxMembers), created) || created.m_eResult != k_EResultOK) {
            Log("mm: Advertise: CreateLobby failed (%d)", created.m_eResult);
            StatusDone(o.status, false);
            return;
        }
        if (lobby.IsValid()) g_steam.mm->LeaveLobby(lobby);
        lobby = CSteamID(created.m_ulSteamIDLobby);
        SetLobby(lobby);
    } else {
        g_steam.mm->SetLobbyType(lobby, k_ELobbyTypePublic);
    }
    g_steam.mm->SetLobbyJoinable(lobby, true);
    SetSessionData(lobby, o);
    Log("mm: Advertise: session in lobby %llu, slots %d/%d, info %s", lobby.ConvertToUint64(), o.avail, o.total,
        Hex(o.info.data(), o.info.size()).c_str());
    StatusDone(o.status, true);
}

void DoUpdate(const MmOp& o) {
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    bool ok = lobby.IsValid() && g_steam.mm->GetLobbyOwner(lobby) == g_steam.self;
    if (ok) SetSessionData(lobby, o);
    Log("mm: Update: slots %d/%d, mode %d%s", o.avail, o.total, o.mode, ok ? "" : " (not hosting a lobby, ignored)");
    StatusDone(o.status, true);
}

void DoUnadvertise(const MmOp& o) {
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    if (lobby.IsValid() && g_steam.mm->GetLobbyOwner(lobby) == g_steam.self) {
        g_steam.mm->SetLobbyData(lobby, kSessionKey, "0");
        g_steam.mm->SetLobbyType(lobby, k_ELobbyTypeFriendsOnly);
    }
    Log("mm: Unadvertise");
    StatusDone(o.status, true);
}

void DoFind(const MmOp& o) {
    g_steam.mm->AddRequestLobbyListStringFilter(kSessionKey, "1", k_ELobbyComparisonEqual);
    g_steam.mm->AddRequestLobbyListStringFilter("xls_game", "gtaiv12", k_ELobbyComparisonEqual);
    g_steam.mm->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
    g_steam.mm->AddRequestLobbyListResultCountFilter(50);
    LobbyMatchList_t list{};
    if (!Await(g_steam.mm->RequestLobbyList(), list)) {
        Log("mm: Find: RequestLobbyList failed");
        if (StillWaiting(o.status)) *o.count = 0;
        StatusDone(o.status, false);
        return;
    }
    // The search runs on this thread for up to seconds while the game may give up on it and reuse its
    // buffers: collect here, write the game's results/count only while its status is still pending.
    std::vector<uint8_t> found(static_cast<size_t>(o.max > 0 ? o.max : 0) * kInfoSize);
    int n = 0;
    for (uint32 i = 0; i < list.m_nLobbiesMatching && n < o.max; ++i) {
        CSteamID lobby = g_steam.mm->GetLobbyByIndex(i);
        uint64_t host = _strtoui64(g_steam.mm->GetLobbyData(lobby, "xls_host"), nullptr, 10);
        if (!host || host == g_steam.self.ConvertToUint64()) {
            Log("mm: Find: lobby %llu skipped (host %llu: %s)", lobby.ConvertToUint64(), host, host ? "ourselves" : "none");
            continue;
        }
        // No owner check: Steam only knows the owner of lobbies we are in, and for a lobby we were in
        // earlier it answers from a stale cache (a live room was skipped that way). When a host closes
        // the game, the member who inherits its lobby withdraws the session (SyncSessionStarted).
        // The Custom Match list searches once per game mode; answer each search only with the
        // sessions of that mode, as Rockstar's matchmaking did (else every session shows up once
        // per mode).
        const char* modeText = g_steam.mm->GetLobbyData(lobby, "xls_mode");
        if (o.mode >= 0 && modeText && *modeText && atoi(modeText) != o.mode) continue;
        // The search conditions (version, open slots, ...), which Rockstar's matchmaking checked on
        // the server: run rage's own matcher on the host's advertised attributes. The mode was
        // compared above (attrs +0 is not the mode in what the host advertises).
        static uint8_t attrs[kAttrSize];
        if (!o.filter.empty() && Unhex(g_steam.mm->GetLobbyData(lobby, "xls_attr"), attrs, kAttrSize)) {
            *reinterpret_cast<int*>(attrs) = *reinterpret_cast<const int*>(o.filter.data() + 0x20);
            if (!DirectFilterMatch(o.filter.data(), attrs)) continue;
        }
        if (!Unhex(g_steam.mm->GetLobbyData(lobby, "xls_info"), found.data() + n * kInfoSize, kInfoSize)) continue;
        uint32_t ip = SyntheticIp(CSteamID(host));
        {
            std::lock_guard<std::mutex> lk(g_lock);
            g_dynamic[host] = ip;
            g_ipOf[host] = ip;
            g_idOf[ip] = host;
            g_hostLobby[ip] = lobby.ConvertToUint64();
        }
        const char* name = g_steam.friends->GetFriendPersonaName(CSteamID(host));
        Log("mm: Find: %s at %s, lobby %llu, slots %s, info %s", name ? name : "?", IpText(ip).c_str(),
            lobby.ConvertToUint64(), g_steam.mm->GetLobbyData(lobby, "xls_slots"), Hex(found.data() + n * kInfoSize, kInfoSize).c_str());
        ++n;
    }
    if (!StillWaiting(o.status)) {
        Log("mm: Find (mode %d): %d session(s), but the game stopped waiting; results dropped", o.mode, n);
        return;
    }
    if (n) {
        memcpy(o.results, found.data(), static_cast<size_t>(n) * kInfoSize);
        TraceRearm();
        g_wireTx = 0, g_wireRx = 0, g_wireDeliver = 0;
    }
    *o.count = n;
    Log("mm: Find (mode %d): %d session(s) from %u lobbies", o.mode, n, list.m_nLobbiesMatching);
    StatusDone(o.status, true);
}

// Custom Match: every live session in a Steam lobby, with the description its host publishes.
void DoBrowse(const MmOp& o) {
    g_steam.mm->AddRequestLobbyListStringFilter(kSessionKey, "1", k_ELobbyComparisonEqual);
    g_steam.mm->AddRequestLobbyListStringFilter("xls_game", "gtaiv12", k_ELobbyComparisonEqual);
    g_steam.mm->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
    g_steam.mm->AddRequestLobbyListResultCountFilter(50);
    LobbyMatchList_t list{};
    std::vector<uint8_t> games;
    int n = 0;
    if (Await(g_steam.mm->RequestLobbyList(), list)) {
        for (uint32 i = 0; i < list.m_nLobbiesMatching && n < 50; ++i) {
            CSteamID lobby = g_steam.mm->GetLobbyByIndex(i);
            uint64_t host = _strtoui64(g_steam.mm->GetLobbyData(lobby, "xls_host"), nullptr, 10);
            if (!host || host == g_steam.self.ConvertToUint64()) {
                Log("mm: Browse: lobby %llu skipped (host %llu: %s)", lobby.ConvertToUint64(), host, host ? "ourselves" : "none");
                continue;
            }
            // No owner check, see DoFind.
            uint8_t game[0x48 + 0xBC];
            if (!Unhex(g_steam.mm->GetLobbyData(lobby, "xls_info"), game, 0x48)) {
                Log("mm: Browse: lobby %llu has no session info, skipped", lobby.ConvertToUint64());
                continue;
            }
            if (!Unhex(g_steam.mm->GetLobbyData(lobby, "xls_desc"), game + 0x48, 0xBC)) {
                Log("mm: Browse: lobby %llu has no description (host runs an older build), skipped", lobby.ConvertToUint64());
                continue;
            }
            uint32_t ip = SyntheticIp(CSteamID(host));
            {
                std::lock_guard<std::mutex> lk(g_lock);
                g_dynamic[host] = ip;
                g_ipOf[host] = ip;
                g_idOf[ip] = host;
                g_hostLobby[ip] = lobby.ConvertToUint64();
            }
            games.insert(games.end(), game, game + sizeof game);
            ++n;
        }
        Log("mm: Browse %ld: %d session(s) from %u lobbies", o.gen, n, list.m_nLobbiesMatching);
    } else {
        Log("mm: Browse %ld: RequestLobbyList failed", o.gen);
    }
    DirectBrowseResults(games.data(), n, o.gen);
}

void ProcessMatchmaking() {
    for (;;) {
        MmOp o;
        {
            std::lock_guard<std::mutex> lk(g_mmLock);
            if (g_mmOps.empty()) return;
            o = std::move(g_mmOps.front());
            g_mmOps.pop_front();
        }
        switch (o.op) {
            case Op::Advertise: DoAdvertise(o); break;
            case Op::Update: DoUpdate(o); break;
            case Op::Unadvertise: DoUnadvertise(o); break;
            case Op::Find: DoFind(o); break;
            case Op::Browse: DoBrowse(o); break;
        }
    }
}

// The local network game config (live 0x189E2B0 at dump base: mode at +0, 0x78 bytes). The host's
// QoS answer carries a copy, and the Custom Match list compares it with its search settings.
constexpr uint32_t kGameConfig = 0xD0E2B0;
int LocalGameMode() { return *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kGameConfig); }

// Mode a Find filter asks for: "CustomSearch" filters carry it right after the condition count.
// (rlMatchingFilter: conditions count +0x1C, game mode +0x20, -1 = any; same for Quick Match's "Main".)
int FilterMode(const uint8_t* filter) { return *reinterpret_cast<const int*>(filter + 0x20); }

// Entry points (called through the thunks below; `ret` is the game's return address).
int __cdecl AdvertiseImpl(int, int total, void*, int avail, const uint8_t* attrs, int, int, const uint8_t* info,
                          uint8_t* handle, void* status) {
    if (!g_ready) return 0;
    memset(handle, 0, kHandleSize);
    memcpy(handle + 0x26, "XLS-STEAM-LOBBY", 15);  // any non-zero byte here = "advertised"
    StatusPending(status);
    MmOp o{Op::Advertise};
    o.info.assign(info, info + kInfoSize);
    o.attrs.assign(attrs, attrs + kAttrSize);
    o.total = total, o.avail = avail, o.status = status, o.mode = LocalGameMode();
    Log("mm: Advertise (mode %d) attrs %s", o.mode, Hex(attrs, kAttrSize).c_str());
    TraceRearm();
    g_wireTx = 0, g_wireRx = 0, g_wireDeliver = 0;
    Queue(std::move(o));
    return 1;
}

int __cdecl UpdateImpl(int, uint8_t*, void*, int total, int avail, const uint8_t* info, const uint8_t* attrs, void* status) {
    if (!g_ready) return 0;
    StatusPending(status);
    MmOp o{Op::Update};
    o.info.assign(info, info + kInfoSize);
    o.attrs.assign(attrs, attrs + kAttrSize);
    o.total = total, o.avail = avail, o.status = status, o.mode = LocalGameMode();
    Queue(std::move(o));
    return 1;
}

int __cdecl UnadvertiseImpl(int, uint8_t*, void*, void* status) {
    if (!g_ready) return 0;
    StatusPending(status);
    MmOp o{Op::Unadvertise};
    o.status = status;
    Queue(std::move(o));
    return 1;
}

int __cdecl FindImpl(int gamer, int edx, void*, const uint8_t* filter, int max, uint8_t* results, int* count, void* status) {
    if (!g_ready) return 0;
    static LONG fullLogged = 0;
    if (InterlockedIncrement(&fullLogged) <= 3)
        Log("mm: Find(gamer %d, edx %d, max %d) full filter %s", gamer, edx, max, Hex(filter, 256).c_str());
    else
        Log("mm: Find(gamer %d, edx %d, max %d) filter %s...", gamer, edx, max, Hex(filter, 64).c_str());
    *count = 0;
    StatusPending(status);
    MmOp o{Op::Find};
    o.results = results, o.max = max, o.count = count, o.status = status, o.mode = FilterMode(filter);
    o.filter.assign(filter, filter + kFilterSize);
    Queue(std::move(o));
    return 1;
}

__declspec(naked) void Thunk_Advertise() {
    __asm { push edx
            push ecx
            call AdvertiseImpl
            add esp, 8
            ret }
}
__declspec(naked) void Thunk_Update() {
    __asm { push edx
            push ecx
            call UpdateImpl
            add esp, 8
            ret }
}
__declspec(naked) void Thunk_Unadvertise() {
    __asm { push edx
            push ecx
            call UnadvertiseImpl
            add esp, 8
            ret }
}
__declspec(naked) void Thunk_Find() {
    __asm { push edx
            push ecx
            call FindImpl
            add esp, 8
            ret }
}

uint8_t* FindPattern(const char* pattern) {
    std::vector<int> pat;
    for (const char* p = pattern; *p;) {
        if (*p == ' ') { ++p; continue; }
        if (*p == '?') { pat.push_back(-1); ++p; continue; }
        pat.push_back(static_cast<int>(strtoul(std::string(p, 2).c_str(), nullptr, 16)));
        p += 2;
    }
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uint8_t* text = base + sec->VirtualAddress;  // .text is the first section
    size_t size = sec->Misc.VirtualSize;
    uint8_t* found = nullptr;
    for (size_t i = 0; i + pat.size() <= size; ++i) {
        size_t k = 0;
        while (k < pat.size() && (pat[k] < 0 || text[i + k] == pat[k])) ++k;
        if (k == pat.size()) {
            if (found) return nullptr;  // not unique
            found = text + i;
        }
    }
    return found;
}

// SteamAPI_Shutdown of the game's steam_api.dll: a one-shot hook that puts the original bytes back,
// stops our Steam use and then runs the original.
uint8_t* g_shutdownFn = nullptr;
uint8_t g_shutdownBytes[5];

void __cdecl Hook_SteamShutdown() {
    g_ready = false;
    g_shutdown = true;
    { std::lock_guard<std::mutex> lk(g_steamUse); }  // the tunnel thread left its current Steam call
    { std::lock_guard<std::mutex> lk(g_voiceUse); }  // and the voice thread its
    DWORD old;
    VirtualProtect(g_shutdownFn, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(g_shutdownFn, g_shutdownBytes, 5);
    VirtualProtect(g_shutdownFn, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_shutdownFn, 5);
    Log("tunnel: the game shuts Steam down; tunnel stopped");
    reinterpret_cast<void(__cdecl*)()>(g_shutdownFn)();
}

void HookSteamShutdown() {
    HMODULE dll = GetModuleHandleW(L"steam_api.dll");
    auto fn = dll ? reinterpret_cast<uint8_t*>(GetProcAddress(dll, "SteamAPI_Shutdown")) : nullptr;
    if (!fn) {
        Log("tunnel: SteamAPI_Shutdown not found, exit not guarded");
        return;
    }
    g_shutdownFn = fn;
    memcpy(g_shutdownBytes, fn, 5);
    uint8_t jmp[5] = {0xE9};
    *reinterpret_cast<int32_t*>(jmp + 1) = static_cast<int32_t>(reinterpret_cast<uint8_t*>(Hook_SteamShutdown) - (fn + 5));
    DWORD old;
    VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(fn, jmp, 5);
    VirtualProtect(fn, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
}

void Detour(const char* name, const char* pattern, void* to) {
    uint8_t* at = FindPattern(pattern);
    if (!at) {
        Log("mm: %s not found (or not unique), matchmaking stays on Rockstar's backend", name);
        return;
    }
    uint8_t jmp[5] = {0xE9};
    *reinterpret_cast<int32_t*>(jmp + 1) = static_cast<int32_t>(static_cast<uint8_t*>(to) - (at + 5));
    DWORD old;
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, jmp, 5);
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    Log("mm: %s hooked at exe+0x%X", name, static_cast<unsigned>(at - reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr))));
}
}  // namespace

void TunnelInstallHooks() {
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), "WS2_32.dll") != 0) continue;
        PatchImport(base, imp, 20, "sendto", reinterpret_cast<void*>(Hook_sendto), reinterpret_cast<void**>(&Real_sendto));
        PatchImport(base, imp, 17, "recvfrom", reinterpret_cast<void*>(Hook_recvfrom), reinterpret_cast<void**>(&Real_recvfrom));
        PatchImport(base, imp, 18, "select", reinterpret_cast<void*>(Hook_select), reinterpret_cast<void**>(&Real_select));
        PatchImport(base, imp, 57, "gethostname", reinterpret_cast<void*>(Hook_gethostname), reinterpret_cast<void**>(&Real_gethostname));
        PatchImport(base, imp, 3, "closesocket", reinterpret_cast<void*>(Hook_closesocket), reinterpret_cast<void**>(&Real_closesocket));
        PatchImport(base, imp, 23, "socket", reinterpret_cast<void*>(Hook_socket), reinterpret_cast<void**>(&Real_socket));
        PatchImport(base, imp, 2, "bind", reinterpret_cast<void*>(Hook_bind), reinterpret_cast<void**>(&Real_bind));
        PatchImport(base, imp, 0, "getaddrinfo", reinterpret_cast<void*>(Hook_getaddrinfo), reinterpret_cast<void**>(&Real_getaddrinfo));
        bool ok = Real_sendto && Real_recvfrom && Real_select && Real_gethostname && Real_closesocket && Real_getaddrinfo && Real_socket && Real_bind;
        Log(ok ? "tunnel: ws2_32 hooks installed" : "tunnel: some ws2_32 hooks are missing");
        return;
    }
    Log("tunnel: GTAIV.exe does not import WS2_32.dll?");
}

void MatchmakingInstallHooks() {
    // Byte patterns (each unique in 1.2.0.59's .text).
    Detour("rlRosMatchmaking::Advertise",
           "83 EC 10 53 55 56 8B C1 32 DB 57 89 54 24 18 89 44 24 1C 88 5C 24 17 E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 8B 7C 24 3C",
           reinterpret_cast<void*>(Thunk_Advertise));
    Detour("rlRosMatchmaking::Update",
           "83 EC 10 53 55 56 8B C1 32 DB 57 89 54 24 18 89 44 24 1C 88 5C 24 17 E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 8B 7C 24 34",
           reinterpret_cast<void*>(Thunk_Update));
    Detour("rlRosMatchmaking::Find", "83 EC 0C 53 55 56 8B C1 32 DB 57 89 54 24 14", reinterpret_cast<void*>(Thunk_Find));
    Detour("rlRosMatchmaking::Unadvertise", "83 EC 10 53 55 56 57 8B FA 8B C1 32 DB 89 7C 24 1C",
           reinterpret_cast<void*>(Thunk_Unadvertise));
}

// True when a recv on this socket would return data right now (tunnel inbox or the real socket).
bool TunnelReadable(uintptr_t s) {
    if (g_ready) {
        Pump();
        if (HasFor(s)) return true;
    }
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv{0, 0};
    return Real_select(0, &rd, nullptr, nullptr, &tv) > 0;
}

// After joining the inviter's Steam lobby, hand its game session to the game (as rage's own invite
// handling would). The host publishes its rlSessionInfo while it is in a network game; retry a
// while if it is still on its way there.
uint64_t g_invitePendingLobby = 0;
int g_inviteTries = 0;

void DeliverInvite() {
    CSteamID lobby(g_invitePendingLobby);
    const char* hosting = g_steam.mm->GetLobbyData(lobby, kSessionKey);
    uint8_t info[kInfoSize];
    if (hosting && strcmp(hosting, "1") == 0 && Unhex(g_steam.mm->GetLobbyData(lobby, "xls_info"), info, kInfoSize)) {
        g_invitePendingLobby = 0;
        uint64_t host = _strtoui64(g_steam.mm->GetLobbyData(lobby, "xls_host"), nullptr, 10);
        if (host) {
            std::lock_guard<std::mutex> lk(g_lock);
            uint32_t ip = SyntheticIp(CSteamID(host));
            g_dynamic[host] = ip, g_ipOf[host] = ip, g_idOf[ip] = host;
        }
        const char* ep = g_steam.mm->GetLobbyData(lobby, "xls_ep");
        DirectQueueInvite(info, ep && *ep ? atoi(ep) : -1);
        return;
    }
    if (++g_inviteTries == 1) Log("invite: the inviter is not in a network game yet, waiting");
    if (g_inviteTries > 300) {  // a minute
        Log("invite: the inviter never published a game session, giving up");
        g_invitePendingLobby = 0;
    }
}

unsigned TunnelSelfIp() { return g_ready ? g_selfIp : 0; }
unsigned long TunnelThreadId() { return g_tunnelTid; }

void TunnelBrowse(long gen) {
    if (!g_ready) {
        DirectBrowseResults(nullptr, 0, gen);
        return;
    }
    MmOp o{Op::Browse};
    o.gen = gen;
    Queue(std::move(o));
}

// The host publishes whether its session is started (net state 10, NETWORK_START_SESSION done) in its
// lobby; joiners pass the host's value to the game thread (see SessionSync in net_direct.cpp).
void SyncSessionStarted() {
    CSteamID lobby;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        lobby = g_lobby;
    }
    if (!lobby.IsValid()) return;
    int role = DirectSessionRole();
    if (g_steam.mm->GetLobbyOwner(lobby) == g_steam.self) {
        // We inherited the lobby because its host left (closed the game): its session is gone, so stop
        // advertising it, or searches would still offer it.
        const char* hostText = g_steam.mm->GetLobbyData(lobby, "xls_host");
        uint64_t host = hostText && *hostText ? _strtoui64(hostText, nullptr, 10) : 0;
        if (host && host != g_steam.self.ConvertToUint64()) {
            const char* adv = g_steam.mm->GetLobbyData(lobby, kSessionKey);
            if (adv && strcmp(adv, "0") != 0) {
                g_steam.mm->SetLobbyData(lobby, kSessionKey, "0");
                g_steam.mm->SetLobbyData(lobby, "xls_started", "0");
                Log("tunnel: host %llu left lobby %llu; we own it now and withdrew its session from searches", host,
                    lobby.ConvertToUint64());
            }
            return;
        }
        static int published = -1;
        int started = role == 1;
        if (started != published) {
            published = started;
            g_steam.mm->SetLobbyData(lobby, "xls_started", started ? "1" : "0");
            Log("tunnel: session %s (published to the lobby)", started ? "started" : "not started");
        }
        return;
    }
    const char* v = g_steam.mm->GetLobbyData(lobby, "xls_started");
    DirectHostSessionStarted(v && *v ? (strcmp(v, "1") == 0) : -1);
}

void TunnelRun() {
    g_tunnelTid = GetCurrentThreadId();
    for (int i = 0; i < 1200 && !InitSteam(); ++i) Sleep(250);  // the game initialises Steam itself
    if (!g_steam.self.IsValid()) {
        Log("tunnel: Steam not available, virtual LAN off");
        return;
    }
    g_selfIp = SyntheticIp(g_steam.self);
    HookSteamShutdown();
    std::unique_lock<std::mutex> use(g_steamUse);
    SetLobby(CSteamID());
    g_cbJoin.Register();
    g_cbSession.Register();
    g_cbChat.Register();
    g_cbFailed.Register();
    g_ready = true;
    Log("tunnel: Steam ready, %s is at %s", g_steam.friends->GetPersonaName(), IpText(g_selfIp).c_str());
    CreateOwnLobby();
    CheckLaunchInvite();

    for (DWORD tick = 0;; ++tick) {
        if (g_shutdown) break;
        if (uint64_t join = g_joinRequest.exchange(0)) {
            bool invite = g_joinIsInvite.exchange(false);
            JoinLobby(join);
            if (invite) g_invitePendingLobby = join, g_inviteTries = 0;
        }
        if (g_invitePendingLobby && tick % 4 == 0) DeliverInvite();
        Pump();
        if (tick % 20 == 0) RefreshMembers();  // every second
        if (tick % 5 == 0) SyncSessionStarted();
        if (tick % 20 == 10) TraceDumpState();
        if (tick % 20 == 5) DirectTick(), DirectLogSocket();
        ProcessMatchmaking();
        if (tick % 200 == 0) {                 // every 10 seconds, when something moved
            static uint32_t last = 0;
            uint32_t now = g_txPkts + g_rxPkts;
            if (now != last) {
                last = now;
                Log("tunnel: sent %u pkts / %u B (%u broadcasts), received %u pkts / %u B, delivered %u, dropped %u",
                    g_txPkts.load(), g_txBytes.load(), g_txBcast.load(), g_rxPkts.load(), g_rxBytes.load(),
                    g_rxDelivered.load(), g_rxDropped.load());
            }
        }
        use.unlock();
        Sleep(50);
        use.lock();
    }
    Log("tunnel: thread %lu ends (Steam shut down)", GetCurrentThreadId());
}

// ---- voice (voice12.cpp): Opus frames on a channel of their own, straight to the player's SteamID --
constexpr int kVoiceChannel = 13;

uint64_t TunnelSteamIdForIp(uint32_t ipNet) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_idOf.find(ipNet);
    return it == g_idOf.end() ? 0 : it->second;
}

bool TunnelVoiceSend(uint64_t id, const void* data, int len) {
    std::lock_guard<std::mutex> use(g_voiceUse);
    if (!g_ready || !id) return false;
    SteamNetworkingIdentity who = Identity(id);
    return g_steam.msgs->SendMessageToUser(who, data, static_cast<uint32>(len),
                                           k_nSteamNetworkingSend_UnreliableNoNagle | k_nSteamNetworkingSend_AutoRestartBrokenSession,
                                           kVoiceChannel) == k_EResultOK;
}

int TunnelVoiceReceive(void (*sink)(uint64_t from, const uint8_t* data, int len)) {
    std::lock_guard<std::mutex> use(g_voiceUse);
    int total = 0;
    SteamNetworkingMessage_t* m[32];
    while (g_ready) {
        int n = g_steam.msgs->ReceiveMessagesOnChannel(kVoiceChannel, m, 32);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            sink(m[i]->m_identityPeer.GetSteamID64(), static_cast<const uint8_t*>(m[i]->m_pData), m[i]->m_cbSize);
            m[i]->Release();
        }
        total += n;
    }
    return total;
}
