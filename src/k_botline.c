// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_botline.c
/// \brief Race bot racing line: one optimal line per map, with a speed profile.
///
/// Design: docs/RACING_BOT.md §5.2.7 (steps 3 and 4) and Phase 2c.
///
/// Built once per map from the navigation grid (k_botnav.c), so it works on
/// any course with no per-map data:
///
/// 1. Lap path: one lap along the routes, through every checkpoint gate
///    (K_BotNavLapPath). It is a chain of grid cells, the corridor's spine.
/// 2. Corridor: the spine is resampled every LINE_SPACING units and
///    smoothed. At each sample, the free width to the left and right is
///    measured across the grid (K_BotNavFreeWidth): walls, pits and offroad
///    are edges. Keeping a margin from each edge gives the range of offsets
///    the line may use.
/// 3. Line: each offset moves, within its range, to where the time to
///    drive the corners around it is lowest (the speed each corner allows
///    comes from step 4's model), plus a small curvature penalty. Coarse to
///    fine, from samples LINE_LEVELS apart down to LINE_FINE apart; the
///    samples in between are placed on a spline. That gives the
///    outside-apex-outside shape through curves.
/// 4. Speed profile: from the line's curvature and the kart's turning model
///    (K_GetKartTurnValue: the most a kart can turn per tic drops with
///    speed), the fastest speed for each curve, reached by coasting from
///    far enough before it. Worked out per bot at run time, because it
///    depends on the kart's stats.
///
/// docs/RACING_BOT.md (Phase 2c) lists the line-building methods that were
/// tried and why they were replaced.
///
/// Floating point is used throughout: this is AI-side data that only shapes
/// the bots' ticcmds, which demos record. It is never simulation state.

#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "g_game.h"
#include "i_system.h"
#include "p_local.h"
#include "p_setup.h"
#include "r_main.h"
#include "k_kart.h"
#include "z_zone.h"
#include <math.h>
#include "k_bot.h" // cv_botdebug
#include "k_botnav.h"
#include "k_botline.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// --- Construction (map units, scaled by mapobjectscale) ---
#define LINE_SPACING   32.0f   // between samples, about
#define LINE_LEVELS    64      // sample count is a multiple of this (coarsest level step)
#define LINE_FINE      4       // finest level step; samples in between are interpolated
#define LINE_TANGENT   4       // samples on each side used for the spine's direction
#ifndef LINE_BSPLINE
#define LINE_BSPLINE 0         // spine B-spline control spacing in samples; 0 = moving average (B-spline tested on MAP01: worse)
#endif
#ifndef LINE_OFFSMOOTH
#define LINE_OFFSMOOTH 2       // Taubin passes over the optimised offsets (0 = off), see K_LineSmoothOffsets
#endif
#ifndef LINE_SMOOTHPASSES
#define LINE_SMOOTHPASSES 3    // smoothing passes over the spine
#endif
#ifndef LINE_SMOOTHSPAN
#define LINE_SMOOTHSPAN   8    // samples on each side averaged when smoothing it
#endif
#define LINE_MAXWIDTH  1536    // widths are measured up to this
#define LINE_MARGIN_WALL    24.0f  // kept from walls (plus the coarse width measure)
#define LINE_MARGIN_PIT     80.0f  // kept from pit edges
#define LINE_MARGIN_OFFROAD 8.0f   // kept from offroad
#define LINE_JUMPPIN   3       // samples before and after a jump kept on the spine
#define LINE_CURVCOST  1000.0f // penalty on curvature squared, against the time term
#define LINE_ITERBASE  30      // passes per level: this times sqrt(level step)
#define LINE_GOLDEN    20      // golden-section steps per sample move
#define LINE_FOLD      0.8f    // on the inside of a spine curve, offsets stay within this times its radius
#define LINE_BOUNDSPAN LINE_FINE // samples on each side whose bounds also apply
// Samples on each side for the curvature that sets the speed: about the
// look-ahead at speed. A kart following the line by pure pursuit cuts
// anything tighter than that, so measuring finer finds corners it never
// has to slow for.
#define LINE_CURVSPAN  12

// --- Following (map units; speeds in map units per tic) ---
#define LINE_JOIN      256.0f  // join the line when closer than this
#define LINE_LEAVE     448.0f  // leave it when farther than this
#define LINE_JOINANGLE 60.0f   // join only when facing within this of the line
#define LINE_LEAVEANGLE 100.0f // leave it when facing more than this away
#define LINE_ZBELOW    96.0f   // a sample counts only if the kart is no more than this below it
#define LINE_ZABOVE    400.0f  // ...and no more than this above it (bridges are higher apart)
#define LINE_HORIZON   1600.0f // how far ahead curves are checked for the speed
// How much of the turning model's limit the line asks for. Below 1 because
// momentum follows the kart's facing with a lag (K_MomentumToFacing).
#define LINE_GRIP      0.8f
// Rejoin: units ahead on the line to aim at per unit of sideways error
// (see K_BotLineSteer).
#define LINE_REJOIN    2.0f
#define LINE_STRAIGHTCURV 0.0012f // curvature (1/units) under which the line counts as straight

boolean botline_straight[MAXPLAYERS];
float botline_heading[MAXPLAYERS];
float botline_lateral[MAXPLAYERS];
// Speed lost per map unit when coasting: momentum keeps ORIG_FRICTION
// (about 0.96) of itself each tic, so about 0.04 of the speed per tic,
// whatever the speed.
#define LINE_COAST     0.04f
#define LINE_CRESTSPAN  8      // samples on each side for a crest's vertical curvature
#define LINE_CRESTLEDGE 32.0f  // a height change bigger than this between samples is a ledge, not a crest
#define LINE_CRESTLOOK  1500.0f // how far after a crest a turn makes flying off it a problem
#define LINE_CRESTTURN  0.26f  // that turn, in radians (15 degrees)

typedef struct
{
	float cx, cy;   // spine (the lap path), resampled
	fixed_t z;      // surface height: under the spine while building, then under the line
	float nx, ny;   // unit normal, to the left of the direction of travel
	float lo, hi;   // offsets allowed along the normal
	float off;      // the line's offset
	float x, y;     // the line: spine + off * normal
	float curv;     // signed curvature of the line, 1/units, left positive
	float crestv;   // speed above which the kart leaves the ground over a crest here before a turn, or 0 for none
	float seg;      // length of the line from here to the next sample
	UINT8 jump;     // part of a jump (or right before or after one)
	UINT8 edgel, edger; // what limits the width (BOTNAV_EDGE_*)
} linept_t;

static linept_t *line = NULL;
static INT32 numline = 0;
static boolean linebuilt = false, linefailed = false;
static float linelength = 0.0f;

static struct
{
	INT32 idx;   // sample the player was nearest to last tic, or -1
	boolean on;  // following the line (with hysteresis)
} lineplayer[MAXPLAYERS];

// Dynamic avoidance (see K_LineAvoid): the sideways shift each bot is
// applying to its look-ahead point, and where bots have hit something the
// map data did not warn about.
static float avoidshift[MAXPLAYERS];
static SINT8 avoidside[MAXPLAYERS]; // side chosen last, to keep the choice

#define AVOID_MEM 64
static struct { float x, y; fixed_t z; UINT8 hits; } avoidmem[AVOID_MEM];
static INT32 numavoidmem = 0;

void K_BotLineResetPlayer(INT32 playernum)
{
	lineplayer[playernum].idx = -1;
	lineplayer[playernum].on = false;
	avoidshift[playernum] = 0.0f;
	avoidside[playernum] = 0;
}

void K_BotLineReset(void)
{
	INT32 i;

	if (line)
		Z_Free(line);
	line = NULL;
	numline = 0;
	linelength = 0.0f;
	linebuilt = linefailed = false;
	numavoidmem = 0;

	for (i = 0; i < MAXPLAYERS; i++)
		K_BotLineResetPlayer(i);
}

static inline INT32 K_LineWrap(INT32 i)
{
	i %= numline;
	return (i < 0) ? i + numline : i;
}

static inline float K_LineScale(void)
{
	return FIXED_TO_FLOAT(mapobjectscale);
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

static float K_LineMenger(float ax, float ay, float px, float py, float bx, float by);

// Resample the lap path at equal spacing. The sample count is a multiple of
// LINE_LEVELS so the coarse levels of the relaxation line up.
static boolean K_LineResample(const botnavpt_t *pts, INT32 npts)
{
	float total = 0.0f, spacing, s, segstart;
	INT32 i, k, seg;

	for (i = 0; i < npts; i++)
	{
		const botnavpt_t *a = &pts[i], *b = &pts[(i + 1) % npts];
		total += (float)hypot(FIXED_TO_FLOAT(b->x - a->x), FIXED_TO_FLOAT(b->y - a->y));
	}

	numline = (INT32)(total / (LINE_SPACING * K_LineScale() * LINE_LEVELS) + 0.5f) * LINE_LEVELS;
	if (numline < 4*LINE_LEVELS)
		return false;

	spacing = total / numline;
	line = Z_Calloc(numline * sizeof (linept_t), PU_STATIC, NULL);

	seg = 0;
	segstart = 0.0f;
	for (k = 0; k < numline; k++)
	{
		const botnavpt_t *a, *b;
		float len, t;

		s = k * spacing;

		for (;;)
		{
			a = &pts[seg];
			b = &pts[(seg + 1) % npts];
			len = (float)hypot(FIXED_TO_FLOAT(b->x - a->x), FIXED_TO_FLOAT(b->y - a->y));
			if (s <= segstart + len || seg == npts - 1)
				break;
			segstart += len;
			seg++;
		}

		t = (len > 0.0f) ? (s - segstart) / len : 0.0f;
		if (t > 1.0f)
			t = 1.0f;

		line[k].cx = FIXED_TO_FLOAT(a->x) + t * FIXED_TO_FLOAT(b->x - a->x);
		line[k].cy = FIXED_TO_FLOAT(a->y) + t * FIXED_TO_FLOAT(b->y - a->y);
		line[k].z = a->z + (fixed_t)(t * (float)(b->z - a->z));
		line[k].jump = b->jump; // on a jump segment
	}

	return true;
}

static void K_LineNormals(void)
{
	INT32 k;

	for (k = 0; k < numline; k++)
	{
		linept_t *p = &line[k];
		const linept_t *a = &line[K_LineWrap(k - LINE_TANGENT)], *b = &line[K_LineWrap(k + LINE_TANGENT)];
		float tx = b->cx - a->cx, ty = b->cy - a->cy;
		float tl = (float)hypot(tx, ty);

		if (tl <= 0.0f)
			tl = 1.0f;
		p->nx = -ty / tl;
		p->ny = tx / tl;
	}
}

// Free width on both sides of sample k, along its normal (no margins).
static void K_LineWidths(linept_t *p, float *wl, float *wr)
{
	fixed_t x = FLOAT_TO_FIXED(p->cx), y = FLOAT_TO_FIXED(p->cy);

	*wl = FIXED_TO_FLOAT(K_BotNavFreeWidth(x, y, p->z, FLOAT_TO_FIXED(p->nx), FLOAT_TO_FIXED(p->ny),
		LINE_MAXWIDTH*mapobjectscale, &p->edgel));
	*wr = FIXED_TO_FLOAT(K_BotNavFreeWidth(x, y, p->z, FLOAT_TO_FIXED(-p->nx), FLOAT_TO_FIXED(-p->ny),
		LINE_MAXWIDTH*mapobjectscale, &p->edger));
}

// The lap path is a chain of grid cells, with grid-sized kinks. Offsets
// along normals that turn that sharply would cross each other, so smooth
// it first (moving average). A point only moves if it stays on the grid,
// on the same surface. (Moving it to the middle of the corridor instead
// tied knots in it where the widths jump from one sample to the next.)
static void K_LineSmoothSpine(void)
{
	INT32 pass, k, j;
	float *nx = Z_Malloc(numline * 2 * sizeof (float), PU_STATIC, NULL);
	float *ny = nx + numline;

	for (pass = 0; pass < LINE_SMOOTHPASSES; pass++)
	{
#if LINE_BSPLINE
		if (pass == 0)
		{
			// Uniform cubic B-spline over control points every LINE_BSPLINE
			// samples, each the average of the raw path around it: C2
			// smooth, and straight where the path is.
			INT32 nc = numline / LINE_BSPLINE, m;
			float *cx = Z_Malloc(nc * 2 * sizeof (float), PU_STATIC, NULL);
			float *cy = cx + nc;

			for (m = 0; m < nc; m++)
			{
				float sx = 0.0f, sy = 0.0f;
				for (j = -LINE_BSPLINE/2; j <= LINE_BSPLINE/2; j++)
				{
					sx += line[K_LineWrap(m*LINE_BSPLINE + j)].cx;
					sy += line[K_LineWrap(m*LINE_BSPLINE + j)].cy;
				}
				cx[m] = sx / (LINE_BSPLINE + 1);
				cy[m] = sy / (LINE_BSPLINE + 1);
			}

			for (k = 0; k < numline; k++)
			{
				INT32 m0 = k / LINE_BSPLINE;
				float t = (float)(k % LINE_BSPLINE) / LINE_BSPLINE, t2 = t*t, t3 = t2*t;
				float b0 = (1.0f - t)*(1.0f - t)*(1.0f - t) / 6.0f;
				float b1 = (3.0f*t3 - 6.0f*t2 + 4.0f) / 6.0f;
				float b2 = (-3.0f*t3 + 3.0f*t2 + 3.0f*t + 1.0f) / 6.0f;
				float b3 = t3 / 6.0f;
				INT32 i0 = (m0 + nc - 1) % nc, i1 = m0 % nc, i2 = (m0 + 1) % nc, i3 = (m0 + 2) % nc;

				nx[k] = b0*cx[i0] + b1*cx[i1] + b2*cx[i2] + b3*cx[i3];
				ny[k] = b0*cy[i0] + b1*cy[i1] + b2*cy[i2] + b3*cy[i3];
			}
			Z_Free(cx);
		}
		else
			break;
#else
		for (k = 0; k < numline; k++)
		{
			float sx = 0.0f, sy = 0.0f;
			for (j = -LINE_SMOOTHSPAN; j <= LINE_SMOOTHSPAN; j++)
			{
				sx += line[K_LineWrap(k + j)].cx;
				sy += line[K_LineWrap(k + j)].cy;
			}
			nx[k] = sx / (2*LINE_SMOOTHSPAN + 1);
			ny[k] = sy / (2*LINE_SMOOTHSPAN + 1);
		}
#endif

		for (k = 0; k < numline; k++)
		{
			linept_t *p = &line[k];
			fixed_t z = p->z;

			if (p->jump)
				continue;
			if (K_BotNavSurfaceZ(FLOAT_TO_FIXED(nx[k]), FLOAT_TO_FIXED(ny[k]), &z)
				&& abs(z - p->z) <= FixedMul(MAXSTEPMOVE, mapobjectscale)
				&& (K_BotNavOffroadAt(FLOAT_TO_FIXED(p->cx), FLOAT_TO_FIXED(p->cy), p->z)
					|| !K_BotNavOffroadAt(FLOAT_TO_FIXED(nx[k]), FLOAT_TO_FIXED(ny[k]), z)))
			{
				p->cx = nx[k];
				p->cy = ny[k];
				p->z = z;
			}
		}
	}

	Z_Free(nx);
}

static void K_LineCorridor(void)
{
	INT32 k, j;
	float sc = K_LineScale();

	K_LineSmoothSpine();
	K_LineNormals();

	for (k = 0; k < numline; k++)
	{
		linept_t *p = &line[k];
		float wl, wr, ml, mr;

		if (p->jump)
			continue; // pinned below

		K_LineWidths(p, &wl, &wr);

#define EDGEMARGIN(e) (((e) == BOTNAV_EDGE_PIT ? LINE_MARGIN_PIT \
	: (e) == BOTNAV_EDGE_OFFROAD ? LINE_MARGIN_OFFROAD \
	: (e) == BOTNAV_EDGE_WALL ? LINE_MARGIN_WALL : 0.0f) * sc)

		ml = EDGEMARGIN(p->edgel);
		mr = EDGEMARGIN(p->edger);
#undef EDGEMARGIN

		p->hi = wl - ml;
		p->lo = -(wr - mr);
		if (p->lo > p->hi)
			p->lo = p->hi = (p->lo + p->hi) / 2.0f; // too narrow for both margins
	}

	// The widths are measured to whole grid cells, so the edges they give
	// are jagged. Use the tightest bound nearby, so the line can't hug a
	// grid step.
	{
		float *lo = Z_Malloc(numline * 2 * sizeof (float), PU_STATIC, NULL);
		float *hi = lo + numline;

		for (k = 0; k < numline; k++)
		{
			lo[k] = line[k].lo;
			hi[k] = line[k].hi;
			for (j = -LINE_BOUNDSPAN; j <= LINE_BOUNDSPAN; j++)
			{
				const linept_t *q = &line[K_LineWrap(k + j)];
				if (q->jump)
					continue;
				lo[k] = max(lo[k], q->lo);
				hi[k] = min(hi[k], q->hi);
			}
		}
		for (k = 0; k < numline; k++)
		{
			if (line[k].jump)
				continue;
			line[k].lo = lo[k];
			line[k].hi = hi[k];
			if (line[k].lo > line[k].hi)
				line[k].lo = line[k].hi = (lo[k] + hi[k]) / 2.0f;
		}
		Z_Free(lo);
	}

	// Offsets toward the inside of a curve of the spine, farther than its
	// radius, would make neighbouring samples cross over each other.
	for (k = 0; k < numline; k++)
	{
		linept_t *p = &line[k];
		const linept_t *a = &line[K_LineWrap(k - LINE_TANGENT)], *b = &line[K_LineWrap(k + LINE_TANGENT)];
		float curv = K_LineMenger(a->cx, a->cy, p->cx, p->cy, b->cx, b->cy);

		if (curv > 1e-6f)
			p->hi = min(p->hi, LINE_FOLD / curv);
		else if (curv < -1e-6f)
			p->lo = max(p->lo, -LINE_FOLD / -curv);
		if (p->lo > p->hi)
			p->lo = p->hi = (p->lo + p->hi) / 2.0f;
	}

	// Jumps are flown straight along the spine, and lined up for before.
	for (k = 0; k < numline; k++)
	{
		if (!line[k].jump)
			continue;
		for (j = -LINE_JUMPPIN; j <= LINE_JUMPPIN; j++)
		{
			linept_t *p = &line[K_LineWrap(k + j)];
			p->lo = p->hi = 0.0f;
		}
	}
}

static inline void K_LinePos(INT32 i, float *x, float *y)
{
	*x = line[i].cx + line[i].off * line[i].nx;
	*y = line[i].cy + line[i].off * line[i].ny;
}

// Signed curvature of the circle through three points (left positive).
static float K_LineMenger(float ax, float ay, float px, float py, float bx, float by)
{
	float x1 = px - ax, y1 = py - ay, x2 = bx - px, y2 = by - py;
	float la = (float)hypot(x1, y1), lb = (float)hypot(x2, y2), lc = (float)hypot(bx - ax, by - ay);

	if (la <= 0.0f || lb <= 0.0f || lc <= 0.0f)
		return 0.0f;
	return 2.0f * (x1 * y2 - y1 * x2) / (la * lb * lc);
}

// Top speed of a middle-stats kart (speed 5) at the current game speed, in
// units per tic: the reference the line is optimised for. Same formula as
// K_GetKartSpeed without boosts; the line is shared by every bot, whatever
// its stats.
static float K_LineRefTopSpeed(void)
{
	fixed_t g_cc = (gamespeed == 0) ? 53248 + 3072 : (gamespeed == 2) ? 77824 + 3072 : 65536 + 3072;
	return FIXED_TO_FLOAT(FixedMul(FixedMul((150 + 5*3) << 14, g_cc), mapobjectscale));
}

static float K_LineCornerSpeed(float curv, float topspeed, float weight);

// Cost of the line around sample i at level 'step': the time to drive the
// three corners next to it at the speed each one allows, plus a small
// penalty on curvature. The time term alone is flat on gentle curves (the
// kart is at top speed anyway), which would let the line wiggle there.
static float K_LineLocalCost(INT32 i, INT32 step, float topspeed)
{
	float cost = 0.0f;
	INT32 d;

	for (d = -1; d <= 1; d++)
	{
		INT32 j = K_LineWrap(i + d*step);
		float xa, ya, xp, yp, xb, yb, k, l, v;

		K_LinePos(K_LineWrap(j - step), &xa, &ya);
		K_LinePos(j, &xp, &yp);
		K_LinePos(K_LineWrap(j + step), &xb, &yb);

		k = line[j].jump ? 0.0f : K_LineMenger(xa, ya, xp, yp, xb, yb);
		l = ((float)hypot(xp - xa, yp - ya) + (float)hypot(xb - xp, yb - yp)) / 2.0f;
		v = min(K_LineCornerSpeed(k, topspeed, 5.0f), topspeed);
		cost += l * (1.0f / v + LINE_CURVCOST * k * k);
	}

	return cost;
}

// One level of the optimisation, over the samples that are multiples of
// 'step': each sample in turn moves along its normal, within its range, to
// where the local cost is lowest (golden-section search over a window that
// shrinks with the level). Every move lowers the cost, so it can't diverge.
static void K_LineRelax(INT32 step, float topspeed)
{
	const float gr = 0.6180340f;
	INT32 m, it, g, count = numline / step;
	INT32 iters = (INT32)(LINE_ITERBASE * sqrtf((float)step));
	float window = step * LINE_SPACING * K_LineScale();

	for (it = 0; it < iters; it++)
	{
		float maxmove = 0.0f;

		for (m = 0; m < count; m++)
		{
			INT32 i = m * step;
			linept_t *p = &line[i];
			float a, b, x1, x2, f1, f2, o0, c0;

			if (p->lo >= p->hi)
			{
				p->off = p->lo;
				continue;
			}

			o0 = p->off;
			c0 = K_LineLocalCost(i, step, topspeed);
			a = max(p->lo, o0 - window);
			b = min(p->hi, o0 + window);

			x1 = b - gr * (b - a);
			x2 = a + gr * (b - a);
			p->off = x1; f1 = K_LineLocalCost(i, step, topspeed);
			p->off = x2; f2 = K_LineLocalCost(i, step, topspeed);

			for (g = 0; g < LINE_GOLDEN; g++)
			{
				if (f1 < f2)
				{
					b = x2; x2 = x1; f2 = f1;
					x1 = b - gr * (b - a);
					p->off = x1; f1 = K_LineLocalCost(i, step, topspeed);
				}
				else
				{
					a = x1; x1 = x2; f1 = f2;
					x2 = a + gr * (b - a);
					p->off = x2; f2 = K_LineLocalCost(i, step, topspeed);
				}
			}

			if (min(f1, f2) < c0)
				p->off = (f1 < f2) ? x1 : x2;
			else
				p->off = o0;

			if (fabsf(p->off - o0) > maxmove)
				maxmove = fabsf(p->off - o0);
		}

		if (maxmove < 0.05f)
			break;
	}
}

// The optimiser moves each control sample on its own, so its offsets carry
// small jitter, and every bit of it is a steering correction for a bot that
// follows the line. Low-pass filter the offsets along the line before the
// samples in between are placed. A plain moving average would shrink every
// apex (the offsets peak there); Taubin smoothing alternates a shrinking
// step (lambda) with a slightly larger inflating one (mu) so low frequencies,
// the corners themselves, keep their size. Offsets stay inside their bounds,
// and samples that are pinned (jumps, no room) do not move.
static void K_LineSmoothOffsets(void)
{
	const float lambda = 0.5f, mu = -0.53f;
	INT32 pass, i, count = numline / LINE_FINE;
	float *tmp = Z_Malloc(count * sizeof (float), PU_STATIC, NULL);

	for (pass = 0; pass < LINE_OFFSMOOTH * 2; pass++)
	{
		float f = (pass & 1) ? mu : lambda;

		for (i = 0; i < count; i++)
		{
			const linept_t *p = &line[i * LINE_FINE];
			float prev = line[K_LineWrap((i - 1) * LINE_FINE)].off, next = line[K_LineWrap((i + 1) * LINE_FINE)].off;
			float o = p->off;

			if (p->lo < p->hi && !p->jump)
			{
				o += f * ((prev + next) / 2.0f - p->off);
				o = max(p->lo, min(p->hi, o));
			}
			tmp[i] = o;
		}
		for (i = 0; i < count; i++)
			line[i * LINE_FINE].off = tmp[i];
	}

	Z_Free(tmp);
}

static void K_LineOptimize(void)
{
	INT32 step, i;
	float topspeed = K_LineRefTopSpeed();

	for (step = LINE_LEVELS; step >= LINE_FINE; step /= 2)
	{
		K_LineRelax(step, topspeed);

		if (step == LINE_FINE)
			break;

		// Start the next level's new samples halfway between this level's.
		for (i = step/2; i < numline; i += step)
		{
			linept_t *p = &line[i];
			p->off = (line[K_LineWrap(i - step/2)].off + line[K_LineWrap(i + step/2)].off) / 2.0f;
			if (p->off > p->hi)
				p->off = p->hi;
			if (p->off < p->lo)
				p->off = p->lo;
		}
	}

#if LINE_OFFSMOOTH
	K_LineSmoothOffsets();
#endif

	// The finest level is LINE_FINE samples apart: below that, the spine
	// still carries the grid's noise. The samples in between are placed on
	// a cubic Bezier curve through the optimised ones.
	for (i = 0; i < numline; i += LINE_FINE)
		K_LinePos(i, &line[i].x, &line[i].y);

	// Cubic Bezier segments between the optimised samples. The handle at
	// each sample points along the direction between its neighbours and is a
	// third of the distance to the sample it leads toward, so uneven spacing
	// can't make the curve overshoot or loop (a uniform Catmull-Rom spline,
	// the same curve for even spacing, does).
	for (i = 0; i < numline; i += LINE_FINE)
	{
		const linept_t *p0 = &line[K_LineWrap(i - LINE_FINE)], *p1 = &line[i];
		const linept_t *p2 = &line[K_LineWrap(i + LINE_FINE)], *p3 = &line[K_LineWrap(i + 2*LINE_FINE)];
		float chord = (float)hypot(p2->x - p1->x, p2->y - p1->y);
		float t1x = p2->x - p0->x, t1y = p2->y - p0->y, t2x = p3->x - p1->x, t2y = p3->y - p1->y;
		float l1 = (float)hypot(t1x, t1y), l2 = (float)hypot(t2x, t2y);
		float b1x, b1y, b2x, b2y;
		INT32 j;

		if (l1 > 0.0f) { t1x /= l1; t1y /= l1; }
		if (l2 > 0.0f) { t2x /= l2; t2y /= l2; }
		b1x = p1->x + t1x * chord / 3.0f;
		b1y = p1->y + t1y * chord / 3.0f;
		b2x = p2->x - t2x * chord / 3.0f;
		b2y = p2->y - t2y * chord / 3.0f;

		for (j = 1; j < LINE_FINE; j++)
		{
			float t = (float)j / LINE_FINE, u = 1.0f - t;
			float c0 = u*u*u, c1 = 3.0f*u*u*t, c2 = 3.0f*u*t*t, c3 = t*t*t;
			linept_t *q = &line[K_LineWrap(i + j)];

			q->x = c0*p1->x + c1*b1x + c2*b2x + c3*p2->x;
			q->y = c0*p1->y + c1*b1y + c2*b2y + c3*p2->y;
			// keep 'off' meaningful for the dump and debug output
			q->off = (q->x - q->cx) * q->nx + (q->y - q->cy) * q->ny;
		}
	}
}

// The line must still pass through every checkpoint gate the spine passes
// through, or the bots would miss a checkpoint and their laps wouldn't
// count. Where it misses one, keep that stretch on the spine and relax again.
// Returns the number of gates that were missed.
static INT32 K_LineCheckGates(void)
{
	INT32 *spinegate = Z_Malloc(numline * sizeof (INT32), PU_STATIC, NULL);
	INT32 k, j, missed = 0;

	for (k = 0; k < numline; k++)
		spinegate[k] = K_BotNavGateAt(FLOAT_TO_FIXED(line[k].cx), FLOAT_TO_FIXED(line[k].cy), line[k].z);

	for (k = 0; k < numline; k++)
	{
		INT32 g = spinegate[k], end;
		boolean found = false;

		// Only at the first sample of each stretch of spine inside a gate.
		if (g < 0 || spinegate[K_LineWrap(k - 1)] == g)
			continue;

		for (end = k; end < k + numline - 1 && spinegate[K_LineWrap(end + 1)] == g; end++)
			;

		// Does the line touch the gate along that stretch (or a little around it)?
		for (j = k - 2*LINE_FINE; j <= end + 2*LINE_FINE && !found; j++)
		{
			INT32 w = K_LineWrap(j);
			found = (K_BotNavGateAt(FLOAT_TO_FIXED(line[w].x), FLOAT_TO_FIXED(line[w].y), line[w].z) == g);
		}

		if (found)
			continue;

		missed++;
		for (j = k; j <= end; j++)
			line[K_LineWrap(j)].lo = line[K_LineWrap(j)].hi = 0.0f;
	}

	Z_Free(spinegate);
	return missed;
}

static void K_LineCurvature(void)
{
	INT32 k;
	float *raw = Z_Malloc(numline * sizeof (float), PU_STATIC, NULL);

	for (k = 0; k < numline; k++)
	{
		const linept_t *a = &line[K_LineWrap(k - LINE_CURVSPAN)], *p = &line[k], *b = &line[K_LineWrap(k + LINE_CURVSPAN)];

		raw[k] = K_LineMenger(a->x, a->y, p->x, p->y, b->x, b->y);
		line[k].seg = (float)hypot(line[K_LineWrap(k + 1)].x - p->x, line[K_LineWrap(k + 1)].y - p->y);
	}

	for (k = 0; k < numline; k++)
		line[k].curv = (raw[K_LineWrap(k - 1)] + raw[k] + raw[K_LineWrap(k + 1)]) / 3.0f;

	Z_Free(raw);
}

// Crests (MAP02, before checkpoint 10): where the road stops rising, a fast
// kart leaves the ground (a slope launch keeps its speed along the slope,
// P_SlopeLaunch) and flies straight on its momentum. Before a turn, it then
// sails off the road. Over a crest with vertical curvature kv (the slope
// dropping by kv per unit), the ground falls away faster than gravity
// pulls the kart down above v = sqrt(g / kv). That limit applies only where
// the line turns more than LINE_CRESTTURN within LINE_CRESTLOOK after the
// crest: flying straight on a straight is harmless.
static void K_LineCrests(void)
{
	INT32 k, j;
	float g = FIXED_TO_FLOAT(FixedMul(gravity, mapobjectscale)), sc = K_LineScale();
	float ledge = LINE_CRESTLEDGE * sc;

	for (k = 0; k < numline; k++)
	{
		const linept_t *a = &line[K_LineWrap(k - LINE_CRESTSPAN)], *p = &line[k], *b = &line[K_LineWrap(k + LINE_CRESTSPAN)];
		float d1 = 0.0f, d2 = 0.0f, za = FIXED_TO_FLOAT(a->z), zp = FIXED_TO_FLOAT(p->z), zb = FIXED_TO_FLOAT(b->z);
		float kv, turn = 0.0f, dist = 0.0f;
		boolean skip = false;

		line[k].crestv = 0.0f;

		for (j = -LINE_CRESTSPAN; j < LINE_CRESTSPAN; j++)
		{
			const linept_t *q = &line[K_LineWrap(k + j)], *r = &line[K_LineWrap(k + j + 1)];
			if (q->jump || abs(r->z - q->z) > FLOAT_TO_FIXED(ledge))
				skip = true; // a jump or a ledge, not a crest of the road
			if (j < 0)
				d1 += q->seg;
			else
				d2 += q->seg;
		}
		if (skip || d1 <= 0.0f || d2 <= 0.0f)
			continue;

		kv = ((zp - za) / d1 - (zb - zp) / d2) / ((d1 + d2) / 2.0f);
		if (kv <= 0.0f)
			continue;

		for (j = k; dist < LINE_CRESTLOOK * sc; j = K_LineWrap(j + 1))
		{
			turn += line[j].curv * line[j].seg;
			dist += line[j].seg;
		}
		if (fabsf(turn) < LINE_CRESTTURN)
			continue;

		line[k].crestv = sqrtf(g / kv);
	}
}

static void K_BotLineBuild(void)
{
	precise_t start = I_GetPreciseTime();
	UINT64 precision = I_GetPrecisePrecision();
	botnavpt_t *pts = NULL;
	INT32 npts, k, round, missed = 0, blocked = 0, pinned = 0, flips = 0;
	float closegap = 0.0f, minw = 1e9f, maxw = 0.0f;

	K_BotLineReset();
	linebuilt = true;
	linefailed = true;

	npts = K_BotNavLapPath(&pts);
	if (npts < 3)
	{
		if (pts)
			Z_Free(pts);
		CONS_Printf("Bot racing line: no lap path\n");
		return;
	}

	closegap = FIXED_TO_FLOAT(P_AproxDistance(pts[npts-1].x - pts[0].x, pts[npts-1].y - pts[0].y));

	if (!K_LineResample(pts, npts))
	{
		Z_Free(pts);
		if (line)
			Z_Free(line);
		line = NULL;
		numline = 0;
		CONS_Printf("Bot racing line: lap too short\n");
		return;
	}
	Z_Free(pts);

	K_LineCorridor();

	for (round = 0; round < 4; round++)
	{
		K_LineOptimize();
		missed = K_LineCheckGates();
		if (!missed)
			break;
	}

	K_LineCurvature();

	// The line's own surface height (it can be far to the side of the spine,
	// on a sloped road). Used to place bots on the right layer.
	for (k = 0; k < numline; k++)
	{
		fixed_t z = line[k].z;
		if (K_BotNavSurfaceZ(FLOAT_TO_FIXED(line[k].x), FLOAT_TO_FIXED(line[k].y), &z))
			line[k].z = z;
	}

	K_LineCrests();

	linelength = 0.0f;
	for (k = 0; k < numline; k++)
	{
		linept_t *p = &line[k];
		const linept_t *n = &line[K_LineWrap(k + 1)];

		linelength += p->seg;
		if (p->nx * n->nx + p->ny * n->ny < 0.7f)
			flips++; // the spine turns too sharply here for its normals
		if (p->lo >= p->hi)
			pinned++;
		else
		{
			minw = min(minw, p->hi - p->lo);
			maxw = max(maxw, p->hi - p->lo);
		}

		// Every step of the line should be driveable (it can cut a corner
		// between two samples). Jumps aren't driveable by definition.
		if (!p->jump && !n->jump && !K_BotNavTrace(FLOAT_TO_FIXED(p->x), FLOAT_TO_FIXED(p->y), p->z,
			FLOAT_TO_FIXED(n->x), FLOAT_TO_FIXED(n->y)))
		{
			if (cv_botdebug.value >= 1 && blocked < 8)
				CONS_Printf("Bot racing line: blocked step at sample %d (%.0f,%.0f)\n", k, p->x, p->y);
			blocked++;
		}
	}

	linefailed = false;

	CONS_Printf("Bot racing line: %d samples, %.0f units (spine %.0f), %d pinned, usable width %.0f to %.0f, "
		"%d blocked steps, %d normal flips, %d gates re-pinned, closing gap %.0f, %.1f ms\n",
		numline, linelength, numline * LINE_SPACING * K_LineScale(), pinned,
		pinned < numline ? minw : 0.0f, maxw, blocked, flips, missed, closegap,
		(double)(I_GetPreciseTime() - start) * 1000.0 / (double)precision);
}

// ---------------------------------------------------------------------------
// Following
// ---------------------------------------------------------------------------

// Fastest speed (units/tic) a kart can hold on a curve of curvature 'curv'.
// K_GetKartTurnValue scales the full turn (KART_FULLTURN, in angle units
// >> 16 per tic) by (3T - v) / (3T + weight), with T the kart's top speed
// in whole units. A curve needs a turn rate of v * curv radians per tic, so
// the limit is v * curv = grip * A * (3T - v) / (3T + w), solved for v.
static float K_LineCornerSpeed(float curv, float topspeed, float weight)
{
	const float a = LINE_GRIP * KART_FULLTURN * 2.0f * (float)M_PI / 65536.0f;
	float t3 = 3.0f * topspeed;
	float v = a * t3 / (fabsf(curv) * (t3 + weight) + a);

	// The travel direction turns toward the facing by at most
	// (1 - friction) sin(angle between them) radians per tic
	// (K_MomentumToFacing), so without drifting the kart cannot follow a
	// curve faster than v * curv = (1 - friction) * sin(limit angle).
	// Measured on MAP01: the turning model alone sends bots into the walls
	// of its tight corners.
	if (cv_botlineslip.value > 0 && fabsf(curv) > 1e-6f)
	{
		float vs = (cv_botlineslip.value / 100.0f) * (1.0f - (float)ORIG_FRICTION / 65536.0f) / fabsf(curv);
		if (vs < v)
			v = vs;
	}

	return v;
}

// Nearest sample to (x,y,z) on the right layer, searching [from, from+count).
static INT32 K_LineNearest(float x, float y, fixed_t z, INT32 from, INT32 count, float *bestdist)
{
	INT32 j, best = -1;
	float bestd2 = 1e30f, sc = K_LineScale();
	fixed_t below = FLOAT_TO_FIXED(LINE_ZBELOW * sc), above = FLOAT_TO_FIXED(LINE_ZABOVE * sc);

	for (j = 0; j < count; j++)
	{
		INT32 k = K_LineWrap(from + j);
		float dx, dy, d2;

		if (z < line[k].z - below || z > line[k].z + above)
			continue;

		dx = line[k].x - x;
		dy = line[k].y - y;
		d2 = dx*dx + dy*dy;
		if (d2 < bestd2)
		{
			bestd2 = d2;
			best = k;
		}
	}

	*bestdist = (best >= 0) ? sqrtf(bestd2) : 1e30f;
	return best;
}


// ---------------------------------------------------------------------------
// Dynamic avoidance
// ---------------------------------------------------------------------------
//
// The racing line is planned from the map's geometry, so it can't know about
// what that geometry hides (a fence the sectors don't show, an object
// placed in the middle of the road). The bot follows the line until the
// stretch just ahead is blocked, then moves its aim sideways by the smallest
// amount that clears it, and lets that go again once the obstacle is
// passed. Obstacles come from two places, both read-only: solid things
// found through the blockmap, and the spots where bots hit a wall (the
// kart bounces: whatever the data says, something is there).

#define AVOID_CLEAR    24.0f   // room kept beyond the kart's radius
#define AVOID_STEP     48.0f   // sideways shifts tried, in steps of this
#define AVOID_MAXSHIFT 480.0f
#define AVOID_RATE     10.0f   // shift change per tic
#define AVOID_MEMRADIUS 72.0f  // what a recorded wall hit blocks

static mobj_t *avoidself;
static float avoidx, avoidy, avoidr;
static fixed_t avoidz;
static boolean avoidhit;

static boolean PIT_LineAvoid(mobj_t *thing)
{
	float r;

	if (thing == avoidself || thing->player)
		return true;
	if (!(thing->flags & MF_SOLID) || (thing->flags & (MF_SPECIAL|MF_NOCLIP|MF_NOCLIPTHING|MF_MISSILE)))
		return true;
	if (thing->z >= avoidz + mobjinfo[MT_PLAYER].height || thing->z + thing->height <= avoidz)
		return true;

	r = FIXED_TO_FLOAT(thing->radius) + avoidr;
	if ((float)hypot(FIXED_TO_FLOAT(thing->x) - avoidx, FIXED_TO_FLOAT(thing->y) - avoidy) < r)
		avoidhit = true;
	return !avoidhit;
}

// Would a kart standing at (x, y, z) touch something?
static boolean K_LineBlockedAt(mobj_t *self, float x, float y, fixed_t z, float sc)
{
	INT32 i, bx, by, xl, xh, yl, yh;
	float kr = FIXED_TO_FLOAT(mobjinfo[MT_PLAYER].radius) * sc + AVOID_CLEAR * sc;

	for (i = 0; i < numavoidmem; i++)
		if (avoidmem[i].hits && abs(z - avoidmem[i].z) < 64*FRACUNIT
			&& hypotf(avoidmem[i].x - x, avoidmem[i].y - y) < AVOID_MEMRADIUS * sc + kr * 0.5f)
			return true;

	avoidself = self;
	avoidx = x;
	avoidy = y;
	avoidz = z;
	avoidhit = false;
	avoidr = kr;

	// The blockmap holds things by their position only: widen by the
	// biggest radius anything solid is likely to have.
	{
		fixed_t reach = FLOAT_TO_FIXED(kr) + 128*FRACUNIT;
		xl = (INT32)((unsigned)(FLOAT_TO_FIXED(x) - reach - bmaporgx) >> MAPBLOCKSHIFT);
		xh = (INT32)((unsigned)(FLOAT_TO_FIXED(x) + reach - bmaporgx) >> MAPBLOCKSHIFT);
		yl = (INT32)((unsigned)(FLOAT_TO_FIXED(y) - reach - bmaporgy) >> MAPBLOCKSHIFT);
		yh = (INT32)((unsigned)(FLOAT_TO_FIXED(y) + reach - bmaporgy) >> MAPBLOCKSHIFT);
	}
	if (xl < 0) xl = 0;
	if (yl < 0) yl = 0;
	if (xh >= bmapwidth) xh = bmapwidth - 1;
	if (yh >= bmapheight) yh = bmapheight - 1;

	for (by = yl; by <= yh; by++)
		for (bx = xl; bx <= xh; bx++)
			if (!P_BlockThingsIterator(bx, by, PIT_LineAvoid))
				return true;
	return avoidhit;
}

// A bot hit a wall at the spot just ahead of it: remember it.
void K_BotLineNoteHit(player_t *player)
{
	mobj_t *mo = player->mo;
	float x, y, sc = K_LineScale();
	INT32 i;

	if (!mo)
		return;

	x = FIXED_TO_FLOAT(mo->x + FixedMul(mo->radius, FINECOSINE(mo->angle >> ANGLETOFINESHIFT)));
	y = FIXED_TO_FLOAT(mo->y + FixedMul(mo->radius, FINESINE(mo->angle >> ANGLETOFINESHIFT)));

	for (i = 0; i < numavoidmem; i++)
		if (hypotf(avoidmem[i].x - x, avoidmem[i].y - y) < AVOID_MEMRADIUS * sc)
		{
			if (avoidmem[i].hits < 255)
				avoidmem[i].hits++;
			return;
		}

	if (numavoidmem < AVOID_MEM)
	{
		avoidmem[numavoidmem].x = x;
		avoidmem[numavoidmem].y = y;
		avoidmem[numavoidmem].z = mo->z;
		avoidmem[numavoidmem].hits = 1;
		numavoidmem++;
	}
}

// The sideways shift (left positive) that takes the line, from sample k on
// for 'ahead' units, clear of obstacles; 0 when it is clear already, and
// *blocked says whether anything is in the way at all.
static float K_LineAvoid(player_t *player, INT32 k, float ahead, float sc, boolean *blocked)
{
	INT32 pnum = (INT32)(player - players);
	INT32 n = (INT32)(ahead / (LINE_SPACING * sc)) + 1, i, first = -1, last = -1, s, tries;
	float best = 0.0f;
	const SINT8 pref = avoidside[pnum];

	*blocked = false;

	for (i = 0; i < n; i++)
	{
		const linept_t *p = &line[K_LineWrap(k + i)];

		if (p->jump)
			break; // airborne: nothing to steer around
		if (K_LineBlockedAt(player->mo, p->x, p->y, p->z, sc))
		{
			if (first < 0)
				first = i;
			last = i;
		}
	}

	if (first < 0)
		return 0.0f;
	*blocked = true;

	// Smallest shift that clears every blocked sample (and one either side,
	// for the kart's length), within the road.
	for (tries = 1; tries <= (INT32)(AVOID_MAXSHIFT / AVOID_STEP); tries++)
	for (s = 0; s < 2; s++)
	{
		INT32 sign = ((s == 0) == (pref >= 0)) ? 1 : -1;
		float shift = sign * tries * AVOID_STEP * sc;
		boolean ok = true;

		for (i = max(first - 1, 0); i <= last + 1 && ok; i++)
		{
			const linept_t *p = &line[K_LineWrap(k + i)];
			float o = shift + p->off; // offset from the spine

			if (o < p->lo + 24.0f * sc || o > p->hi - 24.0f * sc)
				ok = false;
			else if (K_LineBlockedAt(player->mo, p->x + p->nx * shift, p->y + p->ny * shift, p->z, sc))
				ok = false;
		}
		if (ok)
		{
			best = shift;
			avoidside[pnum] = (SINT8)sign;
			return best;
		}
	}
	return 0.0f; // nowhere to go: the stall handling gets it
}

boolean K_BotLineSteer(player_t *player, fixed_t *tx, fixed_t *ty, fixed_t *speed)
{
	INT32 pnum = (INT32)(player - players);
	mobj_t *mo = player->mo;
	float x, y, dist, sc, v, look, togo, t, segx, segy, seglen, facing, linedir, diff, vt, d;
	float topspeed, weight;

	botline_straight[pnum] = false; // set again below when on the line
	INT32 k, j, next;

	if (!mo || !K_BotNavReady())
		return false;

	if (!linebuilt)
		K_BotLineBuild();

	if (linefailed)
		return false;

	sc = K_LineScale();
	x = FIXED_TO_FLOAT(mo->x);
	y = FIXED_TO_FLOAT(mo->y);

	// Where on the line: near last tic's sample, else anywhere (respawned,
	// knocked away, or first time).
	k = -1;
	dist = 1e30f;
	if (lineplayer[pnum].idx >= 0)
		k = K_LineNearest(x, y, mo->z, lineplayer[pnum].idx - 8, 48, &dist);
	if (k < 0 || dist > LINE_JOIN * sc)
	{
		float gd;
		INT32 g = K_LineNearest(x, y, mo->z, 0, numline, &gd);
		if (g >= 0 && gd < dist)
		{
			k = g;
			dist = gd;
		}
	}

	lineplayer[pnum].idx = k;
	if (k < 0)
	{
		lineplayer[pnum].on = false;
		return false;
	}

	// Facing along the line?
	next = K_LineWrap(k + 1);
	linedir = (float)atan2(line[next].y - line[k].y, line[next].x - line[k].x);
	facing = (float)((double)mo->angle * (2.0 * M_PI / 4294967296.0));
	diff = (float)fabs(remainder(facing - linedir, 2.0 * M_PI)) * 180.0f / (float)M_PI;

	if (lineplayer[pnum].on)
		lineplayer[pnum].on = (dist <= LINE_LEAVE * sc && diff <= LINE_LEAVEANGLE);
	else
		lineplayer[pnum].on = (dist <= LINE_JOIN * sc && diff <= LINE_JOINANGLE);

	if (!lineplayer[pnum].on)
		return false;

	// Project onto the segment k -> next.
	segx = line[next].x - line[k].x;
	segy = line[next].y - line[k].y;
	seglen = line[k].seg;
	t = (seglen > 0.0f) ? ((x - line[k].x) * segx + (y - line[k].y) * segy) / (seglen * seglen) : 0.0f;
	if (t < 0.0f)
		t = 0.0f;
	if (t > 1.0f)
		t = 1.0f;

	// Look ahead along the line, farther at speed.
	v = FIXED_TO_FLOAT(player->speed);
	look = (128.0f * sc) + 6.0f * v;

	// The line the kart can drive from where it is back to the ideal one: a
	// straight run at a shallow angle to a point of the line ahead, instead
	// of the sharp turn that the plain look-ahead point gives when far
	// from it. The farther off the line, the farther ahead that point (about
	// LINE_REJOIN units per unit of sideways error); the closer it gets, the
	// closer the point comes, and at the line it is the normal look-ahead.
	if (seglen > 0.0f)
	{
		float lat = fabsf((segx * (y - (line[k].y + t * segy)) - segy * (x - (line[k].x + t * segx))) / seglen);
		float rj = (lat - fabsf(avoidshift[pnum])) * LINE_REJOIN;

		if (lat > 24.0f * sc && rj > look)
		{
			// Only while the line is straight over that distance: a chord
			// across a curve would cut it.
			float dd = -t * seglen;
			INT32 jj;
			boolean straight = true;

			rj = min(rj, 1600.0f * sc);
			for (jj = k; dd < rj && straight; jj = K_LineWrap(jj + 1))
			{
				if (line[jj].jump || fabsf(line[jj].curv) * sc >= LINE_STRAIGHTCURV)
					straight = false;
				dd += line[jj].seg;
			}
			if (straight)
				look = rj;
		}
	}
	togo = look + t * seglen;
	j = k;
	while (togo > line[j].seg && togo > 0.0f)
	{
		togo -= line[j].seg;
		j = K_LineWrap(j + 1);
	}
	{
		INT32 jn = K_LineWrap(j + 1);
		float f = (line[j].seg > 0.0f) ? togo / line[j].seg : 0.0f;
		float px = line[j].x + f * (line[jn].x - line[j].x);
		float py = line[j].y + f * (line[jn].y - line[j].y);
		float nx = line[j].nx + f * (line[jn].nx - line[j].nx);
		float ny = line[j].ny + f * (line[jn].ny - line[j].ny);
		float nl = hypotf(nx, ny), want = 0.0f, dsh;
		boolean blocked = false;

		// Dynamic avoidance: aim sideways of the line while something is
		// in the way (see K_LineAvoid), letting the shift go again after.
		want = K_LineAvoid(player, k, look + 192.0f * sc + 4.0f * v, sc, &blocked);
		dsh = want - avoidshift[pnum];
		avoidshift[pnum] += max(-AVOID_RATE * sc, min(AVOID_RATE * sc, dsh));
		if (fabsf(avoidshift[pnum]) < 0.5f)
			avoidshift[pnum] = 0.0f;

		if (nl > 0.0f && avoidshift[pnum] != 0.0f)
		{
			px += nx / nl * avoidshift[pnum];
			py += ny / nl * avoidshift[pnum];
		}
		if (blocked && cv_botdebug.value == 2 && leveltime % 10 == 0)
			CONS_Printf("botavoid %d bot %d blocked ahead, shift %.0f (now %.0f)\n", (INT32)leveltime, pnum, want, avoidshift[pnum]);

		*tx = FLOAT_TO_FIXED(px);
		*ty = FLOAT_TO_FIXED(py);
	}

	// Speed: the slowest of the coming curves, plus what coasting loses on
	// the way there.
	topspeed = FIXED_TO_FLOAT(K_GetKartSpeed(player, false));
	weight = (float)player->kartweight;
	vt = 1e9f;
	d = -t * seglen;
	for (j = k; d < LINE_HORIZON * sc; j = K_LineWrap(j + 1))
	{
		if (!line[j].jump)
		{
			float lim = K_LineCornerSpeed(line[j].curv, topspeed, weight);
			if (line[j].crestv > 0.0f && line[j].crestv < lim)
				lim = line[j].crestv;
			lim += LINE_COAST * max(d, 0.0f);
			if (lim < vt)
				vt = lim;
		}
		d += line[j].seg;
	}
	*speed = FLOAT_TO_FIXED(min(vt, 200.0f * sc));

	// Is the line straight from here to well past the look-ahead point? Then
	// the bot may leave the wheel alone while it is close to the line.
	{
		float ahead = look + 6.0f * v + 256.0f * sc, dd = -t * seglen, maxcurv = 0.0f;
		INT32 jj;

		for (jj = k; dd < ahead; jj = K_LineWrap(jj + 1))
		{
			if (line[jj].jump || fabsf(line[jj].curv) > maxcurv)
				maxcurv = line[jj].jump ? 1.0f : fabsf(line[jj].curv);
			dd += line[jj].seg;
		}
		botline_straight[pnum] = (maxcurv * sc < LINE_STRAIGHTCURV) && avoidshift[pnum] == 0.0f;

		// Where the kart is against the line: the line's heading here, and
		// the signed sideways offset from it (left positive).
		botline_heading[pnum] = linedir;
		botline_lateral[pnum] = (seglen > 0.0f)
			? (segx * (y - (line[k].y + t * segy)) - segy * (x - (line[k].x + t * segx))) / seglen
			: 0.0f;
	}

	if (cv_botdebug.value == 3)
		CONS_Printf("botline %d idx %d off %.0f lo %.0f hi %.0f dist %.0f curv %.5f\n", (INT32)leveltime, k,
			line[k].off, line[k].lo, line[k].hi, dist, line[k].curv);

	if ((cv_botdebug.value == 2 || cv_botdebug.value == 3) && leveltime % TICRATE == 0)
		CONS_Printf("bot %d line idx=%d/%d off=%.0f off-line=%.0f v=%.1f vt=%.1f -> steer %d,%d\n",
			pnum, k, numline, line[k].off, dist, v, vt, *tx >> FRACBITS, *ty >> FRACBITS);

	return true;
}

// ---------------------------------------------------------------------------
// Developer dump
// ---------------------------------------------------------------------------

// Appended to the botnavdump file, one record per line:
//   linehdr <samples> <length>
//   line <k> <x> <y> <z> <spinex> <spiney> <lo> <hi> <off> <curv*1e6> <jump> <edgel> <edger> <nx> <ny>
//   (map units; lo/hi/off along the normal, left positive)
void K_BotLineDump(FILE *f)
{
	INT32 k;

	if (!linebuilt)
		K_BotLineBuild();

	if (linefailed)
		return;

	fprintf(f, "linehdr %d %.0f\n", numline, linelength);
	for (k = 0; k < numline; k++)
	{
		const linept_t *p = &line[k];
		fprintf(f, "line %d %.1f %.1f %d %.1f %.1f %.1f %.1f %.1f %.1f %d %d %d %.4f %.4f\n", k,
			p->x, p->y, p->z >> FRACBITS, p->cx, p->cy, p->lo, p->hi, p->off,
			p->curv * 1e6f, p->jump, p->edgel, p->edger, p->nx, p->ny);
	}
}


// ---------------------------------------------------------------------------
// "botdebug 4": the racing line as a heat line in the world.
// ---------------------------------------------------------------------------

// The speed the line asks for at each sample, as a fraction of the reference
// top speed: the corner limit, brought down by the braking (coasting) needed
// to reach it, the same profile K_BotLineSteer follows.
static float *lineheat = NULL;
static INT32 lineheatn = 0;

static void K_LineHeatBuild(void)
{
	float top = K_LineRefTopSpeed();
	INT32 k, pass;

	if (lineheat)
		Z_Free(lineheat);
	lineheat = Z_Malloc(numline * sizeof (float), PU_STATIC, NULL);
	lineheatn = numline;

	for (k = 0; k < numline; k++)
	{
		float lim = top;
		if (!line[k].jump)
		{
			lim = min(K_LineCornerSpeed(line[k].curv, top, 5.0f), top);
			if (line[k].crestv > 0.0f && line[k].crestv < lim)
				lim = line[k].crestv;
		}
		lineheat[k] = lim;
	}

	// Braking distance: going backwards, a sample can't be faster than the
	// next one plus what coasting loses over the distance. Twice round the
	// lap so the wrap-around settles.
	for (pass = 0; pass < 2; pass++)
		for (k = numline * 2 - 1; k >= 0; k--)
		{
			INT32 i = K_LineWrap(k), n = K_LineWrap(k + 1);
			float lim = lineheat[n] + LINE_COAST * line[i].seg;
			if (!line[i].jump && lim < lineheat[i])
				lineheat[i] = lim;
		}

	for (k = 0; k < numline; k++)
		lineheat[k] = lineheat[k] / top;
}

void K_BotLineDrawHeat(void)
{
	player_t *viewer = &players[displayplayers[0]];
	mobj_t *vmo = viewer->mo;
	INT32 k, i, first;
	float dist;

	if (!vmo || !K_BotNavReady())
		return;

	if (!linebuilt)
		K_BotLineBuild();
	if (linefailed || numline < 4)
		return;
	if (!lineheat || lineheatn != numline)
		K_LineHeatBuild();

	k = K_LineNearest(FIXED_TO_FLOAT(vmo->x), FIXED_TO_FLOAT(vmo->y), vmo->z, 0, numline, &dist);
	if (k < 0)
		return;

	first = k - 12;
	for (i = 0; i < 160; i++)
	{
		INT32 j = K_LineWrap(first + i);
		float r = lineheat[j];
		UINT8 color;
		mobj_t *dot;

		if (line[j].jump)
			color = SKINCOLOR_SAPPHIRE;
		else if (r >= 0.95f)
			color = SKINCOLOR_YELLOW;
		else if (r >= 0.75f)
			color = SKINCOLOR_GOLD;
		else if (r >= 0.5f)
			color = SKINCOLOR_ORANGE;
		else
			color = SKINCOLOR_RED;

		dot = P_SpawnMobj(FLOAT_TO_FIXED(line[j].x), FLOAT_TO_FIXED(line[j].y), line[j].z + FixedMul(12*FRACUNIT, mapobjectscale), MT_THOK);
		dot->color = color;
		dot->colorized = true;
		dot->scale = FixedMul(mapobjectscale, FRACUNIT/3);
		dot->destscale = dot->scale;
		dot->tics = 2; // gone after this tic and the next; redrawn every tic
		dot->frame = (dot->frame & ~FF_TRANSMASK) | FF_FULLBRIGHT; // opaque, so the colors read
	}
}
