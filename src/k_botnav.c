// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_botnav.c
/// \brief Race bot navigation: per-map route graph and along-track distance.
///
/// Design: docs/RACING_BOT.md §5.2 and Phase 2b.
///
/// The map is covered by a grid of square cells. Starting from the player
/// starts, a flood fill keeps the cells a kart can drive to. A move between
/// neighbouring cells is blocked by one-sided or impassable lines, by a step
/// up taller than the kart can climb, by too little headroom, or by a death
/// pit. Other terrain (offroad etc.) is ignored on purpose for now.
///
/// Gaps over death pits are crossed only by explicit *jump edges*: from a
/// cell at a pit's edge, straight across the pit to the first solid cell, and
/// only if the landing is not higher than the take-off.
///
/// For every checkpoint number, and for the finish line, a backwards
/// Dijkstra gives each cell its distance to that target. Other checkpoint
/// and finish areas act as one-way gates, so only forward routes count. A
/// bot follows the distance field of its target downhill, looking ahead as
/// far as it has a clear path.
///
/// Targets come from the lap rules, which every race map must follow:
/// "Starpost Activator" sectors (section 4 = 1) mapped to the number of the
/// starpost inside them, and finish line sectors (section 4 = 10).
///
/// Everything here only reads the world. P_PathTraverse only touches
/// transient globals (validcount, the intercept list), which the game resets
/// before each of its own uses.

#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "g_game.h" // players
#include "i_system.h"
#include "info.h"
#include "p_local.h"
#include "p_maputl.h"
#include "p_setup.h" // numcoopstarts
#include "p_mobj.h" // numstarposts
#include "p_slopes.h"
#include "p_spec.h"
#include "r_data.h" // textures, for solid midtextures
#include "r_main.h"
#include "r_state.h"
#include "z_zone.h"
#include <math.h> // sqrt, for jump reach (build time only, AI-side)
#include "k_botnav.h"
#include "k_bot.h" // cv_botdebug

#define NAV_INF       UINT32_MAX
#define NAV_LOOKAHEAD 10 // cells followed downhill when picking a steer point
#define NAV_SEARCH    3  // ring radius searched when the bot is off the grid
#define NAV_MAXJUMP   16 // longest jump scanned across a pit, in cells

#define NAVF_WALL    1 // a move out of this cell is blocked (wall, ledge or pit)
#define NAVF_PITEDGE 2 // a move out of this cell would enter a death pit

#define COST_STRAIGHT 10
#define COST_DIAGONAL 14
#define WALL_MARGIN   4  // cells of extra margin kept from walls
// Extra cost to enter a cell, by distance from the nearest wall or pit edge.
// Fading over several cells keeps routes off walls: with only the cell
// against the wall penalized, routes ran one cell from it and karts scraped
// along (MAP01's bridge).
static const UINT32 costwall[WALL_MARGIN] = { 20, 12, 6, 3 };
#define COST_JUMP     40 // extra cost of a jump edge
#define PIT_MARGIN    3  // cells of extra margin kept from pit edges
static const UINT32 costpit[PIT_MARGIN] = { 80, 40, 20 }; // by distance from the edge

// A node is one drivable surface in one grid cell. A cell can hold several
// (a bridge and the road under it), linked through 'nextlayer'.
typedef struct
{
	INT16 cx, cy;
	UINT8 flags;   // NAVF_*
	UINT8 pitdist; // cells from the nearest pit edge, capped at PIT_MARGIN
	UINT8 walldist; // cells from the nearest wall or pit edge, capped at WALL_MARGIN
	fixed_t z;     // height of the surface driven on in this cell
	INT32 nbr[8];  // node reached by the driveable move in direction d, or -1
	INT32 nextlayer; // next node in the same cell, or -1
} navnode_t;

typedef struct
{
	INT32 from, to;
	UINT32 cost;
} navjump_t;

static const INT32 navdx[8] = { 1, 1, 0, -1, -1, -1,  0,  1 };
static const INT32 navdy[8] = { 0, 1, 1,  1,  0, -1, -1, -1 };

static boolean navbuilt = false;
static boolean navfailed = false;

static fixed_t navorgx, navorgy, navcell;
static INT32 navw, navh;
static INT32 *navindex = NULL;       // navw*navh, cell -> first node (layer list), or -1 (-2: blocked by a solid object)
static navnode_t *navnodes = NULL;
static INT32 numnavnodes = 0;

static navjump_t *navjumps = NULL;
static INT32 numnavjumps = 0, maxnavjumps = 0;
static INT32 *jumpoutstart = NULL, *jumpout = NULL; // CSR: jumps leaving a node
static INT32 *jumpinstart = NULL, *jumpin = NULL;   // CSR: jumps arriving at a node

// Targets: one distance field per checkpoint number, plus the finish line.
#define MAXNAVTARGETS 64
static INT32 numnavtargets = 0;
static INT32 navtargetnum[MAXNAVTARGETS]; // checkpoint number; 0 = finish line
static UINT32 *navdist = NULL;            // numnavtargets * numnavnodes
static INT32 *navgate = NULL;             // per node: checkpoint number, 0 = finish, -1 = none

// The target each player is committed to, so it doesn't flip between two
// allowed targets as distances change. Re-chosen when their checkpoint or
// lap changes.
static struct
{
	INT32 target;
	INT32 starpostnum, laps;
} navchoice[MAXPLAYERS];

// ---------------------------------------------------------------------------
// Geometry tests
// ---------------------------------------------------------------------------

static boolean K_NavIsPit(sector_t *sec)
{
	INT32 s = GETSECSPECIAL(sec->special, 1);
	return (s == 6 || s == 7 || s == 8);
}

static inline boolean K_NavSolidFOF(ffloor_t *rover)
{
	return ((rover->flags & FF_EXISTS) && (rover->flags & FF_BLOCKPLAYER));
}

// The surface a kart at height refz would be driving on in this sector at
// (x,y): the highest solid surface (the sector floor, or the top of a solid
// 3D floor) it can reach, i.e. not more than maxstep above refz. If none is
// reachable, the lowest surface above (the caller sees a step too tall).
// *pit is set when that surface is the floor of a death pit sector; a solid
// 3D floor over a pit (a bridge) is not a pit.
static fixed_t K_NavSurfaceAt(sector_t *sec, fixed_t x, fixed_t y, fixed_t refz, fixed_t maxstep, boolean *pit)
{
	fixed_t best = P_GetZAt(sec->f_slope, x, y, sec->floorheight);
	fixed_t lowestabove = INT32_MAX;
	boolean bestpit = K_NavIsPit(sec);
	ffloor_t *rover;

	if (best > refz + maxstep)
	{
		lowestabove = best;
		best = INT32_MIN;
	}

	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		fixed_t top;

		if (!K_NavSolidFOF(rover))
			continue;

		top = P_GetFFloorTopZAt(rover, x, y);

		if (top <= refz + maxstep)
		{
			if (top > best)
			{
				best = top;
				bestpit = false;
			}
		}
		else if (top < lowestabove)
			lowestabove = top;
	}

	if (best == INT32_MIN)
	{
		if (pit)
			*pit = false;
		return lowestabove;
	}

	if (pit)
		*pit = bestpit;
	return best;
}

// The ceiling over a kart standing at height z in this sector: the sector
// ceiling or the bottom of the lowest solid 3D floor above z.
static fixed_t K_NavCeilingAbove(sector_t *sec, fixed_t x, fixed_t y, fixed_t z)
{
	fixed_t ceil = P_GetZAt(sec->c_slope, x, y, sec->ceilingheight);
	ffloor_t *rover;

	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		fixed_t bottom;

		if (!K_NavSolidFOF(rover))
			continue;

		bottom = P_GetFFloorBottomZAt(rover, x, y);
		if (bottom > z && bottom < ceil)
			ceil = bottom;
	}

	return ceil;
}

static struct
{
	fixed_t x1, y1, x2, y2;
	fixed_t maxstep, height;
	boolean jump;    // crossing a pit is allowed (jump edge test)
	fixed_t curz;    // height of the surface the kart is on (or flying at)
	boolean inair;   // over a pit during a jump
	boolean blocked;
	boolean pit;     // blocked because the move enters a pit
} navtrace;

// Solid midtexture (fences, rails): same rule as P_LineOpening, Effect 4
// with a valid front midtexture. True if a kart in the opening between
// 'bottom' and 'top' can neither pass under it nor step over it.
static boolean K_NavMidtexBlocks(line_t *ld, fixed_t top, fixed_t bottom, fixed_t maxstep)
{
	side_t *side;
	INT32 texnum;
	fixed_t texheight, textop, texbottom;

	if (!(ld->flags & ML_EFFECT4) || ld->polyobj)
		return false;

	side = &sides[ld->sidenum[0]];
	texnum = R_GetTextureNum(side->midtexture);
	if (!texnum)
		return false;

	texheight = textures[texnum]->height << FRACBITS;

	if ((ld->flags & ML_EFFECT5) && !side->repeatcnt) // "infinite" repeat
	{
		texbottom = bottom + side->rowoffset;
		textop = top + side->rowoffset;
	}
	else if (!!(ld->flags & ML_DONTPEGBOTTOM) ^ !!(ld->flags & ML_EFFECT3))
	{
		texbottom = bottom + side->rowoffset;
		textop = texbottom + texheight*(side->repeatcnt+1);
	}
	else
	{
		textop = top + side->rowoffset;
		texbottom = textop - texheight*(side->repeatcnt+1);
	}

	return (texbottom - bottom < navtrace.height && textop - bottom > maxstep);
}

static boolean PTR_NavLine(intercept_t *in)
{
	line_t *ld;
	sector_t *from, *to;
	fixed_t x, y, fto, top, bottom;
	fixed_t maxstep;
	boolean topit;

	if (!in->isaline)
		return true;

	ld = in->d.line;

	if (!ld->backsector || (ld->flags & ML_IMPASSIBLE))
	{
		navtrace.blocked = true;
		return false;
	}

	if (P_PointOnLineSide(navtrace.x1, navtrace.y1, ld))
	{
		from = ld->backsector;
		to = ld->frontsector;
	}
	else
	{
		from = ld->frontsector;
		to = ld->backsector;
	}

	if (from == to)
		return true;

	x = navtrace.x1 + FixedMul(in->frac, navtrace.x2 - navtrace.x1);
	y = navtrace.y1 + FixedMul(in->frac, navtrace.y2 - navtrace.y1);

	// Step rules as in P_TryMove: section 1 = 13 doubles the step,
	// section 1 = 12 forbids stepping up at all.
	maxstep = navtrace.maxstep;
	if (GETSECSPECIAL(to->special, 1) == 13 || GETSECSPECIAL(from->special, 1) == 13)
		maxstep <<= 1;
	else if (GETSECSPECIAL(to->special, 1) == 12 || GETSECSPECIAL(from->special, 1) == 12)
		maxstep = 0;

	fto = K_NavSurfaceAt(to, x, y, navtrace.curz, maxstep, &topit);

	if (topit)
	{
		if (!navtrace.jump)
		{
			navtrace.blocked = navtrace.pit = true;
			return false;
		}
		// A fence along the pit edge stops the jump too. The kart crosses
		// the line at its take-off height (curz).
		if (K_NavMidtexBlocks(ld,
			min(K_NavCeilingAbove(from, x, y, navtrace.curz), K_NavCeilingAbove(to, x, y, navtrace.curz)),
			navtrace.curz, maxstep))
		{
			navtrace.blocked = true;
			return false;
		}
		navtrace.inair = true; // flying over the pit; curz stays the take-off height
		return true;
	}

	if (fto - navtrace.curz > maxstep)
	{
		navtrace.blocked = true;
		return false;
	}

	top = min(K_NavCeilingAbove(from, x, y, navtrace.curz), K_NavCeilingAbove(to, x, y, fto));
	bottom = navtrace.inair ? fto : max(navtrace.curz, fto);
	if (top - bottom < navtrace.height)
	{
		navtrace.blocked = true;
		return false;
	}

	if (K_NavMidtexBlocks(ld, top, bottom, maxstep))
	{
		navtrace.blocked = true;
		return false;
	}

	navtrace.curz = fto;
	navtrace.inair = false;
	return true;
}

static boolean K_NavTraceLine(fixed_t x1, fixed_t y1, fixed_t x2, fixed_t y2, boolean jump, fixed_t z1, boolean *pit, fixed_t *z2)
{
	navtrace.x1 = x1;
	navtrace.y1 = y1;
	navtrace.x2 = x2;
	navtrace.y2 = y2;
	navtrace.maxstep = FixedMul(MAXSTEPMOVE, mapobjectscale);
	navtrace.height = FixedMul(mobjinfo[MT_PLAYER].height, mapobjectscale);
	navtrace.jump = jump;
	navtrace.curz = z1;
	navtrace.inair = false;
	navtrace.blocked = navtrace.pit = false;

	P_PathTraverse(x1, y1, x2, y2, PT_ADDLINES, PTR_NavLine);

	if (pit)
		*pit = navtrace.pit;

	if (navtrace.blocked)
		return false;

	// Ending in mid-air over a pit means the jump falls short.
	if (navtrace.inair)
	{
		if (pit)
			*pit = true;
		return false;
	}

	// Follow slopes within the last sector.
	if (z2)
		*z2 = K_NavSurfaceAt(R_PointInSubsector(x2, y2)->sector, x2, y2, navtrace.curz, navtrace.maxstep, NULL);

	return true;
}

// Can a kart driving at height z1 go in a straight line from (x1,y1) to
// (x2,y2)? On success, *z2 (if given) is the height it ends up at. With jump
// set, pits may be crossed, landing no higher than z1 (+ a step).
//
// Two parallel traces, one on each side at the kart's radius, must both
// pass. That accounts for the kart's width and also covers a single trace
// slipping exactly through a vertex, where P_PathTraverse can miss both
// lines that meet there.
//
// 3D floors are handled as one drivable surface per point (see
// K_NavSurfaceAt); polyobjects are ignored (docs/RACING_BOT.md, Phase 2b).
static boolean K_NavTrace(fixed_t x1, fixed_t y1, fixed_t x2, fixed_t y2, boolean jump, fixed_t z1, boolean *pit, fixed_t *z2)
{
	fixed_t r = FixedMul(mobjinfo[MT_PLAYER].radius, mapobjectscale);
	angle_t a = R_PointToAngle2(x1, y1, x2, y2) + ANGLE_90;
	fixed_t ox = FixedMul(r, FINECOSINE(a >> ANGLETOFINESHIFT));
	fixed_t oy = FixedMul(r, FINESINE(a >> ANGLETOFINESHIFT));
	boolean pit2 = false;
	fixed_t za, zb;

	if (!K_NavTraceLine(x1 + ox, y1 + oy, x2 + ox, y2 + oy, jump, z1, pit, &za))
		return false;

	if (!K_NavTraceLine(x1 - ox, y1 - oy, x2 - ox, y2 - oy, jump, z1, &pit2, &zb))
	{
		if (pit)
			*pit = pit2;
		return false;
	}

	// The height reached at the centre line's end, from what the side
	// traces climbed to.
	if (z2)
		*z2 = K_NavSurfaceAt(R_PointInSubsector(x2, y2)->sector, x2, y2,
			max(za, zb), FixedMul(MAXSTEPMOVE, mapobjectscale), NULL);

	return true;
}

static boolean K_NavCanMove(fixed_t x1, fixed_t y1, fixed_t z1, fixed_t x2, fixed_t y2)
{
	return K_NavTrace(x1, y1, x2, y2, false, z1, NULL, NULL);
}

// ---------------------------------------------------------------------------
// Grid
// ---------------------------------------------------------------------------

static inline fixed_t K_NavCellX(INT32 cx) { return navorgx + cx*navcell + navcell/2; }
static inline fixed_t K_NavCellY(INT32 cy) { return navorgy + cy*navcell + navcell/2; }

static inline sector_t *K_NavCellSector(INT32 cx, INT32 cy)
{
	return R_PointInSubsector(K_NavCellX(cx), K_NavCellY(cy))->sector;
}

// Two surfaces in one cell are at least a kart's height apart, so heights
// within this tolerance are the same surface (they can differ a little when
// reached from different sides, on slopes).
#define NAV_LAYERTOL (FixedMul(MAXSTEPMOVE, mapobjectscale))

// The node of cell (cx,cy) for the surface at height z, or -1.
static INT32 K_NavFindLayer(INT32 cx, INT32 cy, fixed_t z)
{
	INT32 n = navindex[cy*navw + cx], best = -1;
	fixed_t bestdz = NAV_LAYERTOL + 1;

	for (; n >= 0; n = navnodes[n].nextlayer)
	{
		fixed_t dz = abs(navnodes[n].z - z);
		if (dz < bestdz)
		{
			bestdz = dz;
			best = n;
		}
	}

	return best;
}

// The node of cell (cx,cy) an object at height z is on or flying over: the
// highest surface not above it (plus a step), else the closest one.
static INT32 K_NavLayerUnder(INT32 cx, INT32 cy, fixed_t z)
{
	INT32 n = navindex[cy*navw + cx], under = -1, closest = -1;
	fixed_t step = NAV_LAYERTOL, closestdz = INT32_MAX;

	for (; n >= 0; n = navnodes[n].nextlayer)
	{
		fixed_t dz = abs(navnodes[n].z - z);

		if (navnodes[n].z <= z + step && (under < 0 || navnodes[n].z > navnodes[under].z))
			under = n;
		if (dz < closestdz)
		{
			closestdz = dz;
			closest = n;
		}
	}

	return (under >= 0) ? under : closest;
}

static INT32 K_NavNodeAt(fixed_t x, fixed_t y, fixed_t z)
{
	INT32 cx, cy;

	if (x < navorgx || y < navorgy)
		return -1;

	cx = (x - navorgx) / navcell;
	cy = (y - navorgy) / navcell;

	if (cx >= navw || cy >= navh)
		return -1;

	return K_NavLayerUnder(cx, cy, z);
}

static INT32 K_NavAddNode(INT32 cx, INT32 cy, fixed_t z, INT32 *maxnodes)
{
	INT32 n;

	if (numnavnodes >= *maxnodes)
	{
		*maxnodes *= 2;
		navnodes = Z_Realloc(navnodes, *maxnodes * sizeof (navnode_t), PU_STATIC, NULL);
	}

	n = numnavnodes++;
	navnodes[n].cx = (INT16)cx;
	navnodes[n].cy = (INT16)cy;
	navnodes[n].flags = 0;
	navnodes[n].pitdist = PIT_MARGIN;
	navnodes[n].walldist = WALL_MARGIN;
	navnodes[n].z = z;
	memset(navnodes[n].nbr, 0xFF, sizeof navnodes[n].nbr); // all -1

	// Add to the cell's layer list.
	navnodes[n].nextlayer = (navindex[cy*navw + cx] >= 0) ? navindex[cy*navw + cx] : -1;
	navindex[cy*navw + cx] = n;
	return n;
}

static void K_NavAddJump(INT32 from, INT32 to, UINT32 cost)
{
	if (numnavjumps >= maxnavjumps)
	{
		maxnavjumps = maxnavjumps ? maxnavjumps*2 : 256;
		navjumps = Z_Realloc(navjumps, maxnavjumps * sizeof (navjump_t), PU_STATIC, NULL);
	}

	navjumps[numnavjumps].from = from;
	navjumps[numnavjumps].to = to;
	navjumps[numnavjumps].cost = cost;
	numnavjumps++;
}

// How far a kart flies horizontally while falling `drop` map units, at a
// typical racing speed. Conservative on purpose: about 70% of a mid-stat
// kart's top speed (K_GetKartSpeed), launching flat (ramps would add air
// time). Floating point is fine here: it only shapes AI-side data.
static double K_NavJumpReach(fixed_t drop)
{
	double g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale));
	double v = FIXED_TO_FLOAT(FixedMul(30*FRACUNIT, mapobjectscale));
	double h = FIXED_TO_FLOAT(drop);

	if (h <= 0.0 || g <= 0.0)
		return 0.0;

	return v * sqrt(2.0 * h / g);
}

// From node u, direction d, where the neighbour is over a pit: look for the
// first solid cell straight across and add a jump edge to it if the kart can
// make it: no walls in between, and the gap short enough to clear at racing
// speed (K_NavJumpReach). An airborne kart still steps up onto a floor up to
// MAXSTEPMOVE above it (P_TryMove), so the landing may be up to a step above
// the take-off; that is what lets karts fly over small gaps on level road.
static void K_NavScanJump(INT32 u, INT32 d, INT32 *maxnodes)
{
	INT32 ucx = navnodes[u].cx, ucy = navnodes[u].cy, k;
	fixed_t ux = K_NavCellX(ucx), uy = K_NavCellY(ucy);
	fixed_t launchz = navnodes[u].z;
	fixed_t maxstep = FixedMul(MAXSTEPMOVE, mapobjectscale);

	for (k = 2; k <= NAV_MAXJUMP; k++)
	{
		INT32 lcx = ucx + k*navdx[d], lcy = ucy + k*navdy[d], l;

		if (lcx < 0 || lcy < 0 || lcx >= navw || lcy >= navh)
			return;

		sector_t *lsec = K_NavCellSector(lcx, lcy);
		fixed_t lx = K_NavCellX(lcx), ly = K_NavCellY(lcy), landz;
		boolean lpit;
		double gap;

		landz = K_NavSurfaceAt(lsec, lx, ly, launchz, maxstep, &lpit);
		if (lpit)
			continue;

		// Cell centres sit up to one cell away from the actual edges.
		gap = FIXED_TO_FLOAT(P_AproxDistance(lx - ux, ly - uy)) - FIXED_TO_FLOAT(navcell);
		if (gap > K_NavJumpReach(launchz - landz + maxstep))
			return;

		if (!K_NavTrace(ux, uy, lx, ly, true, launchz, NULL, NULL))
			return;

		if (navindex[lcy*navw + lcx] == -2)
			return; // landing on a solid object
		l = K_NavFindLayer(lcx, lcy, landz);
		if (l < 0)
			l = K_NavAddNode(lcx, lcy, landz, maxnodes);

		K_NavAddJump(u, l, (UINT32)k * ((d & 1) ? COST_DIAGONAL : COST_STRAIGHT) + COST_JUMP);
		return;
	}
}

// Solid scenery (trees, poles, ...) is not part of the map's lines, but karts
// bump into it. Mark every cell a kart touching such an object would overlap
// as blocked (-2), so routes go around. Objects that move or can be picked up
// or destroyed don't count; players and their items aren't solid scenery.
static void K_NavBlockSolidThings(void)
{
	thinker_t *th;
	fixed_t kr = FixedMul(mobjinfo[MT_PLAYER].radius, mapobjectscale);

	for (th = thinkercap.next; th != &thinkercap; th = th->next)
	{
		mobj_t *mo;
		INT32 x1, x2, y1, y2, cx, cy;
		fixed_t r;

		if (th->function.acp1 != (actionf_p1)P_MobjThinker)
			continue;

		mo = (mobj_t *)th;
		if (!(mo->flags & MF_SOLID) || mo->player
			|| (mo->flags & (MF_SPECIAL|MF_PUSHABLE|MF_SHOOTABLE|MF_NOCLIP)))
			continue;

		r = mo->radius + kr;
		x1 = (mo->x - r - navorgx) / navcell;
		x2 = (mo->x + r - navorgx) / navcell;
		y1 = (mo->y - r - navorgy) / navcell;
		y2 = (mo->y + r - navorgy) / navcell;

		for (cy = max(0, y1); cy <= min(navh - 1, y2); cy++)
		for (cx = max(0, x1); cx <= min(navw - 1, x2); cx++)
		{
			// Only cells whose centre is actually within reach.
			if (P_AproxDistance(K_NavCellX(cx) - mo->x, K_NavCellY(cy) - mo->y) <= r)
				navindex[cy*navw + cx] = -2;
		}
	}
}

// Flood fill from the player starts. Each kept cell records which of its
// eight moves are driveable; cells reached by a driveable move or a jump
// edge are kept.
static void K_NavFlood(void)
{
	INT32 maxnodes = 4096;
	INT32 head = 0, i, d;

	navnodes = Z_Malloc(maxnodes * sizeof (navnode_t), PU_STATIC, NULL);
	numnavnodes = 0;

	for (i = 0; i < numcoopstarts; i++)
	{
		fixed_t x, y;
		INT32 cx, cy;

		if (!playerstarts[i])
			continue;

		x = playerstarts[i]->x << FRACBITS;
		y = playerstarts[i]->y << FRACBITS;
		if (x < navorgx || y < navorgy)
			continue;

		cx = (x - navorgx) / navcell;
		cy = (y - navorgy) / navcell;
		if (cx >= navw || cy >= navh || navindex[cy*navw + cx] == -2)
			continue;

		{
			sector_t *sec = R_PointInSubsector(x, y)->sector;
			fixed_t z = P_GetZAt(sec->f_slope, x, y, sec->floorheight);
			if (K_NavFindLayer(cx, cy, z) < 0)
				K_NavAddNode(cx, cy, z, &maxnodes);
		}
	}

	// The node array doubles as the BFS queue.
	while (head < numnavnodes)
	{
		INT32 u = head++;
		INT32 ucx = navnodes[u].cx, ucy = navnodes[u].cy;
		fixed_t ux = K_NavCellX(ucx), uy = K_NavCellY(ucy);

		for (d = 0; d < 8; d++)
		{
			INT32 vcx = ucx + navdx[d], vcy = ucy + navdy[d];
			boolean pit;
			fixed_t vz;

			if (vcx < 0 || vcy < 0 || vcx >= navw || vcy >= navh)
				continue;

			if (navindex[vcy*navw + vcx] == -2) // solid object
			{
				navnodes[u].flags |= NAVF_WALL;
				continue;
			}

			if (!K_NavTrace(ux, uy, K_NavCellX(vcx), K_NavCellY(vcy), false, navnodes[u].z, &pit, &vz))
			{
				navnodes[u].flags |= NAVF_WALL;
				if (pit)
				{
					navnodes[u].flags |= NAVF_PITEDGE;
					K_NavScanJump(u, d, &maxnodes);
				}
				continue;
			}

			// Same surface already known in that cell, or a new layer.
			{
				INT32 v = K_NavFindLayer(vcx, vcy, vz);
				if (v < 0)
					v = K_NavAddNode(vcx, vcy, vz, &maxnodes);
				navnodes[u].nbr[d] = v;
			}
		}
	}
}

// Distance in cells from each node to the nearest node flagged 'seed', up to
// 'cap', by a breadth-first search over driveable moves. Stored in pitdist
// (pit edges) or walldist (walls, which include pit edges).
static void K_NavMargins(UINT8 seed, boolean pit, UINT8 cap)
{
	INT32 *queue = Z_Malloc(max(1, numnavnodes) * sizeof (INT32), PU_STATIC, NULL);
	INT32 head = 0, tail = 0, n, d;

#define MARGIN(i) (*(pit ? &navnodes[i].pitdist : &navnodes[i].walldist))

	for (n = 0; n < numnavnodes; n++)
	{
		if (navnodes[n].flags & seed)
		{
			MARGIN(n) = 0;
			queue[tail++] = n;
		}
	}

	while (head < tail)
	{
		INT32 u = queue[head++];

		if (MARGIN(u) + 1 >= cap)
			continue;

		for (d = 0; d < 8; d++)
		{
			INT32 v = navnodes[u].nbr[d];

			if (v >= 0 && MARGIN(v) > MARGIN(u) + 1)
			{
				MARGIN(v) = (UINT8)(MARGIN(u) + 1);
				queue[tail++] = v;
			}
		}
	}

#undef MARGIN

	Z_Free(queue);
}

// Index the jump edges by source and by destination node (CSR).
static void K_NavIndexJumps(void)
{
	INT32 n, j;

	jumpoutstart = Z_Calloc((numnavnodes + 1) * sizeof (INT32), PU_STATIC, NULL);
	jumpinstart = Z_Calloc((numnavnodes + 1) * sizeof (INT32), PU_STATIC, NULL);
	jumpout = Z_Malloc(max(1, numnavjumps) * sizeof (INT32), PU_STATIC, NULL);
	jumpin = Z_Malloc(max(1, numnavjumps) * sizeof (INT32), PU_STATIC, NULL);

	for (j = 0; j < numnavjumps; j++)
	{
		jumpoutstart[navjumps[j].from + 1]++;
		jumpinstart[navjumps[j].to + 1]++;
	}

	for (n = 0; n < numnavnodes; n++)
	{
		jumpoutstart[n + 1] += jumpoutstart[n];
		jumpinstart[n + 1] += jumpinstart[n];
	}

	{
		INT32 *outfill = Z_Malloc(numnavnodes * sizeof (INT32), PU_STATIC, NULL);
		INT32 *infill = Z_Malloc(numnavnodes * sizeof (INT32), PU_STATIC, NULL);

		memcpy(outfill, jumpoutstart, numnavnodes * sizeof (INT32));
		memcpy(infill, jumpinstart, numnavnodes * sizeof (INT32));

		for (j = 0; j < numnavjumps; j++)
		{
			jumpout[outfill[navjumps[j].from]++] = j;
			jumpin[infill[navjumps[j].to]++] = j;
		}

		Z_Free(outfill);
		Z_Free(infill);
	}
}

// ---------------------------------------------------------------------------
// Targets and distance fields
// ---------------------------------------------------------------------------

// Number of the starpost inside a sector, or 0. Same lookup as the
// engine's Starpost Activator (P_GetObjectTypeInSectorNum, p_spec.c).
static INT32 K_NavSectorStarpost(sector_t *sec)
{
	mobj_t *thing;

	for (thing = sec->thinglist; thing; thing = thing->snext)
	{
		if (thing->type == MT_STARPOST)
			return thing->health;
	}

	return 0;
}

static INT32 K_NavTargetIndex(INT32 num)
{
	INT32 i;

	for (i = 0; i < numnavtargets; i++)
	{
		if (navtargetnum[i] == num)
			return i;
	}

	return -1;
}

static void K_NavAddTargetNum(INT32 num)
{
	INT32 i, j;

	if (K_NavTargetIndex(num) >= 0 || numnavtargets >= MAXNAVTARGETS)
		return;

	// Keep checkpoints sorted ascending; the finish line (0) goes last.
	for (i = 0; i < numnavtargets; i++)
	{
		if (navtargetnum[i] == 0 || (num != 0 && navtargetnum[i] > num))
			break;
	}

	for (j = numnavtargets; j > i; j--)
		navtargetnum[j] = navtargetnum[j-1];

	navtargetnum[i] = num;
	numnavtargets++;
}

// Simple binary min-heap of (distance, node) for Dijkstra.
static UINT32 *heapd = NULL;
static INT32 *heapn = NULL;
static INT32 heapsize = 0, heapmax = 0;

static void K_HeapPush(UINT32 dist, INT32 node)
{
	INT32 i;

	if (heapsize >= heapmax)
	{
		heapmax = heapmax ? heapmax*2 : 4096;
		heapd = Z_Realloc(heapd, heapmax * sizeof (UINT32), PU_STATIC, NULL);
		heapn = Z_Realloc(heapn, heapmax * sizeof (INT32), PU_STATIC, NULL);
	}

	i = heapsize++;
	while (i > 0)
	{
		INT32 parent = (i - 1) / 2;
		if (heapd[parent] <= dist)
			break;
		heapd[i] = heapd[parent];
		heapn[i] = heapn[parent];
		i = parent;
	}
	heapd[i] = dist;
	heapn[i] = node;
}

static void K_HeapPop(UINT32 *dist, INT32 *node)
{
	UINT32 lastd;
	INT32 lastn, i = 0;

	*dist = heapd[0];
	*node = heapn[0];

	heapsize--;
	lastd = heapd[heapsize];
	lastn = heapn[heapsize];

	for (;;)
	{
		INT32 child = 2*i + 1;
		if (child >= heapsize)
			break;
		if (child + 1 < heapsize && heapd[child+1] < heapd[child])
			child++;
		if (heapd[child] >= lastd)
			break;
		heapd[i] = heapd[child];
		heapn[i] = heapn[child];
		i = child;
	}
	heapd[i] = lastd;
	heapn[i] = lastn;
}

static UINT32 K_NavEnterCost(INT32 node, INT32 dir)
{
	UINT32 cost = (dir & 1) ? COST_DIAGONAL : COST_STRAIGHT;

	if (navnodes[node].walldist < WALL_MARGIN)
		cost += costwall[navnodes[node].walldist];
	if (navnodes[node].pitdist < PIT_MARGIN)
		cost += costpit[navnodes[node].pitdist];

	return cost;
}

// Backwards Dijkstra: distance from every node to the nearest seeded node.
//
// Track direction comes from the gates (checkpoint and finish areas). The
// search may enter another gate but not pass through it: from a cell of a
// different gate it only spreads within that same gate. Every lap crosses
// the gates in order, so reaching a target "backwards" would mean crossing
// other gates; only forward routes remain.
//
// The gate just before the target in lap order (the finish line for the
// first checkpoint, the last checkpoint for the finish line) is let
// through: the bot has to drive through it on the way.
static void K_NavDijkstra(UINT32 *dist, INT32 targetgate, INT32 prevgate)
{
	while (heapsize > 0)
	{
		UINT32 du;
		INT32 u, e, j, ugate;
		boolean sealed;

		K_HeapPop(&du, &u);
		if (du > dist[u])
			continue; // stale entry

		ugate = navgate[u];
		sealed = (ugate >= 0 && ugate != targetgate && ugate != prevgate);

		for (e = 0; e < 8; e++)
		{
			INT32 vcx = navnodes[u].cx + navdx[e];
			INT32 vcy = navnodes[u].cy + navdy[e];
			INT32 v;
			UINT32 dv;

			if (vcx < 0 || vcy < 0 || vcx >= navw || vcy >= navh)
				continue;

			// Every layer of that cell whose move in direction (e + 4) & 7
			// leads to u.
			for (v = navindex[vcy*navw + vcx]; v >= 0; v = navnodes[v].nextlayer)
			{
				if (navnodes[v].nbr[(e + 4) & 7] != u)
					continue;

				// Inside another gate: don't leave it.
				if (sealed && navgate[v] != ugate)
					continue;

				dv = du + K_NavEnterCost(u, (e + 4) & 7);
				if (dv < dist[v])
				{
					dist[v] = dv;
					K_HeapPush(dv, v);
				}
			}
		}

		// Jumps landing on u.
		for (j = jumpinstart[u]; j < jumpinstart[u + 1]; j++)
		{
			navjump_t *jmp = &navjumps[jumpin[j]];
			INT32 v = jmp->from;
			UINT32 dv;

			if (sealed && navgate[v] != ugate)
				continue;

			dv = du + jmp->cost;
			if (dv < dist[v])
			{
				dist[v] = dv;
				K_HeapPush(dv, v);
			}
		}
	}
}

// The sector whose gate special applies to node n: the cell's sector when
// the node is on its floor, or the control sector of the solid 3D floor it
// is on. A bridge over a checkpoint area is not part of that checkpoint's
// gate for routing, even though the engine's Starpost Activator triggers
// anywhere in the sector (harmless there: that checkpoint is already
// passed). Otherwise the one-way gate rule would seal the bridge.
static sector_t *K_NavGateSector(INT32 n)
{
	fixed_t x = K_NavCellX(navnodes[n].cx), y = K_NavCellY(navnodes[n].cy);
	sector_t *sec = R_PointInSubsector(x, y)->sector;
	ffloor_t *rover;

	if (abs(P_GetZAt(sec->f_slope, x, y, sec->floorheight) - navnodes[n].z) <= NAV_LAYERTOL)
		return sec;

	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		if (K_NavSolidFOF(rover) && abs(P_GetFFloorTopZAt(rover, x, y) - navnodes[n].z) <= NAV_LAYERTOL)
			return rover->master->frontsector;
	}

	return NULL;
}

static void K_NavBuildFields(void)
{
	INT32 n, t;
	mobj_t *mo;
	thinker_t *th;

	// Which target (gate), if any, each node belongs to.
	navgate = Z_Malloc(numnavnodes * sizeof (INT32), PU_STATIC, NULL);

	numnavtargets = 0;
	for (n = 0; n < numnavnodes; n++)
	{
		sector_t *sec = K_NavGateSector(n);
		INT32 s4 = sec ? GETSECSPECIAL(sec->special, 4) : 0;

		navgate[n] = -1;

		if (s4 == 10)
			navgate[n] = 0;
		else if (s4 == 1)
		{
			INT32 num = K_NavSectorStarpost(sec);
			if (num > 0)
				navgate[n] = num;
		}

		if (navgate[n] >= 0)
			K_NavAddTargetNum(navgate[n]);
	}

	// Starposts without an activator sector: use the cell they stand in.
	for (th = thinkercap.next; th != &thinkercap; th = th->next)
	{
		if (th->function.acp1 != (actionf_p1)P_MobjThinker)
			continue;

		mo = (mobj_t *)th;
		if (mo->type != MT_STARPOST || mo->health <= 0)
			continue;

		if (K_NavTargetIndex(mo->health) < 0)
		{
			n = K_NavNodeAt(mo->x, mo->y, mo->z);
			if (n >= 0)
			{
				navgate[n] = mo->health;
				K_NavAddTargetNum(mo->health);
			}
		}
	}

	navdist = Z_Malloc((size_t)numnavtargets * numnavnodes * sizeof (UINT32), PU_STATIC, NULL);

	for (t = 0; t < numnavtargets; t++)
	{
		UINT32 *dist = navdist + (size_t)t * numnavnodes;

		heapsize = 0;
		for (n = 0; n < numnavnodes; n++)
		{
			if (navgate[n] == navtargetnum[t])
			{
				dist[n] = 0;
				K_HeapPush(0, n);
			}
			else
				dist[n] = NAV_INF;
		}

		// Targets are sorted by checkpoint number with the finish line last,
		// so the previous gate in lap order is the previous index (wrapping).
		K_NavDijkstra(dist, navtargetnum[t], navtargetnum[(t + numnavtargets - 1) % numnavtargets]);
	}
}

// ---------------------------------------------------------------------------
// Build / reset
// ---------------------------------------------------------------------------

#define NAVFREE(p) do { if (p) Z_Free(p); p = NULL; } while (0)

void K_BotNavReset(void)
{
	NAVFREE(navindex);
	NAVFREE(navnodes);
	NAVFREE(navjumps);
	NAVFREE(jumpoutstart);
	NAVFREE(jumpout);
	NAVFREE(jumpinstart);
	NAVFREE(jumpin);
	NAVFREE(navdist);
	NAVFREE(navgate);
	NAVFREE(heapd);
	NAVFREE(heapn);

	heapsize = heapmax = 0;
	numnavnodes = numnavtargets = 0;
	numnavjumps = maxnavjumps = 0;
	navbuilt = navfailed = false;
	memset(navchoice, 0xFF, sizeof navchoice); // target = -1: none chosen
}

static void K_BotNavPrintSummary(void)
{
	char buf[1024];
	size_t len = 0;
	INT32 t, n;

	// Per target: checkpoint number (F = finish), target cells, cells with a
	// route to it.
	buf[0] = '\0';
	for (t = 0; t < numnavtargets && len < sizeof buf - 32; t++)
	{
		UINT32 *dist = navdist + (size_t)t * numnavnodes;
		INT32 zero = 0, reach = 0;

		for (n = 0; n < numnavnodes; n++)
		{
			if (dist[n] == 0) zero++;
			if (dist[n] != NAV_INF) reach++;
		}

		if (navtargetnum[t])
			len += snprintf(buf + len, sizeof buf - len, " %d:%d/%d", navtargetnum[t], zero, reach);
		else
			len += snprintf(buf + len, sizeof buf - len, " F:%d/%d", zero, reach);
	}

	CONS_Printf("Bot navigation targets (cells/routed):%s\n", buf);
}

static void K_BotNavBuild(void)
{
	precise_t start = I_GetPreciseTime();
	UINT64 precision = I_GetPrecisePrecision();
	INT32 i;

	K_BotNavReset();

	// Cover the blockmap's area (MAPBLOCKUNITS map units per block).
	navcell = max(32*FRACUNIT, FixedMul(64*FRACUNIT, mapobjectscale));
	navorgx = bmaporgx;
	navorgy = bmaporgy;
	navw = (INT32)(((INT64)bmapwidth * (MAPBLOCKUNITS*FRACUNIT)) / navcell) + 1;
	navh = (INT32)(((INT64)bmapheight * (MAPBLOCKUNITS*FRACUNIT)) / navcell) + 1;

	navindex = Z_Malloc((size_t)navw * navh * sizeof (INT32), PU_STATIC, NULL);
	for (i = 0; i < navw * navh; i++)
		navindex[i] = -1;

	K_NavBlockSolidThings();
	K_NavFlood();
	K_NavMargins(NAVF_PITEDGE, true, PIT_MARGIN);
	K_NavMargins(NAVF_WALL, false, WALL_MARGIN);
	K_NavIndexJumps();

	if (numnavnodes > 0)
		K_NavBuildFields();

	navbuilt = true;
	navfailed = (numnavnodes == 0 || numnavtargets == 0);

	CONS_Printf("Bot navigation: %d cells (%dx%d grid, %d units), %d jumps, %d targets, %.1f ms%s\n",
		numnavnodes, navw, navh, navcell >> FRACBITS, numnavjumps, numnavtargets,
		(double)(I_GetPreciseTime() - start) * 1000.0 / (double)precision,
		navfailed ? " (no route)" : "");

	if (!navfailed)
		K_BotNavPrintSummary();
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

// Would the game accept this target for this player right now? Mirrors the
// lap rules (docs/RACING_BOT.md §5.2.1):
// - a starpost counts if its number is above the player's current one and
//   below current + numstarposts/2 (anti-skip, p_inter.c, circuit maps);
// - the finish line counts once starpostnum >= numstarposts - numstarposts/2
//   (p_spec.c).
static boolean K_NavTargetAllowed(player_t *player, INT32 t)
{
	INT32 num = navtargetnum[t];

	if (num == 0)
		return (player->starpostnum >= numstarposts - (numstarposts/2));

	if (num <= player->starpostnum)
		return false;

	if (circuitmap && num >= (numstarposts/2) + player->starpostnum)
		return false;

	return true;
}

// The target to drive to: the lowest-numbered checkpoint the game would
// accept that has a route from the player's cell, else the finish line.
// Map makers number checkpoints in track order (the anti-skip rule relies on
// it), so this follows the track; numbers with no route are skipped.
// (Picking "the closest allowed target" instead sent bots after shortcuts.)
static INT32 K_NavPlayerTarget(player_t *player, INT32 node)
{
	INT32 t, lowest = -1;

	for (t = 0; t < numnavtargets; t++)
	{
		if (!K_NavTargetAllowed(player, t))
			continue;

		if (lowest < 0)
			lowest = t;

		// Targets are sorted ascending with the finish line last.
		if (node >= 0 && navdist[(size_t)t * numnavnodes + node] != NAV_INF)
			return t;
	}

	// Off the grid or no route to any: fall back to the lowest allowed one.
	return lowest;
}

// Follow field t downhill from node n for up to NAV_LOOKAHEAD steps.
// A step can be a jump edge; the chain stops right after one, and *jumped
// tells at which index (or -1).
static INT32 K_NavChain(INT32 n, INT32 t, INT32 *chain, INT32 *jumped)
{
	UINT32 *dist = navdist + (size_t)t * numnavnodes;
	INT32 len = 0;

	*jumped = -1;

	while (len < NAV_LOOKAHEAD)
	{
		INT32 d, j, best = -1;
		UINT32 bestd = dist[n];
		boolean bestjump = false;

		for (d = 0; d < 8; d++)
		{
			INT32 v = navnodes[n].nbr[d];

			if (v >= 0 && dist[v] < bestd)
			{
				bestd = dist[v];
				best = v;
				bestjump = false;
			}
		}

		for (j = jumpoutstart[n]; j < jumpoutstart[n + 1]; j++)
		{
			INT32 v = navjumps[jumpout[j]].to;
			if (dist[v] < bestd)
			{
				bestd = dist[v];
				best = v;
				bestjump = true;
			}
		}

		if (best < 0)
			break;

		chain[len++] = best;
		n = best;

		if (bestjump)
		{
			*jumped = len - 1;
			break;
		}
	}

	return len;
}

static INT32 dbg_n, dbg_t, dbg_len, dbg_jumped; // last query, for botdebug

static boolean K_BotNavGetTargetInternal(player_t *player, fixed_t *tx, fixed_t *ty);

boolean K_BotNavGetTarget(player_t *player, fixed_t *tx, fixed_t *ty)
{
	boolean ok;

	dbg_n = dbg_t = dbg_len = dbg_jumped = -1;
	ok = K_BotNavGetTargetInternal(player, tx, ty);

	if (cv_botdebug.value >= 2 && player->mo && leveltime % TICRATE == 0)
	{
		UINT32 d = (dbg_n >= 0 && dbg_t >= 0) ? navdist[(size_t)dbg_t * numnavnodes + dbg_n] : NAV_INF;
		CONS_Printf("bot %d @%d,%d sp=%d lap=%d node=%d target=%d dist=%u chain=%d jump=%d -> %s %d,%d\n",
			(INT32)(player - players), player->mo->x >> FRACBITS, player->mo->y >> FRACBITS,
			player->starpostnum, player->laps, dbg_n,
			dbg_t >= 0 ? navtargetnum[dbg_t] : -1, d, dbg_len, dbg_jumped,
			ok ? "steer" : "none", ok ? *tx >> FRACBITS : 0, ok ? *ty >> FRACBITS : 0);

		// Walk the whole route and list its jumps.
		if (dbg_n >= 0 && dbg_t >= 0 && d != NAV_INF)
		{
			INT32 cur = dbg_n, steps = 0, jumps = 0;
			UINT32 *dist = navdist + (size_t)dbg_t * numnavnodes;

			while (dist[cur] > 0 && steps++ < 2000 && jumps < 3)
			{
				INT32 chain[NAV_LOOKAHEAD], jumped, len, k;
				len = K_NavChain(cur, dbg_t, chain, &jumped);
				if (len == 0)
					break;
				for (k = 0; k < len; k++)
				{
					if (k == jumped)
					{
						INT32 from = (k == 0) ? cur : chain[k-1];
						CONS_Printf("   jump %d,%d -> %d,%d\n",
							K_NavCellX(navnodes[from].cx) >> FRACBITS, K_NavCellY(navnodes[from].cy) >> FRACBITS,
							K_NavCellX(navnodes[chain[k]].cx) >> FRACBITS, K_NavCellY(navnodes[chain[k]].cy) >> FRACBITS);
						jumps++;
					}
				}
				cur = chain[len-1];
			}
		}
	}

	return ok;
}

UINT32 K_BotNavProgress(player_t *player, INT32 *target, INT32 *node)
{
	INT32 n = -1, t = -1;
	UINT32 d = NAV_INF;

	if (navbuilt && !navfailed && player->mo)
	{
		t = navchoice[player - players].target;
		if (t >= numnavtargets)
			t = -1;
		n = K_NavNodeAt(player->mo->x, player->mo->y, player->mo->z);
		if (n >= 0 && t >= 0)
			d = navdist[(size_t)t * numnavnodes + n];
	}

	if (target)
		*target = (t >= 0) ? navtargetnum[t] : -1;
	if (node)
		*node = n;
	return d;
}

static boolean K_BotNavGetTargetInternal(player_t *player, fixed_t *tx, fixed_t *ty)
{
	INT32 n, t, len, i, jumped;
	INT32 chain[NAV_LOOKAHEAD];
	UINT32 *dist;
	mobj_t *mo = player->mo;

	if (!mo)
		return false;

	if (!navbuilt)
		K_BotNavBuild();

	if (navfailed)
		return false;

	n = K_NavNodeAt(mo->x, mo->y, mo->z);

	{
		INT32 pnum = (INT32)(player - players);

		t = navchoice[pnum].target;
		if (t < 0 || t >= numnavtargets
			|| navchoice[pnum].starpostnum != player->starpostnum
			|| navchoice[pnum].laps != player->laps
			|| !K_NavTargetAllowed(player, t))
		{
			t = K_NavPlayerTarget(player, n);
			navchoice[pnum].target = t;
			navchoice[pnum].starpostnum = player->starpostnum;
			navchoice[pnum].laps = player->laps;
		}
	}

	if (t < 0)
		return false;

	dist = navdist + (size_t)t * numnavnodes;
	dbg_n = n;
	dbg_t = t;

	// Off the grid (mid-jump, on a 3D floor...) or cut off from the target:
	// head for the closest nearby cell that has a route.
	if (n < 0 || dist[n] == NAV_INF)
	{
		INT32 r, cx = (mo->x - navorgx) / navcell, cy = (mo->y - navorgy) / navcell;
		INT32 best = -1;
		fixed_t bestdist = INT32_MAX;

		for (r = 1; r <= NAV_SEARCH && best < 0; r++)
		{
			INT32 x, y;
			for (y = cy - r; y <= cy + r; y++)
			for (x = cx - r; x <= cx + r; x++)
			{
				INT32 v;
				fixed_t dd;

				if (x < 0 || y < 0 || x >= navw || y >= navh)
					continue;
				for (v = navindex[y*navw + x]; v >= 0; v = navnodes[v].nextlayer)
				{
					if (dist[v] == NAV_INF)
						continue;
					dd = P_AproxDistance(K_NavCellX(x) - mo->x, K_NavCellY(y) - mo->y)
						+ abs(navnodes[v].z - mo->z);
					if (dd < bestdist)
					{
						bestdist = dd;
						best = v;
					}
				}
			}
		}

		if (best < 0)
			return false;

		*tx = K_NavCellX(navnodes[best].cx);
		*ty = K_NavCellY(navnodes[best].cy);
		return true;
	}

	// Already inside the target area: look ahead along the following target
	// instead, so the bot keeps driving through it.
	if (dist[n] == 0)
	{
		INT32 next = (t + 1 < numnavtargets) ? t + 1 : 0;
		if (navdist[(size_t)next * numnavnodes + n] != NAV_INF)
			t = next;
	}

	len = K_NavChain(n, t, chain, &jumped);
	dbg_t = t;
	dbg_len = len;
	dbg_jumped = jumped;
	if (len == 0)
	{
		*tx = K_NavCellX(navnodes[n].cx);
		*ty = K_NavCellY(navnodes[n].cy);
		return true;
	}

	// Next step is a jump: aim straight at the landing.
	if (jumped == 0)
	{
		*tx = K_NavCellX(navnodes[chain[0]].cx);
		*ty = K_NavCellY(navnodes[chain[0]].cy);
		return true;
	}

	// A jump further on: if the bot can already make it from where it is,
	// aim at the landing now, to line up with the jump at full speed.
	// Otherwise only look as far as the take-off cell.
	if (jumped > 0)
	{
		fixed_t lx = K_NavCellX(navnodes[chain[jumped]].cx), ly = K_NavCellY(navnodes[chain[jumped]].cy);

		if (K_NavTrace(mo->x, mo->y, lx, ly, true, mo->z, NULL, NULL))
		{
			*tx = lx;
			*ty = ly;
			return true;
		}

		len = jumped;
	}

	// Steer at the farthest point down the route the kart can reach in a
	// straight line.
	for (i = len - 1; i > 0; i--)
	{
		if (K_NavCanMove(mo->x, mo->y, mo->z, K_NavCellX(navnodes[chain[i]].cx), K_NavCellY(navnodes[chain[i]].cy)))
			break;
	}

	*tx = K_NavCellX(navnodes[chain[i]].cx);
	*ty = K_NavCellY(navnodes[chain[i]].cy);
	return true;
}

// ---------------------------------------------------------------------------
// Developer dump
// ---------------------------------------------------------------------------

// Text format, one record per line:
//   grid <w> <h> <orgx> <orgy> <cell>          (map units)
//   targets <n> <num0> <num1> ...               (checkpoint numbers, 0 = finish)
//   blocked <cx> <cy>                           (cell blocked by a solid object)
//   node <id> <cx> <cy> <z> <flags> <out> <gate> <dist0> <dist1> ...
//                                               (out: bit d = a move in direction d;
//                                                several nodes per cell = layers;
//                                                dist: -1 = no route)
//   jump <fromid> <toid> <cost>
void K_BotNavDump(const char *path)
{
	FILE *f;
	INT32 i, t;

	if (!navbuilt)
		K_BotNavBuild();

	if (navfailed)
	{
		CONS_Printf("botnavdump: no navigation data for this map\n");
		return;
	}

	f = fopen(path, "w");
	if (!f)
	{
		CONS_Alert(CONS_ERROR, "botnavdump: can't write %s\n", path);
		return;
	}

	fprintf(f, "grid %d %d %d %d %d\n", navw, navh, navorgx >> FRACBITS, navorgy >> FRACBITS, navcell >> FRACBITS);
	fprintf(f, "targets %d", numnavtargets);
	for (t = 0; t < numnavtargets; t++)
		fprintf(f, " %d", navtargetnum[t]);
	fprintf(f, "\n");

	for (i = 0; i < navw*navh; i++)
		if (navindex[i] == -2)
			fprintf(f, "blocked %d %d\n", i % navw, i / navw);

	for (i = 0; i < numnavnodes; i++)
	{
		INT32 d, out = 0;
		for (d = 0; d < 8; d++)
			if (navnodes[i].nbr[d] >= 0)
				out |= 1 << d;
		fprintf(f, "node %d %d %d %d %d %d %d", i, navnodes[i].cx, navnodes[i].cy,
			navnodes[i].z >> FRACBITS, navnodes[i].flags, out, navgate[i]);
		for (t = 0; t < numnavtargets; t++)
		{
			UINT32 d = navdist[(size_t)t * numnavnodes + i];
			fprintf(f, " %d", d == NAV_INF ? -1 : (INT32)d);
		}
		fprintf(f, "\n");
	}

	for (i = 0; i < numnavjumps; i++)
		fprintf(f, "jump %d %d %u\n", navjumps[i].from, navjumps[i].to, navjumps[i].cost);

	fclose(f);
	CONS_Printf("botnavdump: wrote %s (%d cells, %d jumps)\n", path, numnavnodes, numnavjumps);
}
