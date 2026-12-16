// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_botnav.h
/// \brief Race bot navigation: per-map route graph and along-track distance.
///
/// Design: docs/RACING_BOT.md §5.2 and Phase 2b. AI-side data only; nothing
/// here is simulation state, and nothing here may change the world.

#ifndef __K_BOTNAV__
#define __K_BOTNAV__

#include "d_player.h"

// Drops the current map's navigation data. Called when a level is set up
// and when bots are cleared. The data is rebuilt on first use.
void K_BotNavReset(void);

// Finds the point a bot should steer toward to make progress: the next
// checkpoint, or the finish line once all checkpoints are done. Builds the
// navigation data on first use for the current map.
// Returns false if no route is known from the bot's position.
boolean K_BotNavGetTarget(player_t *player, fixed_t *tx, fixed_t *ty);

#endif
