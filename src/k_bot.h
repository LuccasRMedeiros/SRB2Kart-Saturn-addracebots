// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_bot.h
/// \brief Race bots for offline (non-netgame) sessions.
///
/// Design and rules: docs/RACING_BOT.md. Nothing in this module may affect
/// a netgame: every entry point is gated by K_OfflineRaceActive() or by
/// player_t.racebot, which is never set online.

#ifndef __K_BOT__
#define __K_BOT__

#include "d_player.h"
#include "d_ticcmd.h"

extern consvar_t cv_offlinebots;
extern consvar_t cv_botdebug;
extern consvar_t cv_botminimap; // restrict the navigation grid to what the course minimap draws
extern consvar_t cv_botsteergain;
extern consvar_t cv_botsteerlead;
extern consvar_t cv_botlineslip;
extern consvar_t cv_botsatcoast;
extern consvar_t cv_botlatol;

void K_RegisterBotCvars(void);

// Marks the current session as an offline race that may contain bots.
// Set by the Multiplayer > Offline menu, cleared by CL_Reset.
void K_SetOfflineRace(boolean active);

// True only for a local, non-networked server session started as an
// offline race. Always false in a netgame.
boolean K_OfflineRaceActive(void);

// Removes every race bot and clears the flag on all slots. Called from
// CL_Reset so no bot (or stale racebot flag) survives into another session.
void K_ClearRaceBots(void);

// Adds or removes bot players so the grid has the requested number of bots.
// Called on map change, before G_InitNew.
void K_UpdateRaceBots(void);

// Builds the ticcmd for a race bot. Called from G_Ticker, never during
// demo playback.
// Developer: hands player 'slot' (0-based) to the AI, or back to the human.
// Offline only; refused in a netgame.
void K_SetPlayerAutopilot(INT32 slot, boolean on);

void K_BuildBotTiccmd(player_t *player, ticcmd_t *cmd);

#endif
