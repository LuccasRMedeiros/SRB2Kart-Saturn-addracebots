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
#include "r_main.h" // R_PointToAngle2

// Phase 1 developer knob: number of bots in an offline race. How the player
// picks this (menu, range, default) is a game-design decision still open,
// see docs/RACING_BOT.md §9. Not saved to the config on purpose.
static CV_PossibleValue_t offlinebots_cons_t[] = {{0, "MIN"}, {MAXPLAYERS-1, "MAX"}, {0, NULL}};
consvar_t cv_offlinebots = {"offlinebots", "0", 0, offlinebots_cons_t, NULL, 0, NULL, NULL, 0, 0, NULL};

// Developer: prints each bot's navigation state once a second.
consvar_t cv_botdebug = {"botdebug", "Off", 0, CV_OnOff, NULL, 0, NULL, NULL, 0, 0, NULL};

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

void K_RegisterBotCvars(void)
{
	CV_RegisterVar(&cv_offlinebots);
	CV_RegisterVar(&cv_botdebug);
	COM_AddCommand("offlinerace", Command_OfflineRace_f);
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

// Phase 2b: bots follow the route from k_botnav.c toward their next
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
	fixed_t tx, ty;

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

	if (racing)
	{
		// --- steering: follow the route ---
		if (bot->reversetics == 0 && K_BotNavGetTarget(player, &tx, &ty))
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
			if (++bot->stucktics > TICRATE)
			{
				bot->stucktics = 0;
				bot->reversetics = TICRATE;
				// Back out turning hard: toward the route if there is one,
				// otherwise to a random side.
				if (K_BotNavGetTarget(player, &tx, &ty))
				{
					INT32 deg = (INT32)(R_PointToAngle2(player->mo->x, player->mo->y, tx, ty) - angle) / (INT32)ANG1;
					bot->steertarget = bot->steer = (INT16)(deg >= 0 ? KART_FULLTURN : -KART_FULLTURN);
				}
				else
					bot->steertarget = bot->steer = (INT16)(K_BotRange(0, 1) ? KART_FULLTURN : -KART_FULLTURN);
				bot->steertimer = TICRATE;
			}
		}
		else
			bot->stucktics = 0;

		// --- throttle ---
		if (bot->reversetics > 0)
		{
			bot->reversetics--;
			cmd->buttons |= BT_BRAKE;
			cmd->forwardmove = -MAXPLMOVE/2; // brake alone = reverse, as for humans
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
