// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by Luccas Rocigno de Medeiros.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  k_bot.c
/// \brief Race bots for offline (non-netgame) sessions.
///
/// Design and rules: docs/RACING_BOT.md.
///
/// Bots are ordinary players[] slots with no network node
/// (playernode == UINT8_MAX) and player_t.racebot set. Their ticcmds are
/// written straight into players[i].cmd from G_Ticker, so demos record them
/// like any other player's, and the network layer never sees them.
///
/// Determinism: never call P_Random* here. The AI does not run during demo
/// playback, so touching the synced seed would desync replays.

#include "doomdef.h"
#include "doomstat.h"
#include "command.h"
#include "d_clisrv.h"
#include "d_net.h"
#include "i_net.h"
#include "g_game.h"
#include "m_random.h"
#include "r_things.h"
#include "k_kart.h"
#include "p_tick.h" // leveltime
#include "m_menu.h"
#include "z_zone.h"
#include "k_bot.h"
#include "k_botnav.h"
#include "k_botline.h"
#include <math.h> // pure-pursuit steering (AI-side only)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include "r_main.h" // R_PointToAngle2
#include "d_main.h" // srb2home

// Phase 1 developer knob: number of bots in an offline race. How the player
// picks this (menu, range, default) is a game-design decision still open,
// see docs/RACING_BOT.md §9. Not saved to the config on purpose.
static CV_PossibleValue_t offlinebots_cons_t[] = {{0, "MIN"}, {MAXPLAYERS-1, "MAX"}, {0, NULL}};
consvar_t cv_offlinebots = {"offlinebots", "0", 0, offlinebots_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};

// Developer: "events" prints race events (checkpoints, laps, finish, stalls,
// setbacks, falls); "on" also prints each bot's navigation state once a
// second. See docs/RACING_BOT.md §8.1.
static CV_PossibleValue_t botdebug_cons_t[] = {{0, "Off"}, {1, "Events"}, {2, "On"}, {0, NULL}};
consvar_t cv_botdebug = {"botdebug", "Off", 0, botdebug_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};

static boolean offlineraceactive = false;

// ---------------------------------------------------------------------------
// AI-private state and RNG.
//
// None of this is simulation state: the AI only runs while a game is being
// played (never during demo playback), and its output is the ticcmd, which
// demos record. So it may live outside player_t and use its own RNG.
// ---------------------------------------------------------------------------

typedef struct
{
	INT16 steer;        // current steer, -KART_FULLTURN..KART_FULLTURN (positive = left)
	INT16 steertarget;  // steer being eased toward
	tic_t steertimer;   // tics until a new steer target is picked
	tic_t attacktimer;  // tics until the next item button press
	SINT8 throwdir;     // 1 forward, -1 backward, 0 neutral (held between presses)
	tic_t stucktics;    // tics spent nearly stopped while trying to drive
	tic_t reversetics;  // tics left of backing up after being stuck

	// Progress tracking (docs/RACING_BOT.md §7, Phase 2b). Progress is the
	// route distance to the current target going down. Reset whenever the
	// target, checkpoint or lap changes, and during the countdown.
	INT32 progtarget;   // target the distances below refer to
	INT32 progsp, proglaps;
	UINT32 bestdist;    // lowest route distance seen for this target
	tic_t stalltics;    // tics free to drive without a new bestdist
	UINT8 stallrow;     // stalls in a row with no progress in between
	boolean respawning; // k_respawn was set last tic
	boolean afterfall;  // respawned and not yet measured since
	boolean finished;
	tic_t segstart;     // leveltime when the last checkpoint or lap was passed
	UINT16 numstalls, numsetbacks, numfalls; // per race, for the summary
	tic_t racetics, linetics; // per race: tics racing, tics following the racing line
} botstate_t;

static botstate_t botstate[MAXPLAYERS];

static UINT32 botrng = 0x2545F491;

static void K_BotSeed(void)
{
	botrng = (UINT32)M_RandomKey(INT32_MAX) | 1; // never 0 for xorshift
}

// Uniform in [a, b]. xorshift32; private so it never touches P_Random's seed.
static INT32 K_BotRange(INT32 a, INT32 b)
{
	botrng ^= botrng << 13;
	botrng ^= botrng >> 17;
	botrng ^= botrng << 5;
	return a + (INT32)(botrng % (UINT32)(b - a + 1));
}

static void K_ResetBotState(INT32 slot)
{
	memset(&botstate[slot], 0, sizeof (botstate_t));
	botstate[slot].attacktimer = (tic_t)K_BotRange(TICRATE, 3*TICRATE);
	botstate[slot].progtarget = -2; // forces a reset on first measurement
	K_BotLineResetPlayer(slot);
}

// TEMPORARY developer command (Phase 1): starts an offline race without the
// menu, for testing. Does the same as Multiplayer > Offline > Start with the
// Race gametype. Remove or hide once the Offline flow is final.
// Usage: offlinerace <map>
static void Command_OfflineRace_f(void)
{
	INT32 mapnum;
	char *realmapname = NULL;

	if (COM_Argc() != 2)
	{
		CONS_Printf("offlinerace <map>: start an offline race with 'offlinebots' bots\n");
		return;
	}

	if (netgame || Playing())
	{
		CONS_Printf("offlinerace can only be used from the title screen.\n");
		return;
	}

	mapnum = G_FindMapByNameOrCode(COM_Argv(1), &realmapname);
	if (realmapname)
		Z_Free(realmapname);

	if (mapnum < 1 || mapnum > NUMMAPS || !mapheaderinfo[mapnum-1]
		|| !(mapheaderinfo[mapnum-1]->typeoflevel & TOL_RACE))
	{
		CONS_Alert(CONS_ERROR, "offlinerace: %s is not a race map.\n", COM_Argv(1));
		return;
	}

	if (demo.playback)
		G_StopDemo();

	paused = false;
	SV_StartSinglePlayerServer();
	multiplayer = true; // SV_StartSinglePlayerServer clobbers this
	K_SetOfflineRace(true);
	D_MapChange(mapnum, GT_RACE, false, true, 1, false, false);
	M_ClearMenus(true);
}

// Developer: writes the navigation grid of the current map to a file in the
// game's home folder. Usage: botnavdump [file], default botnav.txt.
static void Command_BotNavDump_f(void)
{
	if (gamestate != GS_LEVEL)
	{
		CONS_Printf("botnavdump: start a map first\n");
		return;
	}
	K_BotNavDump(va("%s" PATHSEP "%s", srb2home, COM_Argc() > 1 ? COM_Argv(1) : "botnav.txt"));
}

void K_RegisterBotCvars(void)
{
	CV_RegisterVar(&cv_offlinebots);
	CV_RegisterVar(&cv_botdebug);
	COM_AddCommand("offlinerace", Command_OfflineRace_f);
	COM_AddCommand("botnavdump", Command_BotNavDump_f);
}

void K_SetOfflineRace(boolean active)
{
	if (active && !offlineraceactive)
		K_BotSeed();
	offlineraceactive = active;
}

boolean K_OfflineRaceActive(void)
{
	return (offlineraceactive && server && !netgame);
}

// True if a network node (a human, local or remote) owns or is about to own
// this slot. SV_AddWaitingPlayers assigns slots through these arrays before
// playeringame is updated, so playeringame alone is not enough.
static boolean K_SlotHasNode(INT32 slot)
{
	INT32 n;

	for (n = 0; n < MAXNETNODES; n++)
	{
		if (nodetoplayer[n] == slot || nodetoplayer2[n] == slot
			|| nodetoplayer3[n] == slot || nodetoplayer4[n] == slot)
			return true;
	}

	return false;
}

// Bots fill slots from the top down, so the low slots stay free for local
// splitscreen players.
static INT32 K_FindFreeBotSlot(void)
{
	INT32 i;

	for (i = MAXPLAYERS-1; i >= 0; i--)
	{
		if (!playeringame[i] && !K_SlotHasNode(i))
			return i;
	}

	return -1;
}

// Placeholder: which characters and colors bots use is game design
// (docs/RACING_BOT.md §9). For now, a random skin in its preferred color.
static void K_PickBotLook(INT32 *skin, UINT8 *color)
{
	*skin = M_RandomKey(numskins);
	*color = skins[*skin].prefcolor;

	if (*color == SKINCOLOR_NONE || *color >= MAXSKINCOLORS)
		*color = SKINCOLOR_GREEN;
}

// Mirrors Got_AddPlayer (d_clisrv.c) without the network node bookkeeping.
static void K_AddRaceBot(INT32 slot)
{
	INT32 skin;
	UINT8 color;

	K_PickBotLook(&skin, &color);

	CL_ClearPlayer(slot);
	playeringame[slot] = true;
	G_AddPlayer(slot);

	if (slot+1 > doomcom->numslots)
		doomcom->numslots = (INT16)(slot+1);

	playernode[slot] = UINT8_MAX;
	players[slot].splitscreenindex = 0;
	players[slot].racebot = 1;
	K_ResetBotState(slot);

	SetPlayerSkinByNum(slot, skin);
	players[slot].skincolor = color;
	strlcpy(player_names[slot], skins[skin].realname, sizeof player_names[slot]);
}

void K_ClearRaceBots(void)
{
	INT32 i;

	K_BotNavReset(); // free the current map's route data

	for (i = 0; i < MAXPLAYERS; i++)
	{
		if (!players[i].racebot)
			continue;

		if (playeringame[i])
		{
			CL_ClearPlayer(i); // frees the mobj and zeroes the slot
			playeringame[i] = false;
			playernode[i] = UINT8_MAX;
			sprintf(player_names[i], "Player %d", i + 1);
		}
		else
			players[i].racebot = 0;
	}
}

void K_UpdateRaceBots(void)
{
	INT32 i, wanted, have = 0;

	if (demo.playback || !K_OfflineRaceActive())
		return;

	wanted = min(cv_offlinebots.value, MAXPLAYERS - (splitscreen + 1));

	// Race only for now: the offline menu also offers Battle, which these
	// bots know nothing about. Whether bots ever join Battle is game design.
	if (!G_RaceGametype())
		wanted = 0;

	for (i = 0; i < MAXPLAYERS; i++)
	{
		if (playeringame[i] && players[i].racebot)
			have++;
	}

	// Too many: drop from the lowest slots first.
	for (i = 0; i < MAXPLAYERS && have > wanted; i++)
	{
		if (playeringame[i] && players[i].racebot)
		{
			CL_RemovePlayer(i, KR_LEAVE);
			have--;
		}
	}

	// Too few: add from the top down.
	while (have < wanted)
	{
		INT32 slot = K_FindFreeBotSlot();

		if (slot < 0)
			break;

		K_AddRaceBot(slot);
		have++;
	}
}

// ---------------------------------------------------------------------------
// Progress tracking (docs/RACING_BOT.md §7, Phase 2b, step 1).
//
// A stall is BOT_STALLTICS of driving freely without getting closer to the
// target along the route; the bot then backs out. A setback is the route
// distance jumping up by more than BOT_SETBACK (e.g. knocked back, or wrong
// way). Falls (Lakitu respawns) are reported on their own. All of them are
// printed with "botdebug events" and counted for the summary at the finish,
// so a console log tells where bots lose time.
// ---------------------------------------------------------------------------

#define BOT_STALLTICS (3*TICRATE)
#define BOT_SETBACK   300 // route cost, about 30 cells

static void K_BotEvent(player_t *player, const char *fmt, ...)
{
	va_list argptr;
	char msg[200];
	INT32 t = (INT32)leveltime - (INT32)starttime;

	if (cv_botdebug.value < 1)
		return;

	va_start(argptr, fmt);
	vsnprintf(msg, sizeof msg, fmt, argptr);
	va_end(argptr);

	if (t < 0)
		t = 0;
	CONS_Printf("botev %3d.%ds bot %d (%s) @%d,%d sp=%d lap=%d: %s\n",
		t / TICRATE, (t % TICRATE) * 10 / TICRATE,
		(INT32)(player - players), player_names[player - players],
		player->mo ? player->mo->x >> FRACBITS : 0, player->mo ? player->mo->y >> FRACBITS : 0,
		player->starpostnum, player->laps, msg);
}

static void K_BotResetProgress(player_t *player, botstate_t *bot)
{
	bot->progtarget = -2;
	bot->progsp = player->starpostnum;
	bot->proglaps = player->laps;
	bot->bestdist = UINT32_MAX;
	bot->stalltics = 0;
	bot->stallrow = 0;
	bot->respawning = bot->afterfall = bot->finished = false;
	bot->segstart = starttime;
	bot->numstalls = bot->numsetbacks = bot->numfalls = 0;
	bot->racetics = bot->linetics = 0;
}

// Called every racing tic, after the steering query. Returns true when the
// bot has just stalled and should back out.
static boolean K_BotTrackProgress(player_t *player, botstate_t *bot)
{
	INT32 target, node;
	UINT32 dist;

	// Ticcmds are still built while the race ends and during the
	// intermission, with leveltime frozen; there is nothing to measure.
	if (gamestate != GS_LEVEL)
		return false;

	if (player->exiting)
	{
		if (!bot->finished)
		{
			INT32 seg = (INT32)(leveltime - bot->segstart);
			bot->finished = true;
			K_BotEvent(player, "finish (+%d.%ds), stalls=%d setbacks=%d falls=%d online=%d%%",
				seg / TICRATE, (seg % TICRATE) * 10 / TICRATE,
				bot->numstalls, bot->numsetbacks, bot->numfalls,
				bot->racetics ? (INT32)(bot->linetics * 100 / bot->racetics) : 0);
		}
		return false;
	}

	// Falling into a pit: Lakitu carries the bot back to its last checkpoint.
	// Nothing to measure until it drives again.
	if (player->kartstuff[k_respawn])
	{
		if (!bot->respawning)
		{
			bot->numfalls++;
			K_BotEvent(player, "fall (respawn)");
		}
		bot->respawning = bot->afterfall = true;
		return false;
	}
	bot->respawning = false;

	if (player->laps != bot->proglaps || player->starpostnum != bot->progsp)
	{
		// With the time since the previous checkpoint, so slow sections show
		// up even when the bot never stalls outright.
		INT32 seg = (INT32)(leveltime - bot->segstart);
		if (player->laps != bot->proglaps)
			K_BotEvent(player, "lap %d done (+%d.%ds)", player->laps, seg / TICRATE, (seg % TICRATE) * 10 / TICRATE);
		else
			K_BotEvent(player, "checkpoint %d (+%d.%ds)", player->starpostnum, seg / TICRATE, (seg % TICRATE) * 10 / TICRATE);
		bot->segstart = leveltime;
		bot->progsp = player->starpostnum;
		bot->proglaps = player->laps;
		bot->progtarget = -2;
	}

	dist = K_BotNavProgress(player, &target, &node);

	// New target: start measuring from here.
	if (target != bot->progtarget)
	{
		bot->progtarget = target;
		bot->bestdist = dist;
		bot->stalltics = 0;
		bot->stallrow = 0;
		bot->afterfall = false;
		return false;
	}

	if (dist != UINT32_MAX)
	{
		boolean afterfall = bot->afterfall;
		bot->afterfall = false;

		if (bot->bestdist == UINT32_MAX || dist < bot->bestdist)
		{
			bot->bestdist = dist;
			bot->stalltics = 0;
			bot->stallrow = 0;
			return false;
		}

		if (dist > bot->bestdist + BOT_SETBACK)
		{
			// After a fall the loss is expected and already reported.
			if (!afterfall)
			{
				bot->numsetbacks++;
				K_BotEvent(player, "setback, target=%d dist %u -> %u",
					target, bot->bestdist, dist);
			}
			bot->bestdist = dist;
			bot->stalltics = 0;
			return false;
		}
	}

	// Only count time the bot could have spent driving.
	if (bot->reversetics
		|| player->kartstuff[k_spinouttimer]
		|| player->kartstuff[k_squishedtimer]
		|| player->powers[pw_nocontrol])
		return false;

	if (++bot->stalltics < BOT_STALLTICS)
		return false;

	bot->stalltics = 0;
	if (bot->stallrow < UINT8_MAX)
		bot->stallrow++;
	bot->numstalls++;
	K_BotEvent(player, "stall #%d in a row, target=%d node=%d best=%u now=%u speed=%d",
		bot->stallrow, target, node, bot->bestdist, dist, player->speed >> FRACBITS);
	return true;
}

// Back up for 'tics' at full lock: toward the route (or a random side if
// there is none), or away from it when 'flip' is set.
static void K_BotStartReverse(player_t *player, botstate_t *bot, tic_t tics, boolean flip)
{
	fixed_t tx, ty;
	INT16 side;

	bot->stucktics = 0;
	bot->reversetics = tics;

	if (K_BotNavGetTarget(player, &tx, &ty))
	{
		INT32 deg = (INT32)(R_PointToAngle2(player->mo->x, player->mo->y, tx, ty) - player->mo->angle) / (INT32)ANG1;
		side = (INT16)(deg >= 0 ? KART_FULLTURN : -KART_FULLTURN);
	}
	else
		side = (INT16)(K_BotRange(0, 1) ? KART_FULLTURN : -KART_FULLTURN);

	bot->steertarget = bot->steer = flip ? -side : side;
	bot->steertimer = tics;
}

// Pure pursuit (docs/RACING_BOT.md Phase 2c): the arc from the kart to the
// look-ahead point (tx,ty) on the racing line needs a curvature of
// 2 sin(alpha) / distance, so a turn rate of speed times that, in radians
// per tic. The steer is that turn rate as a fraction of what a full turn
// gives at the current speed (K_GetKartTurnValue).
#define BOT_PURSUITGAIN 1.2f // a little extra: momentum lags the facing

static INT16 K_BotPursuitSteer(player_t *player, fixed_t tx, fixed_t ty)
{
	mobj_t *mo = player->mo;
	float dx = FIXED_TO_FLOAT(tx - mo->x), dy = FIXED_TO_FLOAT(ty - mo->y);
	float dist = (float)hypot(dx, dy);
	float facing = (float)((double)mo->angle * (2.0 * M_PI / 4294967296.0));
	float alpha = (float)remainder(atan2(dy, dx) - facing, 2.0 * M_PI);
	float v = FIXED_TO_FLOAT(player->speed);
	INT16 fullturn = K_GetKartTurnValue(player, KART_FULLTURN);
	float full = fullturn * 2.0f * (float)M_PI / 65536.0f;
	float steer;

	if (dist < 1.0f || full <= 0.0f)
		return 0;

	// Slow (starting, after a bump): just turn toward the point, full lock
	// at 20 degrees off, as the route steering does.
	if (v < 10.0f * FIXED_TO_FLOAT(mo->scale))
		steer = alpha * (180.0f / (float)M_PI) * KART_FULLTURN / 20.0f;
	else
		steer = KART_FULLTURN * BOT_PURSUITGAIN * (2.0f * v * sinf(alpha) / dist) / full;

	if (steer > KART_FULLTURN)
		steer = KART_FULLTURN;
	if (steer < -KART_FULLTURN)
		steer = -KART_FULLTURN;
	return (INT16)steer;
}

// Phase 2c: on the racing line (k_botline.c), bots steer by pure pursuit
// and hold the line's speed. Off it, they follow the route from k_botnav.c toward their next
// checkpoint (or the finish line), back out when stuck, and press the item
// button at random intervals. If no route is known from where they are, they
// fall back to the Phase 2 wander steering. See docs/RACING_BOT.md §7.
//
// The output follows G_BuildTiccmd's rules (g_game.c) so the server-side turn
// clamp in P_MovePlayer treats it like a human's input.
void K_BuildBotTiccmd(player_t *player, ticcmd_t *cmd)
{
	botstate_t *bot = &botstate[player - players];
	INT16 turn;
	angle_t angle;
	boolean racing;
	boolean sharpturn = false;
	boolean online = false;
	fixed_t tx, ty, linespeed = 0;

	memset(cmd, 0, sizeof (*cmd));
	cmd->latency = 0; // G_Ticker already converted latency; 0 means no lag

	if (!player->mo || player->spectator)
	{
		cmd->angleturn = TICCMD_RECEIVED;
		return;
	}

	angle = player->mo->angle;

	// No input during the countdown: holding accelerate too early stalls the
	// kart at the start (k_boostcharge). Bots simply go when the race starts.
	racing = (leveltime >= starttime && !player->exiting);

	if (leveltime < starttime)
		K_BotResetProgress(player, bot); // every map has a countdown
	else if (player->exiting)
		K_BotTrackProgress(player, bot); // reports the finish once

	if (racing)
	{
		boolean haveroute = (bot->reversetics == 0 && K_BotNavGetTarget(player, &tx, &ty));

		// --- steering: follow the racing line ---
		if (bot->reversetics == 0 && K_BotLineSteer(player, &tx, &ty, &linespeed))
		{
			online = true;
			bot->steertarget = bot->steer = K_BotPursuitSteer(player, tx, ty);
			bot->steertimer = 0;
		}
		// --- steering: follow the route ---
		else if (haveroute)
		{
			// Signed angle from the kart's facing to the target, in degrees.
			// Positive = target is to the left = positive steer.
			INT32 deg = (INT32)(R_PointToAngle2(player->mo->x, player->mo->y, tx, ty) - angle) / (INT32)ANG1;

			// Full lock at 20 degrees off; proportional below that.
			bot->steertarget = (INT16)max(-KART_FULLTURN, min(KART_FULLTURN, deg * KART_FULLTURN / 20));
			bot->steer = bot->steertarget;
			bot->steertimer = 0;
			sharpturn = (abs(deg) > 60);
		}
		// --- steering: wander (no route known) ---
		else if (bot->steertimer == 0)
		{
			// Average of two rolls: small corrections more often than full locks.
			bot->steertarget = (INT16)((K_BotRange(-KART_FULLTURN, KART_FULLTURN)
				+ K_BotRange(-KART_FULLTURN, KART_FULLTURN)) / 2);
			bot->steertimer = (tic_t)K_BotRange(TICRATE/2, 2*TICRATE);
		}
		else
			bot->steertimer--;

		if (bot->steer < bot->steertarget)
			bot->steer = (INT16)min(bot->steer + KART_FULLTURN/8, bot->steertarget);
		else if (bot->steer > bot->steertarget)
			bot->steer = (INT16)max(bot->steer - KART_FULLTURN/8, bot->steertarget);

		// --- stuck detection: nearly stopped while free to drive ---
		if (bot->reversetics == 0
			&& !player->kartstuff[k_respawn]
			&& !player->kartstuff[k_spinouttimer]
			&& !player->kartstuff[k_squishedtimer]
			&& !player->powers[pw_nocontrol]
			&& player->speed < 4*player->mo->scale)
		{
			// Back out turning hard toward the route.
			if (++bot->stucktics > TICRATE)
				K_BotStartReverse(player, bot, TICRATE, false);
		}
		else
			bot->stucktics = 0;

		// --- progress: stalled without getting closer along the route ---
		// Moving but not progressing (rocking, crawling along a fence,
		// sliding down a slope) is missed by the speed check above. Back out
		// longer each time, and to alternating sides.
		if (K_BotTrackProgress(player, bot))
		{
			UINT8 row = min(bot->stallrow, 3);
			K_BotStartReverse(player, bot, TICRATE + (row - 1) * TICRATE/2, !(row & 1));
		}

		if (gamestate == GS_LEVEL)
		{
			bot->racetics++;
			if (online)
				bot->linetics++;
		}

		// --- throttle ---
		if (bot->reversetics > 0)
		{
			bot->reversetics--;
			cmd->buttons |= BT_BRAKE;
			cmd->forwardmove = -MAXPLMOVE/2; // brake alone = reverse, as for humans
		}
		else if (online && player->speed > linespeed + 5*player->mo->scale)
		{
			// Well over the line's speed for the coming curve: brake.
			cmd->buttons |= BT_BRAKE;
			cmd->forwardmove = -MAXPLMOVE/2;
		}
		else if (online && player->speed > linespeed + player->mo->scale)
		{
			// A little over: coast (momentum also follows the facing better).
			cmd->forwardmove = 0;
		}
		else if (sharpturn && player->speed < 10*player->mo->scale)
		{
			// Facing well away from the route while slow: rubber-burn turn
			// (accelerate + brake) to turn on the spot, as humans can.
			cmd->buttons |= BT_ACCELERATE|BT_BRAKE;
			cmd->forwardmove = MAXPLMOVE/2;
		}
		else if (sharpturn && player->speed > 25*player->mo->scale)
		{
			// Lift off for a sharp turn at speed: turning is tighter at lower
			// speed. Never when slow, or the kart rolls back down slopes.
			cmd->forwardmove = 0;
		}
		else
		{
			cmd->buttons |= BT_ACCELERATE;
			cmd->forwardmove = MAXPLMOVE;
		}

		// --- items: one-tic presses (ATTACK_IS_DOWN is edge-triggered) ---
		// This also stops the item roulette, holds bananas/orbinauts and throws
		// them on the next press.
		if (bot->attacktimer == 0)
		{
			cmd->buttons |= BT_ATTACK;
			bot->attacktimer = (tic_t)K_BotRange(TICRATE/2, 3*TICRATE);
			// Direction for the next throw. k_throwdir is read from the
			// previous tic's buttons (G_Ticker), so it is held between presses.
			bot->throwdir = (SINT8)K_BotRange(-1, 1);
		}
		else
			bot->attacktimer--;

		if (bot->throwdir > 0)
			cmd->buttons |= BT_FORWARD;
		else if (bot->throwdir < 0)
			cmd->buttons |= BT_BACKWARD;
	}

	// --- turn, as G_BuildTiccmd does it ---
	cmd->driftturn = bot->steer;
	turn = K_GetKartTurnValue(player, bot->steer);

	// No extra angle unless moving, rubber-burning, or respawning.
	if (player->speed > 0
		|| (leveltime > starttime && (cmd->buttons & BT_ACCELERATE) && (cmd->buttons & BT_BRAKE))
		|| player->kartstuff[k_respawn])
		angle += ((angle_t)turn << 16);

	cmd->angleturn = (INT16)(angle >> 16);
	cmd->angleturn |= TICCMD_RECEIVED;
}
