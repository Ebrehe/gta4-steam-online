// Custom Match lobby list and Quick Match, filled from Steam lobbies instead of Rockstar's matchmaking.
//
// NETWORK_START_EXTENDED_SEARCH (0x47AF00) allocates the browser object (pointer at live 0x1FC5FDC),
// sets net state 0x12 and "pending" (live 0x2098E00), then calls the online query 0x47AE20
// (fastcall, ecx = search config; once per game mode when the player searches for "any"). Each frame
// 0x4798A0 collected rlRosMatchmaking results and pinged every host (QoS) before showing it, which
// needed tunnels, details and a filter that never matched without Rockstar's servers. Hosts now
// publish their session info and their list description (live 0x2098E08, 0xBC bytes: name[32],
// flags +0x40, network game config +0x44) in their Steam lobby, and the list is filled from those,
// laid out as follows:
//   browser +0x00  search config (30 dwords, [0] mode, -1 any; [4] episode)
//           +0x78  number of games
//           +0x88  join results, 0x670 bytes each, session info at +0x40 (SET_SERVER_ID copies one)
//           +0x28458 list records, 0xF88 bytes each: flags +0xEBC (1 updated, 0x10 matches),
//                  latency +0xEC4, description +0xEC8
#include <cstring>

#include "internal.h"

namespace g12 {
namespace {

struct BrowseGame {
    uint8_t info[0x48];
    uint8_t desc[kDescSize];
};
SRWLOCK g_browseLock = SRWLOCK_INIT;
BrowseGame g_browseFound[kMaxGames];
int g_browseFoundCount = 0;
volatile LONG g_browseGen = 0;        // search number, bumped by each new search
volatile LONG g_browseDoneGen = 0;    // the tunnel thread finished this search
uint8_t* g_browseObject = nullptr;    // browser object of the running search
DWORD g_browseStart = 0;

// 0x47AE20 replacement: start one Steam search per menu search.
void __fastcall Hook_BrowseQuery(const uint8_t* cfg) {
    uint8_t* b = Field<uint8_t*>(Base() + kLobbyList, 0);
    if (!b) {
        Field<int32_t>(Base() + kBrowsePending, 0) = 0;
        return;
    }
    if (b == g_browseObject && GetTickCount() - g_browseStart < 2000) return;  // the same search, next mode
    g_browseObject = b;
    g_browseStart = GetTickCount();
    LONG gen = InterlockedIncrement(&g_browseGen);
    Log("lobby: Custom Match search %ld (mode %d, episode %d), asking Steam", gen, Field<int>(b, 0), Field<int>(b, 0x10));
    TunnelBrowse(gen);
    (void)cfg;
}

// 0x4798A0 replacement: nothing to collect or ping, BrowseTick fills the list.
void __cdecl Hook_BrowseTick() {}

void AddGame(uint8_t* b, const BrowseGame& g) {
    uint32_t k = Field<uint32_t>(b, 0x78);
    if (k >= kMaxGames) return;
    for (uint32_t i = 0; i < k; ++i)
        if (memcmp(b + 0x88 + i * kResultSize + 0x40, g.info, 0x20) == 0) return;  // same session tokens and key
    uint8_t* res = b + 0x88 + k * kResultSize;
    uint8_t* rec = b + 0x28458 + k * kRecordSize;
    memset(res, 0, kResultSize);
    memcpy(res + 0x40, g.info, sizeof g.info);
    memcpy(rec + 0xEC8, g.desc, kDescSize);
    rec[0xEC8 + 31] = 0;
    Field<uint32_t>(rec, 0xEC4) = 60;
    int want = Field<int>(b, 0), mode = Field<int>(const_cast<uint8_t*>(g.desc), 0x44);
    int wantEp = Field<int>(b, 0x10), ep = Field<int>(const_cast<uint8_t*>(g.desc), 0x44 + 0x10);
    bool matches = (want == -1 || want == mode) && (wantEp == -1 || wantEp == ep);
    rec[0xEBC] = static_cast<uint8_t>(1 | (matches ? 0x10 : 0));
    Field<uint32_t>(b, 0x78) = k + 1;
    Field<uint32_t>(Base() + kResultCount, 0) = k + 1;
    Log("lobby: game %u: %.31s, mode %d, episode %d%s", k + 1, reinterpret_cast<const char*>(g.desc), mode, ep,
        matches ? "" : " (filtered out by the search settings)");
}

// Quick Match: NETWORK_FIND_GAME (0x47ACA0, cdecl mode, ranked, episode, teams) points the results at
// 0x14E0978 (10 x 0x670, session info at +0x40), count 0x14DE1B4, and starts a matchmaking task that
// finds sessions and then asks each host for its details (0x6CAAF0). That second step needs the
// connection manager, which in 1.2 only exists inside a session: it failed at once, the task found
// nothing and the game hosted its own match instead of joining. Answer the search from the Steam
// lobbies instead; joining then takes the same path as Custom Match.
void(__cdecl* Orig_FindGame)(int, int, int, int) = nullptr;
volatile LONG g_quickGen = 0;
int g_quickMode = -1, g_quickEpisode = -1;
DWORD g_quickStart = 0;

void __cdecl Hook_FindGame(int mode, int ranked, int episode, int teams) {
    if (!TunnelSelfIp()) {
        Log("quick match: Steam not ready, the game's own search runs");
        Orig_FindGame(mode, ranked, episode, teams);
        return;
    }
    uint8_t* b = Base();
    Field<uint8_t*>(b + kFindResultsPtr, 0) = b + kFindResults;
    Field<uint32_t>(b + kFindResultsCap, 0) = 10;
    Field<uint32_t>(b + kResultCount, 0) = 0;
    Field<int32_t>(b + kSearchState, 0) = 1;  // NETWORK_FIND_GAME_PENDING
    g_quickMode = mode, g_quickEpisode = episode, g_quickStart = GetTickCount();
    LONG gen = InterlockedIncrement(&g_browseGen);
    InterlockedExchange(&g_quickGen, gen);
    Log("quick match: search %ld (mode %d, ranked %d, episode %d, teams %d), asking Steam", gen, mode, ranked, episode, teams);
    TunnelBrowse(gen);
}

}  // namespace

void LobbyInstallHooks() {
    // Custom Match list from Steam (see Hook_BrowseQuery). 0x4798A0 starts with mov eax,[abs32].
    if (Hookable(kBrowseQuery, "81ec08060000") && (Base()[kBrowseTick] == 0xA1 || HookedByOther(kBrowseTick))) {
        Detour(kBrowseQuery, 6, reinterpret_cast<void*>(Hook_BrowseQuery));
        Detour(kBrowseTick, 5, reinterpret_cast<void*>(Hook_BrowseTick));
        Log("direct: Custom Match list comes from Steam lobbies");
        if (Hookable(kFindGame, "558bec83e4f8")) {
            Orig_FindGame = reinterpret_cast<void(__cdecl*)(int, int, int, int)>(Detour(kFindGame, 6, reinterpret_cast<void*>(Hook_FindGame)));
            Log(Orig_FindGame ? "direct: Quick Match searches Steam lobbies" : "direct: Quick Match hook FAILED");
        } else {
            Log("direct: Quick Match hook NOT installed (bytes differ)");
        }
    } else {
        Log("direct: Custom Match list hooks NOT installed (bytes differ)");
    }
}

// Game thread: put the Steam results into the menu's list and end the search.
void BrowseTick() {
    uint8_t* b = Field<uint8_t*>(Base() + kLobbyList, 0);
    if (!g_browseObject) return;
    if (b != g_browseObject || !Field<int32_t>(Base() + kBrowsePending, 0)) {
        g_browseObject = nullptr;  // the menu closed or finished the search
        return;
    }
    LONG gen = g_browseGen;
    if (g_browseDoneGen == gen) {
        AcquireSRWLockShared(&g_browseLock);
        for (int i = 0; i < g_browseFoundCount; ++i) AddGame(b, g_browseFound[i]);
        int n = g_browseFoundCount;
        ReleaseSRWLockShared(&g_browseLock);
        Field<int32_t>(Base() + kBrowsePending, 0) = 0;
        g_browseObject = nullptr;
        Log("lobby: Custom Match search %ld complete, %d game(s) from Steam", gen, n);
    } else if (GetTickCount() - g_browseStart > 15000) {
        Field<int32_t>(Base() + kBrowsePending, 0) = 0;
        g_browseObject = nullptr;
        Log("lobby: Custom Match search %ld: Steam did not answer in 15 s", gen);
    }
}

// Game thread: hand the Steam sessions of the wanted mode and episode to the game.
void QuickMatchTick() {
    LONG gen = g_quickGen;
    if (!gen) return;
    uint8_t* b = Base();
    if (Field<int32_t>(b + kSearchState, 0) != 1) {
        InterlockedExchange(&g_quickGen, 0);
        Log("quick match: search %ld cancelled by the game", gen);
        return;
    }
    if (g_browseDoneGen != gen) {
        if (GetTickCount() - g_quickStart < 15000) return;
        Field<uint32_t>(b + kResultCount, 0) = 0;
        Field<int32_t>(b + kSearchState, 0) = 0;
        InterlockedExchange(&g_quickGen, 0);
        Log("quick match: search %ld: Steam did not answer in 15 s, the game will host", gen);
        return;
    }
    uint32_t n = 0;
    AcquireSRWLockShared(&g_browseLock);
    for (int i = 0; i < g_browseFoundCount && n < 10; ++i) {
        const BrowseGame& g = g_browseFound[i];
        int mode = Field<int>(const_cast<uint8_t*>(g.desc), 0x44), ep = Field<int>(const_cast<uint8_t*>(g.desc), 0x44 + 0x10);
        bool ok = (g_quickMode < 0 || mode == g_quickMode) && (g_quickEpisode < 0 || ep == g_quickEpisode);
        Log("quick match: %.31s, mode %d, episode %d%s", reinterpret_cast<const char*>(g.desc), mode, ep, ok ? "" : " (other mode or episode, skipped)");
        if (!ok) continue;
        uint8_t* res = b + kFindResults + n * kResultSize;
        memset(res, 0, kResultSize);
        memcpy(res + 0x40, g.info, sizeof g.info);
        ++n;
    }
    ReleaseSRWLockShared(&g_browseLock);
    Field<uint32_t>(b + kResultCount, 0) = n;
    Field<int32_t>(b + kSearchState, 0) = 0;
    InterlockedExchange(&g_quickGen, 0);
    Log("quick match: search %ld complete, %u game(s) to join%s", gen, n, n ? "" : "; the game will host");
}

}  // namespace g12

// Tunnel thread: the sessions of a Custom Match or Quick Match search.
void DirectBrowseResults(const uint8_t* games, int count, long gen) {
    using namespace g12;
    AcquireSRWLockExclusive(&g_browseLock);
    g_browseFoundCount = count < static_cast<int>(kMaxGames) ? count : static_cast<int>(kMaxGames);
    memcpy(g_browseFound, games, g_browseFoundCount * sizeof(BrowseGame));
    ReleaseSRWLockExclusive(&g_browseLock);
    InterlockedExchange(&g_browseDoneGen, gen);
}

void DirectHostDescription(uint8_t* out) {
    using namespace g12;
    memcpy(out, Base() + kHostDesc, kDescSize);
    memcpy(out + 0x44, Base() + kHostConfig, 0x78);  // the live config
    out[31] = 0;
}
