// GTA IV 1.2.0.59 port: calls between the ASI's game-side files. Everything here runs on the game
// thread (from the network frame, PumpOnce in net_direct.cpp) unless it says otherwise.
#pragma once

#include "game.h"

namespace g12 {

// fixes.cpp: small game fixes, each behind its own switch (settings.h).
void InstallGameFixes();  // at start, before the network hooks
void BackgroundTick();

// lobby.cpp: Custom Match list and Quick Match from Steam lobbies.
void LobbyInstallHooks();  // after the receive pump is in place
void BrowseTick();
void QuickMatchTick();

// session.cpp: watches over the network session.
void AudioWatch();
void LeaveWatch();
void OpPendingWatch();
void SessionSync();
void RenewDetailHandlers();
void HostGoneTick();
void PeerGoneTick();

// invite.cpp: Steam invites into the game's pending invite.
void InviteTick();

}  // namespace g12
