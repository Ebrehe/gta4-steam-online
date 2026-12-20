// Accepting a Steam invite: 1.2 already turns a platform invite into rage's
// rlPresenceEventInviteAccepted (ctor 0x6C3550(gamerInfo*, inviter[16]*, sessionInfo*) ret 0xC: gamer
// info copied to +0x10, session token/id to +0x80, host peer address to +0x90, inviter to +0xC8; dispatched by
// 0x6C6450(event*) stdcall; the game's handler then joins the session, see 0x6C5A1A). Our Steam
// lobbies carry the host's rlSessionInfo, so build the same event from it, on the game thread.
//
// The game's handler for that event (0x482E60, event id 5) checks that the event is for the local
// gamer, then stores the invite as the pending one: 0x480B60, thiscall(ecx pending 0x211B680;
// sessionInfo*, gamerInfo*, inviter[16]*, -1, -1, 0) ret 0x18, status +0xD4 = 2. The network frame
// (0x481B20) takes it from there: confirmation screen, episode switch, join. Going through the
// presence dispatcher crashed the game right after the invite (a smashed return address in the main
// loop), so store the pending invite the way the handler does and leave the dispatcher out.
// The episode the game runs (0 IV, 1 TLAD, 2 TBoGT) is at kCurrentEpisode: 0x481ECD compares the
// invite's episode with it and switches when they differ.
#include <cstring>

#include "internal.h"

namespace g12 {
namespace {

uint8_t g_inviteInfo[0x48];
volatile LONG g_inviteEpisode = -1;
volatile LONG g_invitePending = 0;

// Careful with operand names in __asm: a variable called `si` is read as the 16-bit register SI.
// That pushed 2 bytes instead of the session info pointer, which misaligned the stack and crashed
// every invite until 2026-12-12 (smashed return address 0xFFFF7586, then reads of garbage pointers).
bool SetPendingInvite(void* fn, void* pending, uint8_t* sessionInfo, void* gamer, uint8_t* inv, int episode) {
    uint8_t r = 0;
    __asm {
        push 0
        push -1
        push episode
        push inv
        push gamer
        push sessionInfo
        mov ecx, pending
        call fn
        mov r, al
    }
    return r != 0;
}

bool PendingBusy(void* fn, void* pending) {
    uint8_t r = 0;
    __asm {
        mov ecx, pending
        call fn
        mov r, al
    }
    return r != 0;
}

int InviteFault(EXCEPTION_POINTERS* x) {
    uintptr_t at = reinterpret_cast<uintptr_t>(x->ExceptionRecord->ExceptionAddress);
    Log("invite: CRASH avoided while storing the invite: exception %08X at exe+%X", x->ExceptionRecord->ExceptionCode,
        static_cast<unsigned>(at - reinterpret_cast<uintptr_t>(Base())));
    return EXCEPTION_EXECUTE_HANDLER;
}

void FireInvite() {
    static uint8_t info[0x48];
    static uint8_t inviter[16];
    memcpy(info, g_inviteInfo, sizeof info);
    // rlGamerHandle: u64 Rockstar ID, u8 service (3) at +8, u8 at +9 (see FromString at exe+0x2BD230).
    // Take the local player's handle (gamer info +0x48) as the template and put the host's ID (from
    // its peer address +0x30) in it.
    memcpy(inviter, Base() + kLocalGamerInfo + 0x48, sizeof inviter);
    if (Field<uint8_t>(inviter, 8) != 3) memset(inviter, 0, sizeof inviter), Field<uint16_t>(inviter, 8) = 3;
    memcpy(inviter, info + 0x10 + 0x30, 8);
    uint8_t* pending = Base() + kPendingInvite;
    uint32_t ip = Field<uint32_t>(info, 0x10 + 0x1C);
    Log("invite: session %016llX, host %u.%u.%u.%u, inviter id %016llX service %u; pending status %d, invite flow %d",
        Field<uint64_t>(info, 8), ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, Field<uint64_t>(inviter, 0),
        Field<uint8_t>(inviter, 8), Field<int>(pending, 0xD4), Field<int>(Base() + kInviteFlow, 0));
    __try {
        if (PendingBusy(Base() + kPendingBusy, pending)) {
            Log("invite: the game already has an invite pending, this one is ignored");
            return;
        }
        // The game's handler passes -1 as the episode (+0xC8), which the join then takes for a DLC it
        // does not have ("You need The Lost and Damned"). Use the host's episode, else ours.
        int episode = g_inviteEpisode;
        if (episode < 0 || episode > 2) episode = Field<int>(Base() + kCurrentEpisode, 0);
        if (episode < 0 || episode > 2) episode = 0;
        bool ok = SetPendingInvite(Base() + kSetPendingInvite, pending, info, Base() + kLocalGamerInfo, inviter, episode);
        Log("invite: stored as the game's pending invite (%s), status %d, episode %d (host's %ld, ours %d)", ok ? "ok" : "refused",
            Field<int>(pending, 0xD4), episode, g_inviteEpisode, Field<int>(Base() + kCurrentEpisode, 0));
    } __except (InviteFault(GetExceptionInformation())) {
    }
}

// Log the game's invite handling as it moves on (pending status, accept/switch flow).
void WatchInvite() {
    static int lastStatus = -100, lastFlow = -100;
    static LONG logged = 0;
    int status = Field<int>(Base() + kPendingInvite, 0xD4), flow = Field<int>(Base() + kInviteFlow, 0);
    if ((status != lastStatus || flow != lastFlow) && logged < 60) {
        ++logged;
        Log("invite: pending status %d, invite flow %d, episode %d, net state %u", status, flow,
            Field<int>(Base() + kPendingInvite, 0xC8), NetState());
        lastStatus = status, lastFlow = flow;
    }
}

}  // namespace

void InviteTick() {
    if (InterlockedExchange(&g_invitePending, 0)) FireInvite();
    WatchInvite();
}

}  // namespace g12

// Tunnel thread: the invite's host session info, delivered on the next network frame.
void DirectQueueInvite(const uint8_t* info, int episode) {
    using namespace g12;
    memcpy(g_inviteInfo, info, sizeof g_inviteInfo);
    InterlockedExchange(&g_inviteEpisode, episode);
    InterlockedExchange(&g_invitePending, 1);
    Log("invite: queued, waiting for the game's network frame");
}
