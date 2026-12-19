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
/// pit. Offroad cells cost more to enter, so routes stay on the road where
/// they can; other terrain is ignored for now.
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
#include "k_botline.h"

#define NAV_INF       UINT32_MAX
#define NAV_LOOKAHEAD 10 // cells followed downhill when picking a steer point
#define NAV_SEARCH    3  // ring radius searched when the bot is off the grid
#define NAV_TRACEEXT  (FRACUNIT/2) // side traces extend this share of the kart's radius past both ends
#define NAV_MAXJUMP   96 // longest jump scanned across a pit, in cells
// Launch speeds assumed for jumps, in units/tic (scaled by mapobjectscale):
// about 70% of a middle-stats kart's top speed, and about 80% of it with a
// sneaker's +50% (K_GetSneakerBoostSpeed at normal game speed).
#define NAV_JUMPSPEED      30
#define NAV_BOOSTJUMPSPEED 52
#define NAV_BOOSTBACK      8    // cells before a take-off searched for a boost panel
#define NAV_CLIMBSAFETY    0.9  // share of a ramp arc's height a landing may use
#define NAV_MAXARC         128  // longest spring or kicker flight scanned, in cells
#define NAV_KICKRISE       8    // rise over the last cell that makes a kicker (units)

#define NAVF_WALL    1 // a move out of this cell is blocked (wall, ledge or pit)
#define NAVF_PITEDGE 2 // a move out of this cell would enter a death pit
#define NAVF_OFFROAD 4 // the surface is offroad (section 1 = 2, 3, 4)
#define NAVF_OFFCOURSE 16 // outside what the course minimap draws (also flagged NAVF_OFFROAD)
#define NAVF_LAUNCHRISK 8 // a fast kart leaving this crest comes down in a pit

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
// Extra cost to enter an offroad cell (Phase 2c, owner 2026-12-17: offroad is
// the edge of the track). Routes still cross offroad where there is no other
// way, but don't take it as a shortcut.
#define COST_OFFROAD  80
#define COST_OFFCOURSE 220 // extra cost to enter a cell outside the minimap's course (on top of COST_OFFROAD)
#define COST_LAUNCHRISK 200 // extra cost to enter a NAVF_LAUNCHRISK crest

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

// ---------------------------------------------------------------------------
// Course minimap (MAPxxR): the map author draws the course there, so it is a
// guide to where the track is, and above all where it is not: fenced parks,
// scenery and shortcuts the geometry alone lets a kart reach (MAP03's park
// behind an iron fence and a closed gate that is no line in the map).
// It is a 100x100 picture, about 250 units a pixel on a big map, so it is
// used as a soft mask, never as geometry: cells outside it cost a lot and
// are the edge of the racing line's corridor, but are not forbidden (a hard
// mask cut MAP02's and MAP48's jumps, whose landings sit at the picture's
// edge). Without a picture, nothing is masked.
// ---------------------------------------------------------------------------

static UINT8 *navmm = NULL;
static INT32 navmmw, navmmh;

static void K_NavMinimapFree(void)
{
	if (navmm)
		Z_Free(navmm);
	navmm = NULL;
}

static void K_NavMinimapBuild(void)
{
	patch_t *pic = minimapinfo.minimap_pic;
	INT32 x, y;

	K_NavMinimapFree();

	if (!cv_botminimap.value || !pic || pic->width <= 0 || pic->height <= 0 || !pic->columns || !minimapinfo.zoom)
		return;

	navmmw = pic->width;
	navmmh = pic->height;
	navmm = Z_Calloc((size_t)navmmw * navmmh, PU_STATIC, NULL);

	for (x = 0; x < navmmw; x++)
	{
		const column_t *col = (const column_t *)((const UINT8 *)pic->columns + pic->columnofs[x]);

		while (col->topdelta != 0xff)
		{
			for (y = 0; y < col->length; y++)
				if (col->topdelta + y < navmmh)
					navmm[(size_t)(col->topdelta + y) * navmmw + x] = 1;
			col = (const column_t *)((const UINT8 *)col + col->length + 4);
		}
	}
}

// Is this map point on what the minimap draws? (true when there is no mask)
static boolean K_NavMinimapOK(fixed_t x, fixed_t y)
{
	double u, v;
	INT32 iu, iv;

	if (!navmm)
		return true;

	// The HUD's own transform (K_drawKartMinimapIcon), without encore's mirror.
	u = navmmw / 2.0 + ((double)(x >> FRACBITS) * minimapinfo.zoom - minimapinfo.offs_x) / FRACUNIT;
	v = navmmh / 2.0 - ((double)(y >> FRACBITS) * minimapinfo.zoom - minimapinfo.offs_y) / FRACUNIT;
	iu = (INT32)(u < 0.0 ? -1 : u);
	iv = (INT32)(v < 0.0 ? -1 : v);

	if (iu < 0 || iv < 0 || iu >= navmmw || iv >= navmmh)
		return false;
	return navmm[(size_t)iv * navmmw + iu] != 0;
}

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
	boolean blocked = false;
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

		// A solid block the kart's body runs into and can't step onto is a
		// wall, whatever lies below it (MAP48's divider, 0 to 32 high over
		// a pit: from height 8 the floor below looked like a pit to jump).
		if (top > refz + maxstep && P_GetFFloorBottomZAt(rover, x, y)
			< refz + FixedMul(mobjinfo[MT_PLAYER].height, mapobjectscale))
		{
			blocked = true;
			if (top < lowestabove)
				lowestabove = top;
			continue;
		}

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

	if (best == INT32_MIN || blocked)
	{
		if (pit)
			*pit = false;
		return lowestabove;
	}

	// A surface inside a non-solid 3D floor whose control sector is a death
	// pit (MAP02's deadly water: special 7 on the water's control sector) is
	// a pit too: a kart there is inside the hazard.
	if (!bestpit)
	{
		for (rover = sec->ffloors; rover; rover = rover->next)
		{
			if (!(rover->flags & FF_EXISTS) || K_NavSolidFOF(rover)
				|| !K_NavIsPit(rover->master->frontsector))
				continue;

			if (best < P_GetFFloorTopZAt(rover, x, y) && best >= P_GetFFloorBottomZAt(rover, x, y) - FRACUNIT)
			{
				bestpit = true;
				break;
			}
		}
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
		// A 3D floor whose bottom is right at z is solid from z up: no room
		// at all (MAP02's scenery sector 92 is filled by one, floor to
		// ceiling, and was taken for a plateau the routes ran across).
		// Unless its top is at z too: that is the floor being driven on, a
		// 3D floor with no thickness (MAP48's road).
		if (bottom >= z && P_GetFFloorTopZAt(rover, x, y) > z && bottom < ceil)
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
// with a valid front midtexture. True if a kart standing at 'bottom' (its
// z) can neither pass under it nor step over it. As in the engine, the
// texture is placed against the opening between the two *sectors'* floors
// and ceilings (not 3D floors, not the kart): a kart on a bridge 600 units
// above the sector floor is not touched by a fence texture that hangs on the
// floor. (Placing it at the kart's height made MAP01's bridge look cut by
// walls along every sector border, which pinned the racing line.)
static boolean K_NavMidtexBlocks(line_t *ld, fixed_t x, fixed_t y, fixed_t bottom, fixed_t maxstep)
{
	side_t *side;
	INT32 texnum;
	fixed_t texheight, textop, texbottom, openbottom, opentop, f1, f2, c1, c2;
	sector_t *fs = ld->frontsector, *bs = ld->backsector;

	if (!(ld->flags & ML_EFFECT4) || ld->polyobj || !bs)
		return false;

	side = &sides[ld->sidenum[0]];
	texnum = R_GetTextureNum(side->midtexture);
	if (!texnum)
		return false;

	texheight = textures[texnum]->height << FRACBITS;

	f1 = P_GetZAt(fs->f_slope, x, y, fs->floorheight);
	f2 = P_GetZAt(bs->f_slope, x, y, bs->floorheight);
	c1 = P_GetZAt(fs->c_slope, x, y, fs->ceilingheight);
	c2 = P_GetZAt(bs->c_slope, x, y, bs->ceilingheight);
	openbottom = max(f1, f2);
	opentop = min(c1, c2);

	if ((ld->flags & ML_EFFECT5) && !side->repeatcnt) // "infinite" repeat
	{
		texbottom = openbottom + side->rowoffset;
		textop = opentop + side->rowoffset;
	}
	else if (!!(ld->flags & ML_DONTPEGBOTTOM) ^ !!(ld->flags & ML_EFFECT3))
	{
		texbottom = openbottom + side->rowoffset;
		textop = texbottom + texheight*(side->repeatcnt+1);
	}
	else
	{
		textop = opentop + side->rowoffset;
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

	// Keep a margin below the step limit: heights are taken at cell
	// centres, and on a slope the kart reaches an edge lower than the
	// centre. MAP48's divider (32 high) was a step of exactly 24 from a ramp
	// cell at height 8, so routes (and jumps, which step up the same way)
	// hopped over it where karts arrive at road level and cannot.
	maxstep -= maxstep/4;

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
		if (K_NavMidtexBlocks(ld, x, y, navtrace.curz, maxstep))
		{
			navtrace.blocked = true;
			return false;
		}
		// Room to fly through: a 3D floor overhead (MAP48's ramp down from
		// the overpass, above a pit) is a wall to a kart flying lower.
		if (min(K_NavCeilingAbove(from, x, y, navtrace.curz), K_NavCeilingAbove(to, x, y, navtrace.curz))
			- navtrace.curz < navtrace.height)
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

	if (K_NavMidtexBlocks(ld, x, y, bottom, maxstep))
	{
		navtrace.blocked = true;
		return false;
	}

	navtrace.curz = fto;
	navtrace.inair = false;
	return true;
}

// True when 'z' is the top of a solid 3D floor at (x,y): what K_NavSurfaceAt
// answers when a solid block taller than a step is in the way (as opposed to
// a floor or slope that is simply high).
static boolean K_NavIsFOFTop(sector_t *sec, fixed_t x, fixed_t y, fixed_t z)
{
	ffloor_t *rover;

	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		if (K_NavSolidFOF(rover) && P_GetFFloorTopZAt(rover, x, y) == z)
			return true;
	}
	return false;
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

	// Follow slopes within the last sector. K_NavSurfaceAt answers with the
	// height of what blocks the way when the end point is against a solid
	// block taller than a step (MAP05: a pillar's top, 349 units above the
	// ramp beside it, was taken as the next cell of the route and the line).
	if (z2)
	{
		fixed_t zend = K_NavSurfaceAt(R_PointInSubsector(x2, y2)->sector, x2, y2, navtrace.curz, navtrace.maxstep, NULL);

		if (zend > navtrace.curz + navtrace.maxstep
			&& K_NavIsFOFTop(R_PointInSubsector(x2, y2)->sector, x2, y2, zend))
		{
			if (pit)
				*pit = false;
			return false;
		}
		*z2 = zend;
	}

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

	// The side traces run a little past both ends (NAV_TRACEEXT of the
	// kart's radius): a wall crossing the move at a shallow angle (MAP03:
	// 15 degrees) can cross the strip between the two traces beyond the end
	// of one and before the start of the other, so neither sees it, though
	// it passes through the kart.
	fixed_t ex = FixedMul(FINECOSINE(R_PointToAngle2(x1, y1, x2, y2) >> ANGLETOFINESHIFT), FixedMul(r, NAV_TRACEEXT));
	fixed_t ey = FixedMul(FINESINE(R_PointToAngle2(x1, y1, x2, y2) >> ANGLETOFINESHIFT), FixedMul(r, NAV_TRACEEXT));

	if (!K_NavTraceLine(x1 + ox - ex, y1 + oy - ey, x2 + ox + ex, y2 + oy + ey, jump, z1, pit, &za))
		return false;

	if (!K_NavTraceLine(x1 - ox - ex, y1 - oy - ey, x2 - ox + ex, y2 - oy + ey, jump, z1, &pit2, &zb))
	{
		if (pit)
			*pit = pit2;
		return false;
	}

	// The height reached at the centre line's end, from what the side
	// traces climbed to.
	if (z2)
	{
		boolean endpit = false;
		fixed_t zend = K_NavSurfaceAt(R_PointInSubsector(x2, y2)->sector, x2, y2,
			max(za, zb), FixedMul(MAXSTEPMOVE, mapobjectscale), &endpit);

		if (zend > max(za, zb) + FixedMul(MAXSTEPMOVE, mapobjectscale)
			&& K_NavIsFOFTop(R_PointInSubsector(x2, y2)->sector, x2, y2, zend)) // a solid block, not a surface
			return false;

		// The two side traces can both miss a line that crosses the move
		// between them at a shallow angle (MAP03: a cliff down into a
		// pit ran almost along the move, 12:1). So also judge the end
		// point itself: ending in a death pit is a pit, whatever the
		// traces saw. (Not the step height: ramps legitimately rise more
		// than a step per cell.)
		if (!jump && endpit)
		{
			if (pit)
				*pit = true;
			return false;
		}
		*z2 = zend;
	}

	return true;
}

static boolean K_NavCanMove(fixed_t x1, fixed_t y1, fixed_t z1, fixed_t x2, fixed_t y2)
{
	return K_NavTrace(x1, y1, x2, y2, false, z1, NULL, NULL);
}

// ---------------------------------------------------------------------------
// Grid
// ---------------------------------------------------------------------------

// Grid arithmetic in 64 bits: map coordinates are 16.16 fixed point, so a
// distance of more than 32767 units from the grid's origin overflows 32
// bits. MAP02 is 38080 units wide; its east end mapped to the wrong cells.
static inline fixed_t K_NavCellX(INT32 cx) { return (fixed_t)(navorgx + (INT64)cx*navcell + navcell/2); }
static inline fixed_t K_NavCellY(INT32 cy) { return (fixed_t)(navorgy + (INT64)cy*navcell + navcell/2); }
static inline INT32 K_NavCellIndex(fixed_t v, fixed_t org) { return (INT32)(((INT64)v - org) / navcell); }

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

	cx = K_NavCellIndex(x, navorgx);
	cy = K_NavCellIndex(y, navorgy);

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

// How far a kart flies horizontally before coming down `drop` map units
// below where it left the ground (negative: above), launched at speed v
// (units/tic) at an angle whose sine is sina (a ramp; 0 = flat). Gravity
// pulls 'gravity' units/tic^2. A slope launch keeps the speed and tilts it
// along the slope (P_SlopeLaunch). Returns 0 if the arc never gets that
// high. Floating point is fine here: it only shapes AI-side data.
static double K_NavJumpReach(fixed_t drop, double v, double sina)
{
	double g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale));
	double h = FIXED_TO_FLOAT(drop);
	double vz = v * sina, vh = v * sqrt(1.0 - sina * sina);
	double disc = vz * vz + 2.0 * g * h;

	if (g <= 0.0 || disc < 0.0)
		return 0.0;

	return vh * (vz + sqrt(disc)) / g;
}

// Is a boost panel (sneaker panel, section 4 = 6; speed pads, section 3 =
// 5 or 6) under node n?
static sector_t *K_NavSurfaceSector(INT32 n);
static boolean K_NavIsBoost(INT32 n)
{
	sector_t *sec = K_NavSurfaceSector(n);
	INT32 s3, s4;

	if (!sec)
		return false;
	s3 = GETSECSPECIAL(sec->special, 3);
	s4 = GETSECSPECIAL(sec->special, 4);
	return (s4 == 6 || s3 == 5 || s3 == 6);
}

// From node u, direction d, where the neighbour is over a pit: look for the
// first solid cell straight across and add a jump edge to it if the kart can
// make it: no walls in between, and the gap short enough to clear
// (K_NavJumpReach). An airborne kart still steps up onto a floor up to
// MAXSTEPMOVE above it (P_TryMove), so even a flat jump may land up to a
// step above the take-off; that is what lets karts fly over small gaps on
// level road.
//
// Ramp launches (Phase 2c, MAP02): if the floor rises toward the pit at the
// take-off, the kart leaves the ground at that angle and may land higher
// than it took off, up to the top of its arc. The launch speed is a
// conservative racing speed, or a boosted one if a boost panel lies on the
// approach (MAP02's ramp needs its sneaker panel, as it does for players).
static void K_NavScanJump(INT32 u, INT32 d, INT32 *maxnodes)
{
	INT32 ucx = navnodes[u].cx, ucy = navnodes[u].cy, k;
	fixed_t ux = K_NavCellX(ucx), uy = K_NavCellY(ucy);
	fixed_t launchz = navnodes[u].z;
	fixed_t maxstep = FixedMul(MAXSTEPMOVE, mapobjectscale);
	double v = FIXED_TO_FLOAT(FixedMul(NAV_JUMPSPEED*FRACUNIT, mapobjectscale));
	double sina = 0.0, g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale));
	fixed_t climb = 0; // how far above the take-off the arc reaches
	INT32 back = navnodes[u].nbr[(d + 4) & 7];

	if (back >= 0 && navnodes[u].z > navnodes[back].z)
	{
		// The lip of the ramp: the rise over the last cell before the edge.
		double run = FIXED_TO_FLOAT((d & 1) ? FixedMul(navcell, 92682) : navcell); // diagonal: x sqrt(2)
		double rise = FIXED_TO_FLOAT(navnodes[u].z - navnodes[back].z);
		INT32 n = u, i;
		boolean boosted = false;

		sina = rise / sqrt(rise * rise + run * run);
		if (sina > 0.7071)
			sina = 0.7071; // 45 degrees at most

		for (i = 0; i <= NAV_BOOSTBACK && n >= 0 && !boosted; i++)
		{
			boosted = K_NavIsBoost(n);
			n = navnodes[n].nbr[(d + 4) & 7];
		}
		if (boosted)
			v = FIXED_TO_FLOAT(FixedMul(NAV_BOOSTJUMPSPEED*FRACUNIT, mapobjectscale));

		climb = FLOAT_TO_FIXED((v * sina) * (v * sina) / (2.0 * g) * NAV_CLIMBSAFETY);
	}

	for (k = 2; k <= NAV_MAXJUMP; k++)
	{
		INT32 lcx = ucx + k*navdx[d], lcy = ucy + k*navdy[d], l;

		if (lcx < 0 || lcy < 0 || lcx >= navw || lcy >= navh)
			return;

		sector_t *lsec = K_NavCellSector(lcx, lcy);
		fixed_t lx = K_NavCellX(lcx), ly = K_NavCellY(lcy), landz;
		boolean lpit;
		double gap;

		landz = K_NavSurfaceAt(lsec, lx, ly, launchz + climb, maxstep, &lpit);
		if (lpit)
			continue;

		// Cell centres sit up to one cell away from the actual edges.
		gap = FIXED_TO_FLOAT(P_AproxDistance(lx - ux, ly - uy)) - FIXED_TO_FLOAT(navcell);
		if (gap > K_NavJumpReach(launchz - landz + maxstep, v, sina))
			return;

		// Traced as if flying at the top of the arc, so the landing may be
		// that much higher than the take-off.
		if (!K_NavTrace(ux, uy, lx, ly, true, launchz + climb, NULL, NULL))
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

// Spring panel under node n (section 3 = 1, or 3 with capped speed): 0 if
// none, else the panel type.
static INT32 K_NavSpringType(INT32 n)
{
	sector_t *sec = K_NavSurfaceSector(n);
	INT32 s3 = sec ? GETSECSPECIAL(sec->special, 3) : 0;
	return (s3 == 1 || s3 == 3) ? s3 : 0;
}

// Spring panels (MAP48's gap, Crimson Core's bumpers): driving onto one
// throws the kart up (K_DoPogoSpring: momz = sin(22.5 degrees) x thrust,
// thrust = 1.5 x speed clamped to 48..72), and while sprung gravity is 2.5
// times stronger (P_GetMobjGravity) and the kart keeps its speed (type 3
// caps it at 28). From a panel node, follow that arc cell by cell in each
// direction at a conservative speed, and add a jump edge to the cell where
// the kart comes down, unless a wall stops it or it comes down in a pit.
// Follow a flight from node u in direction d, cell by cell: launched with
// vertical speed vz and horizontal speed vh (units/tic) under gravity g.
// Returns the node where the kart comes down (added if new), -2 if it
// comes down in a pit, or -1 if a wall stops it, it lands before cell
// 'mink', or it is still flying after NAV_MAXARC cells. *kout gets the
// number of cells flown.
static INT32 K_NavArc(INT32 u, INT32 d, double vz, double vh, double g, INT32 mink, INT32 *maxnodes, INT32 *kout)
{
	double step = FIXED_TO_FLOAT(navcell) * ((d & 1) ? 1.4142136 : 1.0);
	fixed_t maxstep = FixedMul(MAXSTEPMOVE, mapobjectscale);
	fixed_t launchz = navnodes[u].z, pz = launchz;
	INT32 pcx = navnodes[u].cx, pcy = navnodes[u].cy, k;

	for (k = 1; k <= NAV_MAXARC; k++)
	{
		INT32 lcx = navnodes[u].cx + k*navdx[d], lcy = navnodes[u].cy + k*navdy[d], l;
		double t = k * step / vh;
		fixed_t kz = launchz + FLOAT_TO_FIXED(vz * t - g * t * t / 2.0), landz;
		fixed_t lx, ly;
		boolean pit = false, lpit;

		if (lcx < 0 || lcy < 0 || lcx >= navw || lcy >= navh || navindex[lcy*navw + lcx] == -2)
			return -1;

		lx = K_NavCellX(lcx);
		ly = K_NavCellY(lcy);

		// Walls between the last cell and this one, at the flight height.
		if (!K_NavTrace(K_NavCellX(pcx), K_NavCellY(pcy), lx, ly, true, max(pz, kz), &pit, NULL) && !pit)
			return -1;

		landz = K_NavSurfaceAt(K_NavCellSector(lcx, lcy), lx, ly, max(pz, kz), maxstep, &lpit);
		if (landz > max(pz, kz) + maxstep)
			return -1; // flies into a wall (a floor far above the kart)
		pcx = lcx;
		pcy = lcy;
		pz = kz;

		if (kz > landz + maxstep)
			continue; // still in the air over this cell

		*kout = k;
		if (lpit)
			return -2; // comes down in a pit
		if (k < mink)
			return -1; // a hop, not a jump

		l = K_NavFindLayer(lcx, lcy, landz);
		if (l < 0)
			l = K_NavAddNode(lcx, lcy, landz, maxnodes);
		return (l != u) ? l : -1;
	}

	return -1;
}

// Spring panels (MAP48's gap, Crimson Core's bumpers): driving onto one
// throws the kart up (K_DoPogoSpring: momz = sin(22.5 degrees) x thrust,
// thrust = 1.5 x speed clamped to 48..72), and while sprung gravity is 2.5
// times stronger (P_GetMobjGravity) and the kart keeps its speed (type 3
// caps it at 28). From a panel node, follow that arc in each direction at
// a conservative speed, and add a jump edge where the kart comes down.
static void K_NavScanSpring(INT32 u, INT32 type, INT32 *maxnodes)
{
	double v = FIXED_TO_FLOAT(FixedMul(NAV_JUMPSPEED*FRACUNIT, mapobjectscale));
	double sc = FIXED_TO_FLOAT(mapobjectscale);
	double g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale)) * 2.5;
	double thrust = min(max(1.5 * v, 48.0 * sc), 72.0 * sc);
	double vz = 0.3826834 * thrust; // sin(22.5 degrees)
	double vh = (type == 3) ? min(v, 28.0 * sc) : v;
	INT32 d, k, l;

	for (d = 0; d < 8; d++)
	{
		l = K_NavArc(u, d, vz, vh, g, 2, maxnodes, &k);
		if (l >= 0)
			K_NavAddJump(u, l, (UINT32)k * ((d & 1) ? COST_DIAGONAL : COST_STRAIGHT) + COST_JUMP);
	}
}

// Is a boost panel under node u or up to NAV_BOOSTBACK cells behind it,
// coming from the direction opposite to d?
static boolean K_NavBoostBehind(INT32 u, INT32 d)
{
	INT32 i, n = u;

	for (i = 0; i <= NAV_BOOSTBACK && n >= 0; i++)
	{
		if (K_NavIsBoost(n))
			return true;
		n = navnodes[n].nbr[(d + 4) & 7];
	}
	return false;
}

// Kickers (MAP02: the sneaker bump before the water after checkpoint 5,
// the bumps on the lanes after checkpoint 9): where the floor rises to a
// crest, a fast kart leaves the ground with its speed tilted along the
// slope (P_SlopeLaunch) and flies on. At the speed it would have there (a
// boosted one after a boost panel), follow the flight: if it comes down on
// ground, add a jump edge, so routes go straight over ("trust the
// thrust"); if it comes down in a pit, entering the crest is a launch risk
// and costs more, so routes avoid it.
static void K_NavScanKicker(INT32 u, INT32 *maxnodes)
{
	double g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale));
	fixed_t minrise = FixedMul(NAV_KICKRISE*FRACUNIT, mapobjectscale);
	INT32 d, k, l;

	for (d = 0; d < 8; d++)
	{
		INT32 back = navnodes[u].nbr[(d + 4) & 7], fwd = navnodes[u].nbr[d];
		double run, rise, sina, v;

		if (back < 0 || navnodes[u].z - navnodes[back].z < minrise)
			continue;
		if (fwd >= 0 && navnodes[fwd].z > navnodes[u].z)
			continue; // still climbing: not the crest

		run = FIXED_TO_FLOAT(navcell) * ((d & 1) ? 1.4142136 : 1.0);
		rise = FIXED_TO_FLOAT(navnodes[u].z - navnodes[back].z);
		sina = min(rise / sqrt(rise * rise + run * run), 0.7071);
		v = FIXED_TO_FLOAT(FixedMul((K_NavBoostBehind(u, d) ? NAV_BOOSTJUMPSPEED : NAV_JUMPSPEED)*FRACUNIT, mapobjectscale));

		l = K_NavArc(u, d, v * sina, v * sqrt(1.0 - sina * sina), g, 3, maxnodes, &k);
		if (l >= 0)
			K_NavAddJump(u, l, (UINT32)k * ((d & 1) ? COST_DIAGONAL : COST_STRAIGHT) + COST_JUMP);
		else if (l == -2)
			navnodes[u].flags |= NAVF_LAUNCHRISK;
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
		x1 = K_NavCellIndex(mo->x - r, navorgx);
		x2 = K_NavCellIndex(mo->x + r, navorgx);
		y1 = K_NavCellIndex(mo->y - r, navorgy);
		y2 = K_NavCellIndex(mo->y + r, navorgy);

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

		cx = K_NavCellIndex(x, navorgx);
		cy = K_NavCellIndex(y, navorgy);
		if (cx >= navw || cy >= navh || navindex[cy*navw + cx] == -2)
			continue;

		{
			// Where the player appears, as P_MovePlayerToSpawn does it: the
			// floor plus the start's height offset, or with the ambush flag
			// the ceiling minus it. It then drops onto the first solid
			// surface below. On MAP48 starts are on the ceiling and drop
			// onto the road, a 3D floor over a death pit.
			mapthing_t *mt = playerstarts[i];
			sector_t *sec = R_PointInSubsector(x, y)->sector;
			fixed_t offset = (mt->options >> ZSHIFT) << FRACBITS, spawnz, z;

			if (!!(mt->options & MTF_AMBUSH) ^ !!(mt->options & MTF_OBJECTFLIP))
				spawnz = P_GetZAt(sec->c_slope, x, y, sec->ceilingheight)
					- FixedMul(mobjinfo[MT_PLAYER].height, mapobjectscale) - offset;
			else
				spawnz = P_GetZAt(sec->f_slope, x, y, sec->floorheight) + offset;

			z = K_NavSurfaceAt(sec, x, y, spawnz, 0, NULL);
			if (K_NavFindLayer(cx, cy, z) < 0)
				K_NavAddNode(cx, cy, z, &maxnodes);
		}
	}

	// The node array doubles as the BFS queue. Kicker flights need each
	// node's neighbours, so they are scanned after the flood; their landings
	// can open new ground, which is flooded in turn.
	for (;;)
	{
		INT32 kicked = head;

	while (head < numnavnodes)
	{
		INT32 u = head++;
		INT32 ucx = navnodes[u].cx, ucy = navnodes[u].cy;
		fixed_t ux = K_NavCellX(ucx), uy = K_NavCellY(ucy);
		INT32 spring = K_NavSpringType(u);

		if (spring)
			K_NavScanSpring(u, spring, &maxnodes);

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

		// Kickers on the nodes flooded in this pass (all their neighbours
		// are known by now).
		for (i = kicked; i < head; i++)
			K_NavScanKicker(i, &maxnodes);

		if (head >= numnavnodes)
			break;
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
	if (navnodes[node].flags & NAVF_OFFROAD)
		cost += COST_OFFROAD;
	if (navnodes[node].flags & NAVF_OFFCOURSE)
		cost += COST_OFFCOURSE;
	if (navnodes[node].flags & NAVF_LAUNCHRISK)
		cost += COST_LAUNCHRISK;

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

// The sector whose specials apply to node n (its gate, its offroad): the
// cell's sector when the node is on its floor, or the control sector of the
// solid 3D floor it is on, as K_CheckOffroadCollide reads 3D floors. A bridge over a checkpoint area is not part of that checkpoint's
// gate for routing, even though the engine's Starpost Activator triggers
// anywhere in the sector (harmless there: that checkpoint is already
// passed). Otherwise the one-way gate rule would seal the bridge.
static sector_t *K_NavSurfaceSector(INT32 n)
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

// Gate of a non-solid 3D floor whose volume holds a kart standing on node n
// (checkpoint number, 0 = finish line, -1 = none).
static INT32 K_NavFOFGate(INT32 n)
{
	fixed_t x = K_NavCellX(navnodes[n].cx), y = K_NavCellY(navnodes[n].cy);
	fixed_t z = navnodes[n].z, h = FixedMul(mobjinfo[MT_PLAYER].height, mapobjectscale);
	sector_t *sec = R_PointInSubsector(x, y)->sector;
	ffloor_t *rover;

	for (rover = sec->ffloors; rover; rover = rover->next)
	{
		sector_t *ctrl = rover->master->frontsector;
		INT32 s4 = GETSECSPECIAL(ctrl->special, 4);

		if (!(rover->flags & FF_EXISTS) || K_NavSolidFOF(rover) || (s4 != 1 && s4 != 10))
			continue;

		// The kart, from z to z + its height, overlaps the volume.
		if (z + h <= P_GetFFloorBottomZAt(rover, x, y) || z >= P_GetFFloorTopZAt(rover, x, y))
			continue;

		if (s4 == 10)
			return 0;
		else
		{
			INT32 num = K_NavSectorStarpost(ctrl);
			if (num > 0)
				return num;
		}
	}

	return -1;
}

static void K_NavBuildFields(void)
{
	INT32 n, t;
	mobj_t *mo;
	thinker_t *th;
	boolean *sludge;

	// Which target (gate), if any, each node belongs to.
	navgate = Z_Malloc(numnavnodes * sizeof (INT32), PU_STATIC, NULL);

	// Sludge: sectors under a friction effect (linedef 540) stickier than
	// normal. The kart is slowed there exactly as on offroad, with no offroad
	// special and no sound (MAP02, after checkpoint 10). A 3D floor's friction
	// is recorded on its control sector, which K_NavSurfaceSector returns.
	sludge = Z_Calloc(numsectors * sizeof (boolean), PU_STATIC, NULL);
	for (th = thinkercap.next; th != &thinkercap; th = th->next)
	{
		friction_t *fr;

		if (th->function.acp1 != (actionf_p1)T_Friction)
			continue;

		fr = (friction_t *)th;
		if (fr->friction < ORIG_FRICTION)
		{
			INT32 secnum = fr->roverfriction ? fr->referrer : fr->affectee;
			if (secnum >= 0 && (size_t)secnum < numsectors)
				sludge[secnum] = true;
		}
	}

	numnavtargets = 0;
	for (n = 0; n < numnavnodes; n++)
	{
		sector_t *sec = K_NavSurfaceSector(n);
		INT32 s4 = sec ? GETSECSPECIAL(sec->special, 4) : 0;
		INT32 s1 = sec ? GETSECSPECIAL(sec->special, 1) : 0;

		navgate[n] = -1;

		if ((s1 >= 2 && s1 <= 4) || (sec && sludge[sec - sectors]))
			navnodes[n].flags |= NAVF_OFFROAD;

		if (!K_NavMinimapOK(K_NavCellX(navnodes[n].cx), K_NavCellY(navnodes[n].cy)))
			navnodes[n].flags |= NAVF_OFFROAD | NAVF_OFFCOURSE;

		if (s4 == 10)
			navgate[n] = 0;
		else if (s4 == 1)
		{
			INT32 num = K_NavSectorStarpost(sec);
			if (num > 0)
				navgate[n] = num;
		}

		// Gates made of non-solid 3D floors (MAP48): the engine runs the
		// special of a 3D floor's control sector when a kart is inside it,
		// so a kart driving through the volume touches that gate.
		if (navgate[n] < 0)
			navgate[n] = K_NavFOFGate(n);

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

	Z_Free(sludge);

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
	K_NavMinimapFree();

	heapsize = heapmax = 0;
	numnavnodes = numnavtargets = 0;
	numnavjumps = maxnavjumps = 0;
	navbuilt = navfailed = false;
	memset(navchoice, 0xFF, sizeof navchoice); // target = -1: none chosen

	K_BotLineReset(); // the racing line is built from this data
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

	K_NavMinimapBuild();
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

// One step downhill in a distance field from node n: the neighbour or jump
// landing with the lowest distance below n's own. Returns -1 at a minimum
// (the target itself). *isjump tells whether the step is a jump edge.
static INT32 K_NavStep(INT32 n, const UINT32 *dist, boolean *isjump)
{
	INT32 d, j, best = -1;
	UINT32 bestd = dist[n];

	*isjump = false;

	for (d = 0; d < 8; d++)
	{
		INT32 v = navnodes[n].nbr[d];

		if (v >= 0 && dist[v] < bestd)
		{
			bestd = dist[v];
			best = v;
			*isjump = false;
		}
	}

	for (j = jumpoutstart[n]; j < jumpoutstart[n + 1]; j++)
	{
		INT32 v = navjumps[jumpout[j]].to;
		if (dist[v] < bestd)
		{
			bestd = dist[v];
			best = v;
			*isjump = true;
		}
	}

	return best;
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
		boolean bestjump;
		INT32 best = K_NavStep(n, dist, &bestjump);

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

	if ((cv_botdebug.value == 2 || cv_botdebug.value == 3) && player->mo && leveltime % TICRATE == 0)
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
		INT32 r, cx = K_NavCellIndex(mo->x, navorgx), cy = K_NavCellIndex(mo->y, navorgy);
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
// Data for the racing line (k_botline.c, docs/RACING_BOT.md Phase 2c)
// ---------------------------------------------------------------------------

boolean K_BotNavReady(void)
{
	if (!navbuilt)
		K_BotNavBuild();
	return !navfailed;
}

// One lap along the routes: from a player start, follow the distance
// fields of every target in lap order (skipping ones with no route) to the
// finish line, then record the next full lap, finish line to finish line.
// Recording the second lap means the loop starts and ends where a lap
// really begins, wherever the starts are placed.
INT32 K_BotNavLapPath(botnavpt_t **out)
{
	INT32 i, t, lap, cur = -1, len = 0, maxlen = 1024, steps = 0;
	boolean isjump = false; // the last step was a jump (kept across legs)
	botnavpt_t *pts;

	*out = NULL;

	if (!K_BotNavReady())
		return 0;

	for (i = 0; i < numcoopstarts && cur < 0; i++)
	{
		fixed_t x, y;
		sector_t *sec;

		if (!playerstarts[i])
			continue;
		x = playerstarts[i]->x << FRACBITS;
		y = playerstarts[i]->y << FRACBITS;
		sec = R_PointInSubsector(x, y)->sector;
		cur = K_NavNodeAt(x, y, P_GetZAt(sec->f_slope, x, y, sec->floorheight));
	}

	if (cur < 0)
		return 0;

	pts = Z_Malloc(maxlen * sizeof (botnavpt_t), PU_STATIC, NULL);

	for (lap = 0; lap < 2; lap++)
	{
		for (t = 0; t < numnavtargets; t++)
		{
			const UINT32 *dist = navdist + (size_t)t * numnavnodes;

			if (dist[cur] == NAV_INF)
				continue;

			for (;;)
			{
				if (lap == 1)
				{
					if (len >= maxlen)
					{
						maxlen *= 2;
						pts = Z_Realloc(pts, maxlen * sizeof (botnavpt_t), PU_STATIC, NULL);
					}
					pts[len].x = K_NavCellX(navnodes[cur].cx);
					pts[len].y = K_NavCellY(navnodes[cur].cy);
					pts[len].z = navnodes[cur].z;
					pts[len].node = cur;
					pts[len].jump = isjump;
					len++;
				}

				if (dist[cur] == 0)
					break;

				cur = K_NavStep(cur, dist, &isjump);
				if (cur < 0 || ++steps > 4*numnavnodes)
				{
					Z_Free(pts);
					return 0;
				}
			}

			// The target cell is recorded once, as the start of the next leg.
			if (lap == 1 && len > 0)
				len--;
		}
	}

	*out = pts;
	return len;
}

fixed_t K_BotNavFreeWidth(fixed_t x, fixed_t y, fixed_t z, fixed_t ux, fixed_t uy, fixed_t maxw, UINT8 *edge)
{
	INT32 cur, k;
	fixed_t step, w = 0;
	boolean offroadok;

	*edge = BOTNAV_EDGE_WALL;

	if (!navbuilt || navfailed)
		return 0;

	cur = K_NavNodeAt(x, y, z);
	if (cur < 0)
		return 0;

	// Starting on offroad (the route has no other way): it's not an edge here.
	offroadok = !!(navnodes[cur].flags & NAVF_OFFROAD);
	step = navcell/4;

	for (k = 1; ; k++)
	{
		fixed_t d = k*step, px, py;
		INT32 cx, cy, dcx, dcy;

		if (d > maxw)
		{
			*edge = BOTNAV_EDGE_NONE;
			return maxw;
		}

		px = x + FixedMul(ux, d);
		py = y + FixedMul(uy, d);
		if (px < navorgx || py < navorgy)
			return w;
		cx = K_NavCellIndex(px, navorgx);
		cy = K_NavCellIndex(py, navorgy);
		if (cx >= navw || cy >= navh)
			return w;

		dcx = cx - navnodes[cur].cx;
		dcy = cy - navnodes[cur].cy;

		if (dcx || dcy)
		{
			INT32 dir, next;

			if (abs(dcx) > 1 || abs(dcy) > 1)
				return w;

			for (dir = 0; dir < 8; dir++)
				if (navdx[dir] == dcx && navdy[dir] == dcy)
					break;

			next = navnodes[cur].nbr[dir];
			if (next < 0)
			{
				if (navnodes[cur].flags & NAVF_PITEDGE)
					*edge = BOTNAV_EDGE_PIT;
				return w;
			}

			if (!offroadok && (navnodes[next].flags & NAVF_OFFROAD))
			{
				*edge = BOTNAV_EDGE_OFFROAD;
				return w;
			}

			cur = next;
		}

		w = d;
	}
}

boolean K_BotNavSurfaceZ(fixed_t x, fixed_t y, fixed_t *z)
{
	INT32 n;

	if (!navbuilt || navfailed)
		return false;

	n = K_NavNodeAt(x, y, *z);
	if (n < 0)
		return false;

	*z = navnodes[n].z;
	return true;
}

boolean K_BotNavOffroadAt(fixed_t x, fixed_t y, fixed_t z)
{
	INT32 n;

	if (!navbuilt || navfailed)
		return false;

	n = K_NavNodeAt(x, y, z);
	return (n >= 0) && (navnodes[n].flags & NAVF_OFFROAD);
}

INT32 K_BotNavGateAt(fixed_t x, fixed_t y, fixed_t z)
{
	INT32 n;

	if (!navbuilt || navfailed)
		return -2;

	n = K_NavNodeAt(x, y, z);
	return (n >= 0) ? navgate[n] : -2;
}

boolean K_BotNavTrace(fixed_t x1, fixed_t y1, fixed_t z1, fixed_t x2, fixed_t y2)
{
	return K_NavCanMove(x1, y1, z1, x2, y2);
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
//   line ...                                    (racing line, see K_BotLineDump)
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
	fprintf(f, "minimap %d %d %d %d %d %d %d %d %d\n", minimapinfo.minimap_pic ? minimapinfo.minimap_pic->width : 0,
		minimapinfo.minimap_pic ? minimapinfo.minimap_pic->height : 0, minimapinfo.min_x, minimapinfo.max_x,
		minimapinfo.min_y, minimapinfo.max_y, minimapinfo.zoom, minimapinfo.offs_x, minimapinfo.offs_y);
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

	K_BotLineDump(f);

	fclose(f);
	CONS_Printf("botnavdump: wrote %s (%d cells, %d jumps)\n", path, numnavnodes, numnavjumps);
}


// Developer: what the engine and the graph hold at (x,y), in map units (botnavprobe).
void K_BotNavProbe(fixed_t x, fixed_t y)
{
	sector_t *sec;
	ffloor_t *rover;
	INT32 cx, cy, n, d;

	if (!K_BotNavReady())
	{
		CONS_Printf("botnavprobe: no navigation grid for this map\n");
		return;
	}

	sec = R_PointInSubsector(x, y)->sector;
	CONS_Printf("sector %d: floor %d%s, ceiling %d%s, special %d, tag %d\n", (INT32)(sec - sectors),
		P_GetZAt(sec->f_slope, x, y, sec->floorheight) >> FRACBITS, sec->f_slope ? " (slope)" : "",
		P_GetZAt(sec->c_slope, x, y, sec->ceilingheight) >> FRACBITS, sec->c_slope ? " (slope)" : "",
		sec->special, sec->tag);

	for (rover = sec->ffloors; rover; rover = rover->next)
		CONS_Printf("  3D floor (control sector %d): top %d, bottom %d, flags %x%s%s\n",
			(INT32)(rover->master->frontsector - sectors),
			P_GetFFloorTopZAt(rover, x, y) >> FRACBITS, P_GetFFloorBottomZAt(rover, x, y) >> FRACBITS,
			(unsigned)rover->flags, K_NavSolidFOF(rover) ? " solid" : "", (rover->flags & FF_EXISTS) ? "" : " (does not exist)");

	// Linedefs within 96 units: where a wall or a sector border could be.
	{
		INT32 li;
		for (li = 0; li < (INT32)numlines; li++)
		{
			const line_t *l = &lines[li];
			double ax = FIXED_TO_FLOAT(l->v1->x), ay = FIXED_TO_FLOAT(l->v1->y);
			double dx = FIXED_TO_FLOAT(l->v2->x) - ax, dy = FIXED_TO_FLOAT(l->v2->y) - ay;
			double len2 = dx*dx + dy*dy, t, ex, ey;

			t = len2 > 0.0 ? ((FIXED_TO_FLOAT(x) - ax)*dx + (FIXED_TO_FLOAT(y) - ay)*dy) / len2 : 0.0;
			t = t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
			ex = ax + t*dx - FIXED_TO_FLOAT(x);
			ey = ay + t*dy - FIXED_TO_FLOAT(y);
			if (ex*ex + ey*ey > 96.0*96.0)
				continue;
			CONS_Printf("  line %d (%.0f,%.0f)-(%.0f,%.0f) flags %x special %d front sector %d%s back %d  dist %.0f\n", li,
				ax, ay, ax + dx, ay + dy, (unsigned)l->flags, l->special, (INT32)(l->frontsector - sectors),
				"", l->backsector ? (INT32)(l->backsector - sectors) : -1, sqrt(ex*ex + ey*ey));
		}
	}

	cx = K_NavCellIndex(x, navorgx);
	cy = K_NavCellIndex(y, navorgy);
	if (cx < 0 || cy < 0 || cx >= navw || cy >= navh)
	{
		CONS_Printf("  outside the grid\n");
		return;
	}

	n = navindex[(size_t)cy * navw + cx];
	if (n < 0)
		CONS_Printf("  cell (%d,%d): no node%s\n", cx, cy, n == -2 ? " (blocked by a solid object)" : "");
	for (; n >= 0; n = navnodes[n].nextlayer)
	{
		CONS_Printf("  node %d (cell %d,%d) z=%d flags=%d walldist=%d  nbr z:", n, cx, cy,
			navnodes[n].z >> FRACBITS, navnodes[n].flags, navnodes[n].walldist);
		for (d = 0; d < 8; d++)
		{
			if (navnodes[n].nbr[d] >= 0)
				CONS_Printf(" %d", navnodes[navnodes[n].nbr[d]].z >> FRACBITS);
			else
				CONS_Printf(" x");
		}
		CONS_Printf("\n");
	}
}


// Developer (botnavroute x y checkpoint): the route the graph gives from a
// point to a checkpoint (0 = finish line), one line per node, marking jumps
// and big height changes.
void K_BotNavRoute(fixed_t x, fixed_t y, fixed_t z, INT32 cp)
{
	INT32 n, t, steps = 0, chain[NAV_LOOKAHEAD], len, i, jumped, prev;
	UINT32 *dist;

	if (!K_BotNavReady())
	{
		CONS_Printf("botnavroute: no navigation grid for this map\n");
		return;
	}

	for (t = 0; t < numnavtargets && navtargetnum[t] != cp; t++)
		;
	if (t >= numnavtargets)
	{
		CONS_Printf("botnavroute: no checkpoint %d\n", cp);
		return;
	}

	n = K_NavNodeAt(x, y, z);
	if (n < 0)
	{
		CONS_Printf("botnavroute: no node at that point and height\n");
		return;
	}

	dist = navdist + (size_t)t * numnavnodes;
	CONS_Printf("route to %d from node %d (%d,%d,%d), dist %u\n", cp, n,
		K_NavCellX(navnodes[n].cx) >> FRACBITS, K_NavCellY(navnodes[n].cy) >> FRACBITS, navnodes[n].z >> FRACBITS, dist[n]);

	prev = n;
	while (dist[n] != 0 && dist[n] != NAV_INF && steps < 600)
	{
		len = K_NavChain(n, t, chain, &jumped);
		if (len == 0)
			break;
		for (i = 0; i < len; i++)
		{
			INT32 c = chain[i];
			boolean isjump = (i == jumped);
			INT32 dz = (navnodes[c].z - navnodes[prev].z) >> FRACBITS;

			if (isjump || abs(dz) > 24 || steps % 8 == 0)
				CONS_Printf("  %s node %d (%d,%d) z=%d dist=%u%s\n", isjump ? "JUMP to" : "      ", c,
					K_NavCellX(navnodes[c].cx) >> FRACBITS, K_NavCellY(navnodes[c].cy) >> FRACBITS,
					navnodes[c].z >> FRACBITS, dist[c], (!isjump && abs(dz) > 24) ? "  <- height change" : "");
			prev = c;
			steps++;
		}
		n = chain[len - 1];
	}
	CONS_Printf("  end: %d steps, node %d dist %u\n", steps, n, dist[n]);
}
