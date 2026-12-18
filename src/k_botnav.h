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

// Progress measure for stall and setback detection: the route cost from the
// bot's cell to the target it is committed to (10 per straight cell). It
// goes down as the bot drives the route. Call after K_BotNavGetTarget in the
// same tic. Returns UINT32_MAX when unknown (off the grid, or no route).
// *target gets the target's checkpoint number (0 = finish line, -1 = none),
// *node the bot's grid cell (-1 = off the grid). Either may be NULL.
UINT32 K_BotNavProgress(player_t *player, INT32 *target, INT32 *node);

// --- For the racing line (k_botline.c) ---

// Builds the navigation data if needed. False if the map has none.
boolean K_BotNavReady(void);

// A point of the lap path: a grid cell centre and its surface height.
typedef struct
{
	fixed_t x, y, z;
	INT32 node;
	boolean jump; // reached from the previous point by a jump over a pit
} botnavpt_t;

// One lap along the routes, finish line to finish line, through every
// checkpoint that has a route, as a closed loop of cell centres (the last
// point leads back to the first). *out is Z_Malloc'd; the caller frees it.
// Returns the number of points, 0 on failure.
INT32 K_BotNavLapPath(botnavpt_t **out);

// What stopped K_BotNavFreeWidth.
#define BOTNAV_EDGE_NONE    0 // reached maxw
#define BOTNAV_EDGE_WALL    1
#define BOTNAV_EDGE_PIT     2
#define BOTNAV_EDGE_OFFROAD 3

// How far a kart can go from (x,y), on the surface at height z, in the
// direction of the unit vector (ux,uy), moving across the grid (walls,
// steps and pits block; offroad is an edge unless the start is offroad).
// Coarse: measured to the last grid cell reached, up to maxw.
fixed_t K_BotNavFreeWidth(fixed_t x, fixed_t y, fixed_t z, fixed_t ux, fixed_t uy, fixed_t maxw, UINT8 *edge);

// Is (x,y) on the grid, on the surface nearest below height *z? If so,
// *z becomes that surface's height.
boolean K_BotNavSurfaceZ(fixed_t x, fixed_t y, fixed_t *z);

// Is the surface at (x,y), nearest below height z, offroad?
boolean K_BotNavOffroadAt(fixed_t x, fixed_t y, fixed_t z);

// Gate of the grid cell at a point: checkpoint number, 0 = finish line,
// -1 = none, -2 = off the grid.
INT32 K_BotNavGateAt(fixed_t x, fixed_t y, fixed_t z);

// Can a kart at height z1 drive straight from (x1,y1) to (x2,y2)?
boolean K_BotNavTrace(fixed_t x1, fixed_t y1, fixed_t z1, fixed_t x2, fixed_t y2);

// Developer: writes the current map's navigation grid to a text file
// (format in the function), building it first if needed. For offline
// inspection only; see docs/RACING_BOT.md §8.1.
void K_BotNavDump(const char *path);

// Developer (botnavprobe x y): prints the sector, its 3D floors and the graph nodes at a point.
void K_BotNavProbe(fixed_t x, fixed_t y);

// Developer (botnavroute x y z checkpoint): prints the graph's route from a point to a checkpoint.
void K_BotNavRoute(fixed_t x, fixed_t y, fixed_t z, INT32 cp);

#endif
