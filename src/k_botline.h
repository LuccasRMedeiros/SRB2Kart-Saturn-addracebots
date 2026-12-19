// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_botline.h
/// \brief Race bot racing line: one optimal line per map, with a speed profile.
///
/// Design: docs/RACING_BOT.md §5.2.7 and Phase 2c. AI-side data only; nothing
/// here is simulation state, and nothing here may change the world.

#ifndef __K_BOTLINE__
#define __K_BOTLINE__

#include <stdio.h>
#include "d_player.h"

// Drops the current map's racing line (called from K_BotNavReset), and
// forgets every player's place on it.
void K_BotLineReset(void);

// Forgets one player's place on the line (a new bot in that slot).
void K_BotLineResetPlayer(INT32 playernum);

// Where a bot following the racing line should steer, and how fast it
// should be going now to make the coming curves (map units per tic, like
// player->speed). Builds the line on first use for the current map.
// Returns false when the line can't be used right now: no line for this
// map, or the bot is too far from it or facing the wrong way. The caller
// then steers by the route (K_BotNavGetTarget), which leads back to it.
boolean K_BotLineSteer(player_t *player, fixed_t *tx, fixed_t *ty, fixed_t *speed);

// A bot hit a wall: remembers the spot just ahead of it as blocked, so the
// bots steer around it from then on (dynamic avoidance).
void K_BotLineNoteHit(player_t *player);

// Developer: appends the line to a botnavdump file (format in the function).
void K_BotLineDump(FILE *f);

// True when the racing line is straight ahead of the player (set by K_BotLineSteer).
extern boolean botline_straight[MAXPLAYERS];
extern float botline_heading[MAXPLAYERS]; // radians, of the line at the player
extern float botline_lateral[MAXPLAYERS]; // units from the line, left positive

// Developer (botdebug 4): spawns the racing line near the viewed player as short-lived markers,
// yellow where it can be driven flat out to red where the bot must brake, blue for jumps.
void K_BotLineDrawHeat(void);

#endif
