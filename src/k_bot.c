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
static CV_PossibleValue_t botdebug_cons_t[] = {{0, "Off"}, {1, "Events"}, {2, "On"}, {3, "Trace"}, {4, "Heat"}, {0, NULL}};
static CV_PossibleValue_t botminimap_cons_t[] = {{0, "Off"}, {1, "On"}, {0, NULL}};
consvar_t cv_botminimap = {"botminimap", "On", 0, botminimap_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};
consvar_t cv_botdebug = {"botdebug", "Off", 0, botdebug_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};

// Developer tuning of the steering (percent of the computed lead, and the most
// the facing may lead the travel direction, in degrees). Not saved.
static CV_PossibleValue_t botsteergain_cons_t[] = {{0, "MIN"}, {400, "MAX"}, {0, NULL}};
consvar_t cv_botsteergain = {"botsteergain", "60", 0, botsteergain_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};
static CV_PossibleValue_t botlineslip_cons_t[] = {{0, "MIN"}, {400, "MAX"}, {0, NULL}};
consvar_t cv_botlineslip = {"botlineslip", "80", 0, botlineslip_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};
consvar_t cv_botsatcoast = {"botsatcoast", "On", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};
static CV_PossibleValue_t botlatol_cons_t[] = {{0, "MIN"}, {400, "MAX"}, {0, NULL}};
consvar_t cv_botlatol = {"botlatol", "40", 0, botlatol_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};
static CV_PossibleValue_t botsteerlead_cons_t[] = {{5, "MIN"}, {90, "MAX"}, {0, NULL}};
consvar_t cv_botsteerlead = {"botsteerlead", "50", 0, botsteerlead_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};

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
	tic_t noroutetics;  // consecutive tics with neither racing line nor route
	boolean wasbump;    // hit a wall last tic
	UINT16 numwalls;    // per race: wall hits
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

void K_SetPlayerAutopilot(INT32 slot, boolean on)
{
	if (on)
	{
		K_ResetBotState(slot);
		players[slot].autopilot = 1;
	}
	else
		players[slot].autopilot = 0;
}

// Developer: lets the CPU drive a player, to watch the bots from the cockpit.
// Usage: playerautopilot <n>   n = player number as shown in the player list
//        (1 = first player); the same number again gives control back.
//        playerautopilot 0     gives control back for everyone.
static void Command_PlayerAutopilot_f(void)
{
	INT32 n, i;

	if (netgame)
	{
		CONS_Alert(CONS_ERROR, "playerautopilot cannot be used in a netgame.\n");
		return;
	}

	if (COM_Argc() != 2)
	{
		CONS_Printf("playerautopilot <n>: toggle CPU control of player n (1 = first player, 0 = release all)\n");
		return;
	}

	if (gamestate != GS_LEVEL)
	{
		CONS_Printf("playerautopilot: start a map first\n");
		return;
	}

	n = atoi(COM_Argv(1));

	if (n == 0)
	{
		for (i = 0; i < MAXPLAYERS; i++)
			players[i].autopilot = 0;
		CONS_Printf("Autopilot off for all players.\n");
		return;
	}

	if (n < 0 || n > MAXPLAYERS || !playeringame[n-1])
	{
		CONS_Alert(CONS_ERROR, "playerautopilot: no player %d.\n", n);
		return;
	}

	i = n - 1;
	if (players[i].racebot)
	{
		CONS_Printf("playerautopilot: player %d is already a CPU bot.\n", n);
		return;
	}

	K_SetPlayerAutopilot(i, !players[i].autopilot);
	CONS_Printf("Autopilot %s for player %d (%s).\n", players[i].autopilot ? "ON" : "OFF", n, player_names[i]);
}

static void Command_BotNavProbe_f(void)
{
	if (gamestate != GS_LEVEL || COM_Argc() < 3)
	{
		CONS_Printf("botnavprobe <x> <y>: what the engine and the bot graph hold at a map point (in a level)\n");
		return;
	}
	K_BotNavProbe(atoi(COM_Argv(1)) << FRACBITS, atoi(COM_Argv(2)) << FRACBITS);
}

static void Command_BotNavRoute_f(void)
{
	if (gamestate != GS_LEVEL || COM_Argc() < 5)
	{
		CONS_Printf("botnavroute <x> <y> <z> <checkpoint>: the bot graph's route from a map point to a checkpoint (0 = finish)\n");
		return;
	}
	K_BotNavRoute(atoi(COM_Argv(1)) << FRACBITS, atoi(COM_Argv(2)) << FRACBITS, atoi(COM_Argv(3)) << FRACBITS, atoi(COM_Argv(4)));
}

void K_RegisterBotCvars(void)
{
	CV_RegisterVar(&cv_offlinebots);
	CV_RegisterVar(&cv_botdebug);
	CV_RegisterVar(&cv_botminimap);
	CV_RegisterVar(&cv_botsteergain);
	CV_RegisterVar(&cv_botsteerlead);
	CV_RegisterVar(&cv_botlineslip);
	CV_RegisterVar(&cv_botsatcoast);
	CV_RegisterVar(&cv_botlatol);
	COM_AddCommand("offlinerace", Command_OfflineRace_f);
	COM_AddCommand("botnavdump", Command_BotNavDump_f);
	COM_AddCommand("botnavprobe", Command_BotNavProbe_f);
	COM_AddCommand("botnavroute", Command_BotNavRoute_f);
	COM_AddCommand("playerautopilot", Command_PlayerAutopilot_f);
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
		players[i].autopilot = 0; // never survives into another session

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
#define BOT_NOROUTETICS (3*TICRATE) // with no line and no route: out of the race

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
	bot->numstalls = bot->numsetbacks = bot->numfalls = bot->numwalls = 0;
	bot->noroutetics = 0;
	bot->wasbump = false;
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
			K_BotEvent(player, "finish (+%d.%ds), stalls=%d setbacks=%d falls=%d walls=%d online=%d%%",
				seg / TICRATE, (seg % TICRATE) * 10 / TICRATE,
				bot->numstalls, bot->numsetbacks, bot->numfalls, bot->numwalls,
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

// Steering with the kart's momentum in mind (docs/RACING_BOT.md Phase 2c).
//
// Turning changes the facing at once, but the kart travels along its
// momentum, which only follows the facing through thrust against friction:
// a first-order lag of about 1 / (1 - friction) = 25 tics. Steering by the
// facing alone sends the kart sliding sideways into walls (measured on MAP01:
// 45 degrees between facing and momentum for a second at a time).
//
// So the pursuit is done on the momentum direction. Pure pursuit says the
// travel direction must turn at 2 v sin(e) / L (e = angle from the travel
// direction to the look-ahead point, L its distance). The travel direction
// turns at (facing - travel) / lag, so the facing must lead it by
// lag * 2 v sin(e) / L, and the steer just brings the facing there. On a
// straight, with the travel direction on the line, the lead is zero and the
// steer is zero: the bot steers only to enter a curve, follow it, or come
// back to the line.
#define BOT_STEERDEAD 0.6f     // degrees of facing error ignored

static boolean botsteerhold[MAXPLAYERS]; // inside the lateral tolerance last tic

static INT16 K_BotPursuitSteer(player_t *player, fixed_t tx, fixed_t ty)
{
	mobj_t *mo = player->mo;
	float sc = FIXED_TO_FLOAT(mo->scale);
	float dx = FIXED_TO_FLOAT(tx - mo->x), dy = FIXED_TO_FLOAT(ty - mo->y);
	float dist = (float)hypot(dx, dy);
	float facing = (float)((double)mo->angle * (2.0 * M_PI / 4294967296.0));
	float v = FIXED_TO_FLOAT(player->speed);
	float beta = (float)atan2(dy, dx);
	INT16 fullturn = K_GetKartTurnValue(player, KART_FULLTURN);
	float full = fullturn * 2.0f * (float)M_PI / 65536.0f; // radians per tic at full lock
	float steer, travel, e, lag, lead, want, err, look;

	if (dist < 1.0f || full <= 0.0f)
		return 0;

	// Slow (starting, after a bump): just turn toward the point, full lock
	// at 20 degrees off.
	if (v < 10.0f * sc)
	{
		float alpha = (float)remainder(beta - facing, 2.0 * M_PI);
		steer = alpha * (180.0f / (float)M_PI) * KART_FULLTURN / 20.0f;
		return (INT16)max(-(float)KART_FULLTURN, min((float)KART_FULLTURN, steer));
	}

	travel = (float)atan2(FIXED_TO_FLOAT(mo->momy), FIXED_TO_FLOAT(mo->momx));
	e = (float)remainder(beta - travel, 2.0 * M_PI);

	// A target right under the kart (a pinned jump sample, a route node
	// reached) says nothing about the direction: use a minimum distance.
	look = max(dist, 96.0f * sc + 3.0f * v);

	lag = 1.0f / (1.0f - FIXED_TO_FLOAT(mo->friction)); // tics
	lead = lag * 2.0f * v * sinf(e) / look * (cv_botsteergain.value / 100.0f); // radians
	{
		float maxlead = cv_botsteerlead.value * (float)M_PI / 180.0f;
		lead = max(-maxlead, min(maxlead, lead));
	}

	// Lateral tolerance: while the line is straight ahead, the kart is within
	// a few dozen units of it and travelling along it, leave the wheel alone.
	// (The look-ahead bearing alone cannot tell an offset from a heading
	// error.) Hysteresis: hold when well inside, release outside the full
	// tolerance or 3 degrees off the line's heading.
	{
		INT32 pnum = (INT32)(player - players);
		float lateral = fabsf(botline_lateral[pnum]);
		float tol = (float)cv_botlatol.value * sc;
		float off = fabsf((float)remainder(travel - botline_heading[pnum], 2.0 * M_PI));
		float misalign = fabsf((float)remainder(facing - travel, 2.0 * M_PI));
		const float deg = (float)M_PI / 180.0f;

		if (tol > 0.0f && botline_straight[pnum])
		{
			if (botsteerhold[pnum])
				botsteerhold[pnum] = (lateral < tol && off < 3.0f * deg && misalign < 5.0f * deg);
			else
				botsteerhold[pnum] = (lateral < tol * 0.5f && off < 1.0f * deg && misalign < 2.5f * deg);

			if (botsteerhold[pnum])
				return 0;
		}
		else
			botsteerhold[pnum] = false;
	}

	want = travel + lead;
	err = (float)remainder(want - facing, 2.0 * M_PI);

	if (fabsf(err) < BOT_STEERDEAD * (float)M_PI / 180.0f)
		return 0;

	steer = KART_FULLTURN * err / full;
	return (INT16)max(-(float)KART_FULLTURN, min((float)KART_FULLTURN, steer));
}

// "botdebug trace": one line per tic for the player's autopilot or else the
// first bot, to study how the steering behaves. mode: L = racing line,
// R = route.
static void K_BotTrace(player_t *player, botstate_t *bot, fixed_t tx, fixed_t ty, fixed_t linespeed, char mode)
{
	float fdeg, mdeg, tdeg, tdist;

	if (cv_botdebug.value != 3 || !(player->autopilot || !players[consoleplayer].autopilot))
		return;

	fdeg = (float)((double)player->mo->angle * 360.0 / 4294967296.0);
	mdeg = (float)(atan2((double)player->mo->momy, (double)player->mo->momx) * 180.0 / M_PI);
	tdeg = (float)(atan2((double)(ty - player->mo->y), (double)(tx - player->mo->x)) * 180.0 / M_PI);
	tdist = (float)hypot(FIXED_TO_FLOAT(tx - player->mo->x), FIXED_TO_FLOAT(ty - player->mo->y));
	CONS_Printf("bottrace %d bot %d pos %d,%d spd %.1f face %.1f mom %.1f tgt %.1f tdist %.0f steer %d vt %.1f %c\n",
		(INT32)leveltime, (INT32)(player - players), player->mo->x >> FRACBITS, player->mo->y >> FRACBITS,
		FIXED_TO_FLOAT(player->speed), fdeg, mdeg < 0 ? mdeg + 360.0f : mdeg, tdeg < 0 ? tdeg + 360.0f : tdeg,
		tdist, (INT32)bot->steer, FIXED_TO_FLOAT(linespeed), mode);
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

	if (!player->mo || player->spectator || (player->pflags & PF_TIMEOVER))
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

		// Wall hits (the kart bounces off a wall), counted per race.
		if (player->mo->eflags & MFE_JUSTBOUNCEDWALL)
		{
			if (!bot->wasbump)
			{
				bot->numwalls++;
				K_BotLineNoteHit(player);
				K_BotEvent(player, "wall hit, speed=%d", player->speed >> FRACBITS);
			}
			bot->wasbump = true;
		}
		else
			bot->wasbump = false;

		// --- steering: follow the racing line ---
		if (bot->reversetics == 0 && K_BotLineSteer(player, &tx, &ty, &linespeed))
		{
			online = true;
			bot->steertarget = bot->steer = K_BotPursuitSteer(player, tx, ty);
			bot->steertimer = 0;

			K_BotTrace(player, bot, tx, ty, linespeed, 'L');
		}
		// --- steering: follow the route ---
		else if (haveroute)
		{
			// Signed angle from the kart's facing to the target, in degrees.
			// Positive = target is to the left = positive steer.
			INT32 deg = (INT32)(R_PointToAngle2(player->mo->x, player->mo->y, tx, ty) - angle) / (INT32)ANG1;

			bot->steertarget = bot->steer = K_BotPursuitSteer(player, tx, ty);
			bot->steertimer = 0;
			K_BotTrace(player, bot, tx, ty, 0, 'R');
			sharpturn = (abs(deg) > 60);
		}
		// --- backing out: the steer was set by K_BotStartReverse ---
		else if (bot->reversetics > 0)
		{
			if (bot->steertimer)
				bot->steertimer--;
		}
		// --- no racing line and no route: this bot cannot finish ---
		// (No wandering: a bot that does not know where to go would only
		// hide the problem.) Same end as a racer who will not reach the
		// finish line before the countdown ends: it explodes. Not while the
		// kart is being carried or is out of control, where the route is
		// legitimately unknown for a moment.
		else
		{
			bot->steertarget = bot->steer = 0;

			if (player->kartstuff[k_respawn] || player->powers[pw_nocontrol]
				|| player->kartstuff[k_spinouttimer] || player->kartstuff[k_squishedtimer])
				bot->noroutetics = 0;
			else if (++bot->noroutetics >= BOT_NOROUTETICS)
			{
				K_BotEvent(player, "no route: out of the race");
				P_DoTimeOver(player);
				return;
			}
		}

		if (online || haveroute)
			bot->noroutetics = 0;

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
		else if (cv_botsatcoast.value && abs(bot->steer) >= (KART_FULLTURN*95)/100
			&& player->speed > 8*player->mo->scale)
		{
			// Full lock and still not enough: the corner is too fast for the
			// kart's turning (its momentum cannot follow the facing any
			// quicker). Lift off; the speed settles where less lock will do.
			cmd->forwardmove = 0;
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
