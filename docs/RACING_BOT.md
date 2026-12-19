# Racing bots and Offline mode

This document plans adding computer-controlled race opponents ("race bots") to
SRB2Kart Saturn. They can only be played offline, in the existing
**Multiplayer → Offline** mode. The document records what we want to build, why each decision was
made, and how the pieces fit into the engine. Anyone working on this feature,
human or agent, should read it first and keep it up to date. See
[§11 Progress log](#11-progress-log) and [§10 Decision log](#10-decision-log).

### Who decides what

- **Game design belongs to the project owner.** This covers how bots behave and
  how hard they are, which options the player sees and their defaults, menu
  layout, race flow, rewards, and anything else the player experiences.
  Agents may write proposals, marked **Proposal**, but must not treat them as
  settled or implement them as final without the owner's approval. Approved
  game-design choices are recorded in the decision log.
- **Technical design** is the engine integration, determinism, keeping online
  unchanged, and code structure. It can be decided while the work is done.
  Record each decision in the decision log with its reason.

For the pathfinding, racing line and steering algorithms as they are now, see
[§5.7](#57-algorithms-in-use). §7 is the history of how they got there.

For general engine background, see [ARCHITECTURE.md](ARCHITECTURE.md). Line
numbers in this document refer to commit `157462531` and will drift. Search for
the named function when a number no longer matches.

---

## 1. Goals and non-goals

### Goals

1. Race bots fill the grid in the existing **Multiplayer → Offline** mode
   (owner decision, 2026-12-16). There is no new main-menu entry; "Offline
   mode" in this document means that existing flow. It already supports 1 to
   4 local splitscreen players, and bots fill the remaining slots.
2. Bots that drive like players. They follow the track, drift for mini-turbos,
   use items, recover from falls, and finish laps, so positions, the scoreboard
   and the results screen work as in a real race.
3. Race options exposed to the player. Which options, their ranges and their
   defaults are game design, decided by the owner (see [§6](#6-offline-mode-user-experience)).
4. A clean, documented foundation that later work can build on, such as a cup
   or Grand Prix mode, better racing lines, or Lua access.

### Non-goals

- **No change to online multiplayer.** Hosting, joining, the network protocol,
  netgame replays, server behavior and client behavior must stay identical. See
  [§2](#2-the-hard-rule-online-is-untouched).
- No bots in Time Attack. Records, ghosts and staff replays stay human-only.
  **Known gap:** the developer command `playerautopilot` ([§8.1](#81-running-a-race-with-bots-developer-commands))
  only refuses netgames, so from reading the code it could drive a Time Attack
  run. Not tested, not fixed.
- **Proposal (owner to confirm):** no bots in Battle for the first version. The
  technical design should not prevent them.
- **Proposal (owner to confirm):** no Grand Prix or cups for the first version;
  single races, chained by the existing advance-map flow. See
  [§9](#9-open-questions).
- No reuse or repair of the legacy SRB2 follower bot (`src/b_bot.c`). See
  [§3.1](#31-the-legacy-bot-code-and-why-we-do-not-use-it).

---

## 2. The hard rule: online is untouched

All new behavior must be unreachable when `netgame` is true. Concretely:

| Must not change | Where it lives |
|---|---|
| Packet types and layouts, `PACKETVERSION` | `d_clisrv.h`, `d_clisrv.c` |
| Text command ids (`XD_*`) and their payloads | `d_netcmd.h` |
| Netsave (state sent to joining clients) | `p_saveg.c` |
| Netvar defaults and their sync | `d_netcmd.c`, `command.c` |
| Demo format of netgame replays | `g_game.c` (`G_BeginRecording`, `G_WriteDemo*`) |
| Simulation results for human-only games | everything in `p_*`, `k_*`, `g_game.c` |

Every change to shared code must fall into one of two categories. Each change
must be labeled with its category in the code comment and in the commit
message.

- **Offline-gated:** wrapped in `if (K_OfflineRaceActive())` or tests
  `player->racebot`. `K_OfflineRaceActive()` is false whenever `netgame` is
  true (see [§4.1](#41-session-state)), and `racebot` is never set online.
- **Behavior-neutral:** a guard that cannot fire for a human player. Example:
  skipping slots whose `playernode == UINT8_MAX` in `PingUpdate`. Online
  players always have a valid node, so online behavior is identical.

Anything that fits neither category needs a decision-log entry before it is
merged.

Verification is listed in [§8](#8-testing-and-verification).

**One change outside these categories:** the cvar `kartdebugcheckpoint` was
renamed to `mapdbg`, and the checkpoint debug display now also shows the map
and last checkpoint, including in Time Attack (`d_netcmd.c`, `k_kart.c`). It
is a developer display, off by default.

---

## 3. Current state

### 3.1 The legacy bot code and why we do not use it

The current bot code is the SRB2 "Tails follower" from 2007-2018. It is not a
kart racer.

- **`src/b_bot.c` and `src/b_bot.h`:** steer toward the console player's
  character, jump when blocked, and respawn next to the master. The code knows
  nothing about tracks, laps, items or drifting.
- **It never runs.** Nothing in the engine calls `B_BuildTiccmd`.
- **It can never be enabled.** `botskin` and `botingame` are only reset or read
  from save data that is itself written from `botskin`. If they were ever set,
  `D_MapChange` (`d_netcmd.c:2476`) would put the bot in player slot 1 as a fake
  second splitscreen player, which does not scale to several bots.
- **`player_t.bot` breaks a race bot.** Gameplay code treats `bot` as "sidekick,
  not a real player":

  | Location | Effect on a bot |
  |---|---|
  | `p_inter.c:988` | Starpost pickup ignored. Sector starposts go through the same code (`p_spec.c:3606`). The bot can never complete a lap. |
  | `p_spec.c:3404` | Sector linedef executors not triggered, including "Race Lap". |
  | `p_user.c:2828`, `p_user.c:4459` | No normal respawn. Respawn waits on `B_CheckRespawn` follower logic. |
  | `g_game.c:2664` | `G_DoReborn` teleports the bot next to the console player (`B_RespawnBot`). |
  | `p_user.c:4622` | Ignored by `cv_playersforexit`. |
  | `p_user.c:431`, `p_user.c:471`, `p_inter.c:110` | Rings and points redirected to the console player. |
  | `p_mobj.c`, `p_enemy.c` | Ignored by enemy targeting. |

**Decision:** add a new field, `player_t.racebot`, and never set `bot`. The
legacy code stays untouched for now. It is compiled, dead and harmless.
Removing it is a separate cleanup ([§9](#9-open-questions)).

### 3.2 Local game modes today

| Mode | Entry | `netgame` | `multiplayer` | `modeattacking` |
|---|---|---|---|---|
| Time Attack | `M_ChooseTimeAttack` (`m_menu.c:9257`) → `G_DeferedInitNew` | 0 | 0 | `ATTACKING_RECORD` |
| Offline server (splitscreen or alone) | Multiplayer → Offline → `M_StartServer` (`m_menu.c:10129`) | 0 | 1 | `ATTACKING_NONE` |
| Online host | `M_StartServer` | 1 | 1 | `ATTACKING_NONE` |

The offline server path gives us almost everything a bot race needs, for free:

- the position HUD and mini-rankings;
- the tab scoreboard (`HU_DrawRankings` requires `netgame || multiplayer`);
- the multiplayer intermission with points (`Y_CalculateMatchData`: finishers
  get `score += numplayers - position`);
- the total-rankings screen;
- advancing to the next map with score carried over;
- optional voting.

It also writes no time records and does not set `MV_BEATEN`. Both of those
require `!multiplayer`.

---

## 4. Architecture

### 4.1 Session state

**New file pair `src/k_bot.c` / `src/k_bot.h`.** All bot logic lives here: the
AI, slot management, and Offline-mode state. Add both to `src/CMakeLists.txt`
and `src/Makefile`, next to `k_director`.

**Offline-mode state.** Phase 1 has a single flag, private to `k_bot.c`:

```c
// k_bot.h
void    K_SetOfflineRace(boolean active);
boolean K_OfflineRaceActive(void); // flag && server && !netgame
```

When bot settings such as difficulty exist, they will be grouped into a
struct in `k_bot.c` next to the flag. Which settings exist is game design.

- The flag is a plain global, never a netvar. Online sessions never see it.
- It is set in `M_StartServer`'s offline branch (Multiplayer → Offline →
  Start), right after `SV_StartSinglePlayerServer()`.
- It is cleared by `SV_StartSinglePlayerServer()` (so Time Attack and other
  local starts never inherit it), by `M_StartServer`'s online branch, and by
  `CL_Reset` (exit game, disconnect, abort).
- `K_OfflineRaceActive()` also tests `!netgame`. A forgotten reset therefore
  still cannot leak bots into an online game.

**Session flags for an Offline race:** `netgame = false`,
`multiplayer = true`, `modeattacking = ATTACKING_NONE`, `splitscreen = 0..3`.
These are the flags the existing offline server path already sets.

**Watch out:** `SplitScreen_OnChange` (`r_main.c:244`) runs
`multiplayer = splitscreen` when `server && !netgame`. Changing the split count
during a one-player Offline session would drop it to single player. See G8.

### 4.2 Bot player slots

Bots are ordinary `players[]` entries with `playeringame[i] = true`, so every
existing system (physics, items, position, HUD, intermission, replays) treats
them as racers. They differ from humans as follows.

| Field | Human | Race bot |
|---|---|---|
| `playernode[i]` | 0 (local) | `UINT8_MAX` (no network node) |
| `nodetoplayer*[]` | points to the slot | never points to a bot |
| `players[i].racebot` | 0 | 1 |
| ticcmd source | `netcmds[]` from the loopback node | AI, written directly into `players[i].cmd` |

**Allocation.** Bots take slots from `MAXPLAYERS-1` (15) downward. Local
humans take the low slots, 0 to 3. A slot is free for a bot only if it is not
in game *and* no `nodetoplayer*` entry points to it. `SV_AddWaitingPlayers`
assigns human slots through those arrays before `playeringame` is updated, so
checking `playeringame` alone is not enough. The bot count is capped at
`MAXPLAYERS - (splitscreen + 1)`.

**Creation: `K_AddRaceBot()`, driven by `K_UpdateRaceBots()`.** It copies
`Got_AddPlayer` (`d_clisrv.c:4398`) without the node logic:

1. `CL_ClearPlayer(n); playeringame[n] = true; G_AddPlayer(n);`
2. `playernode[n] = UINT8_MAX;` and raise `doomcom->numslots` if needed.
3. Set the name in `player_names[n]` (the skin's real name), the skin with
   `SetPlayerSkinByNum(n, skin)` (which also sets `kartspeed` and
   `kartweight`), and `skincolor` (the skin's preferred color, or green if it has none; the
   human's color is not considered).
4. `players[n].racebot = 1;` and store the per-bot AI parameters.

**When: `Got_Mapcmd` (`d_netcmd.c`), right before `G_InitNew`.**

- It runs on every map change, after `SV_SpawnServer` has reset the server
  and after the human slots have been assigned. It runs inside the game's
  ordered command execution.
- `K_UpdateRaceBots()` adds or removes bots until the count matches the
  request, so a change in the bot count applies at the next map.
- Bots that are already in the game persist across map changes with their
  score, so the next race's grid order follows the points.
- Because it runs before `G_InitNew`, bots get start spots and are in the
  demo header (multiplayer demos start during level setup).
- Bots are added only when the gametype is Race. In Battle the count is 0.
  Whether bots ever join Battle is game design.

**Why not a new `XD_` text command?** That would add an id to the shared
network protocol enum. Bots only exist on a non-networked, server-only machine,
so a direct function call is enough and protocol files stay untouched.

**`G_PlayerReborn` (`g_game.c:2133`)** memsets the player and restores selected
fields. `racebot` and `autopilot` are saved and restored there, the same way `bot` is.
The AI state lives in `botstate` in `k_bot.c`, so it needs nothing here.

**Removal.** `CL_RemovePlayer` (`d_clisrv.c:3279`) is already safe for nodeless
slots: it touches node bookkeeping only when `playernode != UINT8_MAX`.
`K_UpdateRaceBots` uses it to drop extra bots.

**End of session: `K_ClearRaceBots()`, called from `CL_Reset`.**

- It frees every bot slot and clears `racebot` on all slots.
- This is needed because `SV_ResetServer` clears `playeringame` but not the
  `players[]` structs, and netsave does not write `racebot`. Without it, a
  stale flag could survive into a later online session.
- Every `CL_Reset` caller runs while the level is still loaded, so freeing the
  bots' mobjs there is safe.

**Never kick a bot.** `Got_KickCmd` indexes `nodetoplayer[playernode[pnum]]`
and calls `I_Ban(playernode)`. With `playernode = 255` both read out of bounds.
`Got_KickCmd` now removes a `racebot` target with `CL_RemovePlayer` and returns
(G2).

### 4.3 Input injection

**Where: `G_Ticker`, `g_game.c:1864-1890`, inside the `if (!demo.playback)`
loop.** That loop copies `netcmds[]` into `players[i].cmd` and converts
`latency`. Immediately after the copy for slot `i`:

```c
if (players[i].racebot && K_OfflineRaceActive())
	K_BuildBotTiccmd(&players[i], cmd); // overwrite with AI output
```

**Why here:**

- **Inside the simulation, before `P_Ticker`.** The AI sees the state of the
  current tic, and the command is ready when the player thinks.
- **Replays work with no extra format work.** `p_tick.c:688-694` writes
  `players[i].cmd` for every slot in the game. Playback reads them back with
  `G_ReadDemoTiccmd` and this branch is skipped (`demo.playback`). The AI never
  runs during playback.
- **The network layer is not involved.** No node, `nettics` entry or packet is
  ever associated with a bot.

**Note on `k_throwdir`.** It is computed from the command *before* the copy in
that loop (`g_game.c:1879-1884`), so it uses the previous tic's buttons. That
is acceptable, since humans get the same one-tic lag. If it matters, the bot
helper can set `k_throwdir` itself.

**What `K_BuildBotTiccmd` must produce:**

| Field | Bot value |
|---|---|
| `forwardmove` | 0..50 (`MAXPLMOVE`). 50 = full throttle, 25 = "clutch" (accel+brake). Never above 50. |
| `buttons` | `BT_ACCELERATE`, `BT_BRAKE`, `BT_DRIFT`, `BT_ATTACK` (edge-triggered: release one tic before pressing again), `BT_FORWARD`/`BT_BACKWARD` to aim items. |
| `driftturn` | desired steer, −800..800 (`KART_FULLTURN`). Positive = left. |
| `angleturn` | **absolute** facing: `((mo->angle >> 16) + K_GetKartTurnValue(p, steer)) \| TICCMD_RECEIVED`. Add the turn only when the kart can turn (moving, respawning, or rubber-burn), as `G_BuildTiccmd` does at `g_game.c:1195-1202`. |
| `latency` | 0. The `latency` conversion has already run, and 0 means "no lag" to `P_MovePlayer`'s turn clamp. |
| `aiming`, `sidemove` | 0 |

Replicate `G_BuildTiccmd`'s turn rules rather than inventing new ones. The
server-side clamp in `P_MovePlayer` (`p_user.c:2199-2257`) still applies, so a
bot cannot turn faster than a human.

### 4.4 Determinism and RNG

- **Never use `P_Random*` in the AI.** It advances the synced seed. The AI
  doesn't run on playback, so replays would desync (`DW_RNG` checks in
  `G_ReadDemoExtraData`) and item rolls would change.
- **Use a private PRNG in `k_bot.c`** (for example xorshift32, seeded from
  `M_RandomKey` at session start), or use `M_Random*`. The AI's decisions are
  captured in the recorded ticcmds, so replays still match.
- **The AI must be read-only toward the world.** Do not call `P_TryMove` or
  `P_CheckPosition` on real mobjs: they can trigger pickups through
  `P_TouchSpecialThing`. Use sight checks, sector lookups, distance and angle
  math, and `K_GetKartTurnValue`.
- **Simulation code must not branch on `racebot`.** This applies to physics,
  item odds, damage and the like. `racebot` is not stored in replays, so any
  such branch would play back differently. Bots differ from humans only in
  where their ticcmds come from. This rules out physics rubber-banding; see
  [§5.5](#55-difficulty). The exception is code that never runs during
  playback, or that only affects menus and HUD.

### 4.5 Shared-code guards

These are the places where a nodeless player or a bot would misbehave today.

| # | Location | Problem | Fix | Category |
|---|---|---|---|---|
| G1 | `PingUpdate`, `d_clisrv.c:6497-6516` | Reads `nettics[playernode[i]]` with no guard. `playernode = 255` reads past `nettics[MAXNETNODES]`, which can produce a ping or TICQUEUE kick. This runs on offline servers too. | **Done:** skips `players[i].racebot`. The test is on `racebot`, not `playernode`, because online clients can have other players with no node. | Offline-gated |
| G2 | `Got_KickCmd`, `I_Ban` | Out-of-bounds index for nodeless players | **Done:** a `racebot` target is removed with `CL_RemovePlayer` and the handler returns | Offline-gated |
| G3 | Vote wait, `y_inter.c:1446-1460` | The server waits for every in-game player to vote. Bots never vote, so the vote waits for the timer. | **To do (Phase 4):** bots cast a vote right after the vote screen starts (random, from the private PRNG) | Offline-gated |
| G4 | `G_PlayerFinishLevel`, `g_game.c:2027-2036` | `kartstats.matchesplayed++` drives extra emblems and unlock condition sets | **Not applied.** The owner decided Offline races keep everything the game allows today ([§6.3](#63-records-unlocks-and-stats)). Kept here so it is not re-proposed. | none |
| G5 | `K_StatRound`, `k_stats.c:64` | Wins and podiums are counted when there are 2 or more players, so races against bots count | **Not applied**, for the same reason as G4 | none |
| G6 | `K_CheckSpectateStatus`, `k_kart.c:7508` | Going from fewer than 2 players to 2 or more after `introtime` triggers the 3-second "challenger" map reset | Bots exist before the level loads ([§4.2](#42-bot-player-slots)), so this should not trigger. Verify. | none, verify |
| G7 | Netvars (`cv_kartspeed`, `cv_numlaps`/`cv_basenumlaps`, `cv_kartfrantic`, `cv_kartencore`, `cv_advancemap`, ...) | Values chosen in the Offline menu would carry over into a later hosted game | **To do (Phase 4):** snapshot when entering Offline, restore when leaving | Offline-gated |
| G8 | `SplitScreen_OnChange`, `r_main.c:244` | Changing the split count mid-session sets `multiplayer = splitscreen`, which turns a one-player Offline session into single player. It also adds or removes local players while bots hold slots. | To do: decide whether to block the change during an Offline session or keep `multiplayer = true`. Bot slots are already protected by top-down allocation. | Offline-gated |

The search for these was thorough but not exhaustive. Add newly found cases to
this table.

---

## 5. Bot AI

### 5.1 Data the AI can read

| Need | Source |
|---|---|
| Lap and checkpoint progress | `player->laps`, `player->starpostnum`, `numstarposts`, `cv_numlaps` |
| Position | `kartstuff[k_position]`, computed by `K_KartUpdatePosition` (`k_kart.c:6337`) |
| Checkpoint waypoints | `MT_BOSS3WAYPOINT` linked list from `waypointcap`, `health` = checkpoint index, `movecount` = lap filter. Index 0 is at the finish line. |
| Starposts | `MT_STARPOST`, `health` = checkpoint number. Laid out in rows across the road. |
| Offroad | `GETSECSPECIAL(sector->special, 1)` in {2,3,4} via `R_PointInSubsector` |
| Boost pads | section3 specials 5/6, section4 special 6 |
| Drift state | `k_drift`, `k_driftcharge`, `K_GetKartDriftSparkValue(p)` (thresholds ×1 / ×2 / ×4) |
| Items | `k_itemtype`, `k_itemamount`, `k_itemheld`, `k_eggmanheld`, `k_itemroulette` |
| Respawn | `k_respawn` (> 1 = carried by Lakitu, 1 = falling), `k_dropdash` |
| Start countdown | `leveltime` vs. `starttime` |
| Geometry | `P_CheckSight`, `P_PathTraverse`, `R_PointToAngle2`, `P_AproxDistance`, `P_GetSectorFloorZAt`, `P_BlockThingsIterator` |

**No racing line exists in the maps.** The waypoints mark checkpoint rows, about
10-13 per lap with 2-4 points each. They are not a path. Of 108 maps in the
shipped `maps.kart`, 74 have them, and some have only 2-3.

### 5.2 Navigation: a pathfinder for any course

**Owner goal (2026-12-16):** bots should be adaptive and able to drive any
course, including modded ones. Modded courses are not the current focus, but
the design must not depend on data that only the stock maps have.

**What "adaptive" means (owner, 2026-12-16):** an *agnostic algorithm*. The
same algorithm computes an optimal racing line for any course from the
course's own data, with no hand-made or per-map input. Bots follow that line
with some noise, so races stay dynamic and bots don't drive identically.
"Adaptive" does **not** mean learning between races.

This section lists what exists today to build a pathfinder from. The map
counts come from a read-only scan of the stock `maps.kart`: 108 maps, 75 of
them race maps (a race map is one with a finish line).

#### 5.2.1 Course markers

| Marker | Definition | Stock race maps |
|---|---|---|
| Finish line | sector with special section 4 = 10 | 75 of 75 (by definition) |
| Starposts (checkpoints) | thing type 502 (`MT_STARPOST`); number = `angle / 360`; laid out in rows across the road | 74 of 75; median 13 checkpoint numbers per map (maximum 30); 13 to 101 post objects |
| Waypoints | thing type 292 (`MT_BOSS3WAYPOINT`); `health` = checkpoint number, `movecount` = lap filter | 74 of 75; median 54 points spread over about 13 numbers |

- **The finish line and starposts are guaranteed, even on modded maps.** The
  lap rules depend on them: a lap counts only after passing at least half the
  checkpoints, in increasing order (`p_inter.c`, `p_spec.c`). Together they
  give the course's direction and its sequence of gates.
- **Waypoints are optional for map authors.** The engine only uses them to
  break position ties (`K_KartUpdatePosition`). They are coarse markers, a few
  points per checkpoint, not a racing line. Use them when present; never
  depend on them.

#### 5.2.2 Geometry

Every SRB2Kart v1 map, stock or modded, uses the Doom binary format, so the
same structures are always available (`r_defs.h`, `r_state.h`):

- **Subsectors** (from the BSP): a full decomposition of the map into convex
  floor regions. They are ready-made graph nodes.
  - Each one knows its `sector`: floor and ceiling heights, slopes
    (`f_slope`, `c_slope`), specials, and 3D floors (`ffloors`).
  - Its edges (segs) know `frontsector`, `backsector` (NULL means a solid
    wall) and `linedef`.
  - **Catch:** vanilla subsectors are not closed polygons; edges along BSP
    splits (minisegs) are missing. The OpenGL renderer builds the closed
    convex polygons (`HWR_CreatePlanePolygons`, `hardware/hw_bsp.c`), but only
    when `rendermode == render_opengl` (`p_setup.c`). The pathfinder needs its
    own build, which can reuse that algorithm. The neighbor across an edge can
    also be found with `R_PointInSubsector` just past the edge's midpoint.
- **Traversability inputs:**
  - one-sided vs two-sided linedefs; `ML_IMPASSIBLE` (and `ML_BLOCKMONSTERS`,
    which does not block players);
  - step height: `MAXSTEPMOVE` = 24 units, scaled by `mapobjectscale`
    (`P_TryMove`);
  - sector specials section 1 = 12 / 13 / 14 (wall / ramp / non-ramp sector)
    change the step rules;
  - ceiling clearance against the kart's height.
- **Hard cases:**
  - 3D floors (FOFs): bridges and overpasses, so one (x, y) can have several
    drivable layers;
  - slopes;
  - polyobjects (moving geometry, `PolyObjects` in `p_polyobj.h`).

#### 5.2.3 Terrain (per sector)

| Type | Special | Stock race maps with it |
|---|---|---|
| Offroad weak / normal / strong | section 1 = 2 / 3 / 4 | 64 of 75 |
| Death pit / instant kill | section 1 = 6, 7 / 8 | 71 of 75 |
| Damage, spikes | section 1 = 1, 5 | |
| Sneaker panel, speed pads | section 4 = 6; section 3 = 5 / 6 | 63 of 75 |
| Spring panels, wind, conveyor | section 3 = 1, 3 / 2 / 4 | |
| Zoom tubes | section 4 = 8 / 9, with `MT_TUBEWAYPOINT` objects | |

Objects that matter for routes: springs (`MT_YELLOWSPRING`, `MT_REDSPRING`,
`MT_BLUESPRING`, ...; 29 of 75 race maps) and item boxes (`MT_RANDOMITEM`,
all 75).

#### 5.2.4 Engine helpers

| Need | Helper |
|---|---|
| Region and sector at a point | `R_PointInSubsector` |
| Height at a point (slope- and FOF-aware) | `P_GetZAt`, `P_GetFFloorTopZAt` (`p_slopes.h`) |
| Which lines a straight path crosses | `P_PathTraverse` |
| Line of sight | `P_CheckSight` |
| Line geometry | `P_PointOnLineSide`, `P_ClosestPointOnLine` |
| Nearby lines and objects | `P_BlockLinesIterator`, `P_BlockThingsIterator` |
| Kart handling model | `K_GetKartSpeed`, `K_GetKartAccel`, `K_GetKartTurnValue`, `K_GetKartDriftSparkValue` |

**Not usable by the AI:** `P_TryMove` and `P_CheckPosition` have side effects
(they can trigger pickups through `P_TouchSpecialThing`). See
[§4.4](#44-determinism-and-rng).

#### 5.2.5 Recordings of humans driving

- **Staff ghosts** (`MAPxxSnn` lumps, 281 in `maps.kart`) hold per-tic
  positions (`GZT_XYZ`, parsed by `G_AddGhost` / `G_GhostTicker`). They exist
  only for stock maps, or for mods that ship their own.
- **The player's Time Attack replays** hold the same kind of data for any map
  the player has raced.
- Either can be an optional hint about a good line. Neither works for every
  map.

#### 5.2.6 What does not exist

- No navigation graph or racing line of any kind.
- No distance to the finish measured along the track. The only
  distance-to-finish function is a straight line (`K_GetDistanceToFinish`,
  `k_director.c`).
- No track width or lane information.
- No knowledge of geometry that scripts move at runtime: linedef-executor
  platforms, crushers, Lua on modded maps. Static analysis cannot see these.

#### 5.2.7 Design: an optimal line, followed with noise

The owner's definition of "adaptive" fixes the shape of the design. The
algorithmic details below are a technical proposal and can change during
implementation.

Everything is built from the guaranteed data (5.2.1 to 5.2.3), so it works on
any map:

1. **Nav graph at map load.** *As built in Phase 2b: a uniform grid of cells,
   not subsectors; see §7, Phase 2b.* Originally proposed: nodes are the
   subsector regions (closed convex polygons built as in `hw_bsp.c`). Edges connect regions that are drivable
   into each other, judged by walls, step height, the step-rule specials and
   ceiling clearance. Each region gets a cost from its terrain: high for
   offroad, blocked for pits and instant kill. 3D floors and slopes are handled
   per layer.
2. **Direction and progress.** Use the starposts and the finish line to orient
   the graph. Compute, per region, the distance to the finish along the track
   in checkpoint order (a backwards Dijkstra from the finish line, gated by the
   checkpoint rows). Every point on the map then has a "which way is forward
   and how far is left" value. This is also the fallback for recovery when a
   bot is far off the line.
3. **Optimal line, once per map.** From the graph, extract the cheapest
   corridor of regions around one lap: the start/finish line through every
   checkpoint row and back. Then turn it into a line a kart can drive:
   - *Shortest path:* pull a string through the corridor's portals (the
     funnel algorithm). This hugs the inside of every corner.
   - *Driveable line:* relax that path inside the corridor's bounds to reduce
     curvature (minimum-curvature smoothing), keeping a safety margin from
     walls and hazards. This gives the wide-in, apex, wide-out shape.
   - *Speed profile:* along the line, compute a target speed from the kart's
     handling model (`K_GetKartSpeed`, `K_GetKartTurnValue`, drift values), so
     bots know where to lift, drift or go flat out.

   The line is computed from geometry only, so it is the same every time a map
   loads and needs no recordings. It is AI-side data, never simulation state.
   *As built in Phase 2c (`k_botline.c`): a lap-time objective instead of
   pure minimum curvature, and no funnel step; see §7, Phase 2c.*
4. **Following: one line per bot, with wider curves (owner, 2026-12-16).**
   The variation between bots comes from *how much each bot widens the
   curves*, not from random weaving. The game-design rules are in
   [§5.6](#56-the-bot-field-challengers-and-wider-lines). The technical
   proposal for how to do it:
   - **A per-bot line, defined by curve radius.** Each bot has a *radius
     multiplier* `k` (values in [§5.6](#56-the-bot-field-challengers-and-wider-lines)).
     On every curve of the optimal line, the bot's line uses a radius `k`
     times the optimal radius (equivalently, curvature divided by `k`):
     less apex cutting, staying closer to the outside. Straights are
     unchanged. The result is smoothed again and gets its own speed profile.
   - **Track width limits it.** Where the corridor's safe width cannot fit
     the larger radius, the line uses the largest radius that fits. So on a
     narrow section, challengers and non-challengers can end up on the same
     line.
   - **Lap time is a result, not a target.** A wider curve can allow a
     higher corner speed, so the time lost per curve varies. Estimating each
     line's lap time from its speed profile is useful for tuning the
     multipliers and for the debug output.
   - **Multipliers are tunable constants.** The owner expects to change them,
     so they live in one place in `k_bot.c` (a developer console variable is
     fine while tuning).
   - **Stable, not dancing.** A bot's line is fixed for the race. The only
     variation while driving is small and slow: look-ahead, braking points
     and timing. There is no lateral weaving.
   - **Following.** Pure-pursuit steering on the bot's own line, with local
     avoidance on top (walls, other karts, items, hazards; helpers in 5.2.4).

   All randomness comes from the AI's private RNG
   ([§4.4](#44-determinism-and-rng)).
5. **Optional refinements.** Waypoints, staff ghosts and the player's replays
   can be compared against or blended with the computed line where they
   exist. They are never required.

Open points:

- How bots weigh shortcuts against risk, for example offroad or jumps over
  pits (owner). This decides the terrain costs in step 1.
- Build cost at map load on large maps (technical; measured in the Phase 2b
  spike).
- Routes that need springs, zoom tubes or boost panels to be reachable: the
  graph needs special edges for them (technical).

*Earlier plan, superseded by this section:* steer to the centroid of the next
checkpoint's waypoints (Stage A), then follow racing lines sampled from staff
ghosts (Stage B). Both ideas survive only as optional refinements in step 5.

### 5.3 Driving behavior

> **Proposal, game design.** Sections 5.3 to 5.5 describe how bots could
> behave. They are starting points for the owner to accept, change or reject.
> The technical constraint in [§4.4](#44-determinism-and-rng) is not up for
> design: bots differ only in their inputs, never in physics or item odds.

- **Throttle.** Hold accelerate. Release, or use the clutch, before sharp turns
  when the turn needed exceeds what `K_GetKartTurnValue` allows at the current
  speed. Brake only when about to hit a wall.
- **Drift.** Start when the upcoming turn is long enough (angle change over the
  look-ahead) and speed is above 20 units. Hold the turn inward to charge
  faster. Release at the tier chosen for the difficulty (1×, 2× or 4×
  `K_GetKartDriftSparkValue`).
- **Start boost.** Press accelerate about 35 tics before `starttime`. A charge
  of 36 or less gives a perfect sneaker; more than 50 stalls. Add timing jitter
  by difficulty.
- **Respawn.** While `k_respawn == 1`, hold accelerate for the drop dash.
- **Being stuck.** If speed stays near zero for about 2 seconds while not
  respawning, use the rubber-burn turn (accel + brake + steer at low speed) to
  face the target, then drive.
- **Wrong way.** If the angle to the target is more than 120 degrees, turn
  around using the same method.

### 5.4 Items

The first version uses simple, readable rules. Make them more sophisticated
later.

- **Roulette:** press attack once the roulette can stop. The point where
  stopping becomes allowed depends on position (`TICRATE + 3*(pingame -
  position)`). Mashing lowers item quality, as it does for humans.
- **Boosts (sneaker, rocket sneaker, invincibility, grow):** use on straights.
  Use an extra one when offroad.
- **Projectiles (orbinaut, jawz):** throw forward when a racer is within range
  and roughly ahead.
- **Defensive items (banana, mine):** hold them behind the kart. Drop or throw
  them backward when a racer is close behind.
- **SPB, Hyudoro, Thunder (shrink), Pogo, Eggman:** use soon after receiving
  them. Pogo only on the ground.
- Items are edge-triggered: release `BT_ATTACK` for at least one tic between
  presses.

### 5.5 Difficulty

**For now there is one default difficulty (owner, 2026-12-16).** The table
below is a proposal for later.

Difficulty changes only the **inputs**, never the physics or the item odds
([§4.4](#44-determinism-and-rng)). Suggested levels go from 1 (easy) to 9
(hard), and each bot may get ±1 variation.

| Parameter | Easy → Hard |
|---|---|
| Steering precision (noise added to the target angle) | high noise → none |
| Look-ahead / line-following quality | short, centroid only → full racing line |
| Drift tier released | none or tier 1 → tier 3 |
| Start boost success rate | low → high |
| Reaction delay for items and obstacles | long → short |
| Item usage quality | random → rule-based |

Any steering noise in this table must respect the owner's no-weaving rule
([§5.6](#56-the-bot-field-challengers-and-wider-lines)). The main source of
variation between bots is how much they widen the curves.

Comeback assistance, which helps bots that fall behind, is possible only
through inputs. For example, a trailing bot can raise its own difficulty
parameters. Speed or odds cheats are forbidden ([§4.4](#44-determinism-and-rng)).

### 5.6 The bot field: challengers and wider lines

**Owner decision (2026-12-16).** Within one race's bots (the *cohort*):

- **At least three challengers.** They stay close to the optimal line and
  give the real challenge.
- **The rest drive less optimized routes.** They open the curves more, so
  each lap takes longer.
- **The challenge is graded by how much a bot widens the curves.** The bots
  meant to be harder widen less.
- **No "dancing".** Bots never weave around the course. A less optimized bot
  simply takes a more open route.

- **Fewer than three bots: all of them are challengers.**
- **How much wider, by curve radius** (provisional values, will change):

  | Role | Curve radius vs. the optimal line | Multiplier `k` |
  |---|---|---|
  | Challenger | 0.2 times bigger | 1.2 |
  | Non-challenger | 1 time bigger | 2.0 |

  Read as: a challenger's curve radius is the optimal radius plus 20%; a
  non-challenger's is double. For now there are two tiers, not a continuous
  gradient. See 5.2.7 step 4 for how the multiplier is applied and where track
  width limits it.
- **One default difficulty for now.** There is no difficulty setting yet; the
  table in §5.5 stays a proposal for later.

**Note for the owner (2026-12-17, Phase 2c): the radius rule cannot work as
written.** The optimal line is the line with the *largest* curve radius that
fits inside the track (that is what minimum curvature means), so a radius
1.2 or 2 times larger would leave the road wherever the corner is limited by
the track's width. A line that "opens the curve" and stays nearer the
outside actually has a *smaller* radius and a longer path. Ways to get the
intended effect (proposals, not decided):

- **Blend toward the middle:** each bot's offsets are a mix of the optimal
  line's and the corridor's middle (for example 80% optimal for
  challengers, 40% for the rest). Less apex cutting, longer path, slower
  laps, no weaving.
- **Blend toward the outside of each curve:** a bigger visual difference,
  more risk of scraping walls.
- **Same line, slower corners:** every bot follows the optimal line, and
  non-challengers use a lower corner-speed target (input only).

The owner chose to postpone this; for now bots only need to avoid offroad
(2026-12-17).

**Choosing challengers: leaning toward random per session (owner, not final).**
What a "session" is in this engine:

- An Offline session starts when Multiplayer → Offline → Start is pressed
  (`M_StartServer`, which calls `K_SetOfflineRace(true)`). It ends when the
  player leaves the game (`CL_Reset`, `K_ClearRaceBots`).
- In between, maps are chained by the existing flow: results screen, then the
  next map or a vote (`cv_advancemap`). Bot slots, and their score, persist
  across those map changes (§4.2).
- So "random per session" means: pick the challengers when the bots are
  first added in a session, and keep them for every race until the player
  leaves. The per-bot role is AI-side state in `k_bot.c`, like the rest of
  `botstate`.
- Edge case (technical): if the bot count changes mid-session (today only
  through the developer `offlinebots` variable), keep the existing roles and
  pick more challengers only if needed to keep at least three.

Still open (owner): confirm random per session, or choose another rule (per
race, fixed per character, ...).

---

### 5.7 Algorithms in use

This describes the code as of 2026-12-18. Distances are in map units before
`mapobjectscale`, speeds in units per tic.

#### 5.7.1 Pathfinding (`k_botnav.c`)

The course is turned into a grid graph once per map, and routes are solved
ahead of time. It is Dijkstra over the grid, not A*.

1. **Grid.** Square cells of 64 units. A cell holds one node per drivable
   surface, so a bridge and the road under it are separate nodes.
2. **Flood fill** (breadth-first) from the player starts, over 8 neighbours.
   A move exists if two parallel `P_PathTraverse` traces, one at each side of
   the kart, both pass (walls, steps, headroom, solid midtextures, death pits).
3. **Jump edges** for gaps, following a ballistic arc: across pits (up to 96
   cells), off springs, and off crests that rise at least 8 units (up to 128
   cells).
4. **Margins.** A second breadth-first pass gives each node its distance in
   cells from walls and pit edges.
5. **Costs** to enter a cell: 10 straight or 14 diagonal; +20/12/6/3 near
   walls; +80/40/20 near pit edges; +80 offroad or sludge; +200 on a crest
   that launches into a pit. A jump edge has its own cost.
6. **Distance fields.** One backwards Dijkstra (binary heap) per checkpoint
   and one for the finish line. A search may enter another checkpoint's gate
   but not pass through it, which gives the track its direction.
7. **Following the route** (used when the bot is off the racing line). Walk up
   to 10 cells downhill in the target's field, then aim at the farthest of them
   reachable in a straight line.

#### 5.7.2 Racing line and curves (`k_botline.c`)

Built once per map, on the first bot tic, and shared by all bots.

1. **Lap path.** Walk the distance fields through every checkpoint in order and
   keep one closed lap of cell centres.
2. **Spine.** Resample that path every 32 units and smooth it with a moving
   average (3 passes, 8 samples each side).
3. **Corridor.** Along the normal at each sample, measure the free width left
   and right, and subtract margins for walls, pits and offroad.
4. **Optimisation.** Each sample slides along its normal to lower the time to
   drive the corners around it, plus a penalty on curvature squared. Each
   move is a golden-section search; samples are visited one at a time
   (Gauss-Seidel order), from coarse (64 samples apart) to fine (4 apart).
5. **Offset smoothing.** Two passes of Taubin smoothing, which removes jitter
   without shrinking apexes.
6. **Curve tracing.** The samples between the optimised ones are placed on
   cubic Bezier segments. Each handle is a third of the chord, along the
   direction between the neighbouring points.
7. **Gate check.** If the line misses a checkpoint gate, that stretch is pinned
   to the spine and the optimisation is repeated (up to 4 rounds).
8. **Curvature and speed.** Curvature κ is the Menger curvature (the circle
   through three samples), 12 samples each side. The corner speed is the lower
   of what the kart's turn rate allows (`K_GetKartTurnValue`, grip 0.8) and
   `0.8 × (1 − friction) / κ`, the limit of how fast momentum can follow the
   facing. Crests before a turn add the limit `√(g / κv)`, κv being the
   vertical curvature.

#### 5.7.3 Aligning with the line (`k_botline.c`, `k_bot.c`)

Every tic, for each bot:

1. **Find the nearest sample** on the bot's height layer. Join the line within
   256 units and 60 degrees of its direction; leave it beyond 448 units or 100
   degrees (hysteresis).
2. **Pick the aim point**, `128 + 6v` units ahead along the line.
3. **Rejoin.** Far to the side on a straight stretch, move the aim point
   farther ahead (2 units per unit of sideways error, at most 1600), so the
   kart returns at a shallow angle.
4. **Avoid.** If solid things or remembered wall hits block the line ahead,
   shift the aim point sideways (`K_LineAvoid`).
5. **Steer** by pure pursuit on the direction of travel, not the facing
   (`K_BotPursuitSteer`). With `e` the angle from the momentum to the aim
   point, `L` its distance and `lag = 1 / (1 − friction)`, the facing leads
   the momentum by `lag × 2v × sin(e) / L`, times `botsteergain` (60%), at
   most `botsteerlead` (50 degrees). Below 10 units/tic it just turns toward
   the point.
6. **Damping.** On a straight and close to the line (`botlatol`), the wheel is
   left alone. Facing errors under 0.6 degrees are ignored, and the steer
   changes by at most an eighth of full lock per tic.
7. **Throttle.** The target speed is the lowest of (corner speed + 0.04 ×
   distance) over the next 1600 units. Coast above it, brake when more than 5
   over, and lift off at full lock.

---

## 6. Offline mode user experience

> **Proposal, game design.** The menu contents, option ranges, defaults, pause
> menu and race flow in this section are proposals for the owner to decide.
> The technical parts are settled: the session start sequence, the cvar
> snapshot and restore (G7), and that menu settings are client cvars, not
> netvars.

### 6.1 Menu

- **Entry point (owner decision):** the existing Multiplayer → Offline menu
  (`MP_OfflineServerMenu`, `m_menu.c`). Its Start action, `M_StartServer`,
  already sets up the session ([§4.1](#41-session-state)). Character and color
  come from the existing player setup and splitscreen setup.
- **Still to decide (owner):** which bot options appear in that menu, with
  what ranges and defaults. Until then, the bot count is the console variable
  `offlinebots` ([§7](#7-implementation-phases), Phase 1).
- *Superseded proposal, kept for reference:* a separate Offline menu, modeled
  on `SP_TimeAttackMenu` and `MP_OfflineServerMenu`, with these items:

  | Item | Notes |
  |---|---|
  | Character / Color | Reuse `cv_chooseskin` and `cv_playercolor`, as Time Attack does |
  | Level | `cv_nextmap`, race maps only, with a new level-list mode `LLM_OFFLINE` (or reuse `LLM_CREATESERVER` with the gametype set to Race) |
  | Bots | 0..7 for the first version (8 racers total). `MAXPLAYERS` is 16, so a higher limit can be enabled later. |
  | Difficulty | 1..9 |
  | Game speed | Easy / Normal, plus Hard when `SECRET_HARDSPEED` is unlocked |
  | Laps | map default or a fixed count |
  | Encore | only when `SECRET_ENCORE` is unlocked |
  | Start | starts the race |

- **Menu cvars** are new `cv_offline*` variables with `CV_SAVE`, so the setup
  is remembered. They are client cvars, not netvars, registered in
  `D_RegisterClientCommands` or `M_Init` following existing Saturn conventions.
  They are copied into `offlinerace` and into the netvars (with snapshots,
  [§4.5 G7](#45-shared-code-guards)) at Start.
- **Start action:**
  1. Set the `offlinerace` fields and `active = true`.
  2. Run the start sequence from the offline branch of `M_StartServer`:
     `splitscreen = 0`, `SV_StartSinglePlayerServer()`, `multiplayer = true`.
  3. Call `D_MapChange(map, GT_RACE, encore, resetplayers = 1, 1, false,
     false)`.

  Keep `modeattacking = ATTACKING_NONE`.

### 6.2 During and after the race

- **HUD.** Position, mini-rankings and the scoreboard all work, because
  `multiplayer = true` and there is more than one racer. There is no "FREE
  PLAY" banner.
- **Pause menu.** `M_StartControlPanel` uses `MPauseDef` when `multiplayer` is
  true. Offline mode should get its own small pause menu: Continue, Retry
  (restart the map with the same bots and reset score), Quit to the Offline
  menu.
- **After the race.** The standard multiplayer intermission awards points, then
  the total rankings are shown. Next, the game follows `cv_advancemap`; for
  Offline the suggested default is "Next". If voting is used, the bots vote
  (G3).
- **Leaving.** Quitting from the pause menu goes back to the Offline menu. It
  clears the offline flag, restores the netvar snapshots (G7) and removes
  the bots (`CL_Reset` already wipes the slots).

### 6.3 Records, unlocks and stats

**Owner decision (2026-12-16):** Offline races allow everything the game
allows today. Nothing is blocked specifically for Offline. Offline-specific
rewards may be added later, and that is game design.

The table shows what this means, given that Offline uses the same flags as
the existing offline multiplayer server.

| System | Offline-mode behavior | Why |
|---|---|---|
| Time records, best replays | not written | require `!multiplayer && ATTACKING_RECORD`; Time Attack only |
| `MV_BEATEN` | not set | requires `!multiplayer` |
| Time emblems | not affected | depend only on records |
| Map emblem pickups | the human can collect them | unchanged |
| `matchesplayed` and extra emblems / unlocks | counted | unchanged (G4 not applied) |
| `K_StatRound` wins and podiums | counted | unchanged (G5 not applied) |
| Linedef unlock triggers | not triggered | require `!(netgame\|\|multiplayer)` |
| Replays | recorded like offline multiplayer when `cv_recordmultiplayerdemos` is on | unchanged. Bot ticcmds are recorded naturally. |

---

## 7. Implementation phases

Each phase ends in a buildable, playable state. Update [§11](#11-progress-log)
when a phase starts and when it finishes.

**Phase 0: documentation.** This document.

**Phase 1: nodeless bot slots (no AI). DONE, 2026-12-16.**

What was built:

| Piece | Where |
|---|---|
| Module | `src/k_bot.c`, `src/k_bot.h`, added to CMake and the Makefile |
| Session flag | `K_SetOfflineRace` / `K_OfflineRaceActive`: a static flag, gated by `server && !netgame` |
| Player field | `player_t.racebot` (`d_player.h`), kept by `G_PlayerReborn` |
| Fill or trim the grid | `K_UpdateRaceBots()` in `Got_Mapcmd`, before `G_InitNew`. Top-down slots, Race only. |
| Session cleanup | `K_ClearRaceBots()` in `CL_Reset` |
| Bot input | `K_BuildBotTiccmd()` in `G_Ticker`, after the `netcmds` copy. Phase 1 holds still: `angleturn` is the current facing, everything else is 0. |
| Guards | G1 (`PingUpdate`) and G2 (`Got_KickCmd`) |
| Bot count (developer) | console variable `offlinebots` (0..15, default 0, not saved). With 0, Offline behaves exactly as before. |
| Start without the menu (developer, temporary) | `offlinerace <map>`, title screen only. Same as Multiplayer → Offline → Start with Race. |
| Bot look (placeholder, game design open) | random skin in its preferred color, named after the skin's real name |

How it was verified:

- The game ran headless (`SDL_VIDEODRIVER=dummy`) with a scratch `HOME` and
  symlinked game data, and screenshots were checked:
  - 7 bots and 15 bots fill the grid and appear in the position HUD;
  - they stay put for more than 35 s with no kick, so the ping check is fine;
  - bots carry over through `map` changes;
  - changing `offlinebots` takes effect at the next map;
  - exiting to the title and starting a new race works.
- G6 (the "challenger" reset) did not trigger.
- Not yet verified: interactive play through the real menu, a recorded replay,
  the netgame compatibility test ([§8](#8-testing-and-verification)), the
  Makefile build, and an AddressSanitizer build.

**Phase 2: bots press buttons, with no navigation. DONE, 2026-12-16.**

Scope set by the owner: bots must execute commands (accelerate, steer, throw
items). They don't need to move logically, but they need to at least move.
Navigation moved to Phase 2b.

What was built, all in `K_BuildBotTiccmd` (`k_bot.c`):

| Piece | Behavior |
|---|---|
| AI state | `botstate[MAXPLAYERS]`, private to `k_bot.c`, reset when a bot is added. Not simulation state: it only feeds the ticcmd. |
| RNG | private xorshift32 (`K_BotRange`), seeded from `M_RandomKey` when an offline race starts. Never `P_Random`. |
| Countdown | no input before `starttime`. Holding accelerate early would stall the kart. No start boost yet. |
| Throttle | `BT_ACCELERATE`, `forwardmove = 50` |
| Steering | wander: a new random target every 0.5-2 s (average of two rolls, so small corrections are more common than full locks), eased by `KART_FULLTURN/8` per tic. `driftturn` is the raw steer, and `angleturn` follows `G_BuildTiccmd`'s rules (`K_GetKartTurnValue`, turn only when moving, rubber-burning or respawning). |
| Stuck recovery | nearly stopped for 1 s while free to drive (not respawning, spun out, squished or under `pw_nocontrol`): reverse (`BT_BRAKE`, `forwardmove = -25`) for 1 s at full lock to one side |
| Items | a one-tic `BT_ATTACK` press every 0.5-3 s. This stops the roulette, uses items, and holds then throws bananas and orbinauts. A random throw direction (`BT_FORWARD` / `BT_BACKWARD` / none) is held between presses, because `k_throwdir` is read from the previous tic's buttons. |
| Respawn | accelerate stays held, so the drop dash happens naturally |

No drifting yet.

How it was verified (headless, scratch `HOME`):

- Screenshots at 7 s, 18 s and 61 s with 7 bots: the grid empties, bots spread
  around the minimap, positions change, and there are collisions.
- A Lua probe (`-file`, logging bot item slots) showed bots receiving items
  and using them (item types 6, 7 and 10 seen going from held to used).
- A replay was recorded (`netdemo_record 2`, ended with `exitlevel`) and
  played back in full with no "Demo playback has desynced" warnings. Those
  warnings cover the RNG check and the per-player position check.

**Phase 2b: pathfinder ([§5.2](#52-navigation-a-pathfinder-for-any-course)). DONE, 2026-12-17 (MAP01).**

Scope set by the owner: compute the route between the course's sectors, avoid
walls and death pits, ignore other terrain modifiers. **Phase 2b targets MAP01
only** (owner decision, 2026-12-17). The code must not contain MAP01-specific
hacks, but only MAP01 is tested and fixed in this phase. **Done when** bots
finish 3 laps on MAP01. Other maps come after that (see "After Phase 2b"
below). How to run the test: [§8.1](#81-running-a-race-with-bots-developer-commands).
**Done:** bots finish 3 laps on MAP01: 41 of 42 over 6 headless races of 7
bots, and confirmed by the owner's own test (2026-12-17). The owner closed
the phase with step 4 dropped, because pits are no longer a problem (see
"Next steps" below). Phase 2c was started later the same day (see below).

*History:* when the phase was paused on 2026-12-16, bots passed checkpoints
1 to 8 of 9 but no bot completed a lap. The list "What does not work yet"
below is from that time; each item now says whether it was fixed.

*What was built.* New module `src/k_botnav.c` / `k_botnav.h`. The only other
engine change is one behavior-neutral call to `K_BotNavReset()` in
`P_SetupLevel` (`p_setup.c`), which frees AI-side memory.

| Piece | How it works |
|---|---|
| Grid | Square cells of 64 units × `mapobjectscale` (at least 32) over the blockmap area. A cell is a node only if a flood fill from the player starts reaches it. Built on the first bot tic of a map, freed on level setup and when bots are cleared. Developer output prints the cell count, jump count, target count, build time, and per target the target cells and cells with a route. |
| Driveable move | `K_NavTrace`: two parallel `P_PathTraverse` traces, one on each side at the kart's radius, must both pass. Blocked by: one-sided or `ML_IMPASSIBLE` lines; a step up taller than `MAXSTEPMOVE` (doubled in section 1 = 13 sectors, zero in section 1 = 12, as in `P_TryMove`); headroom below the kart's height; solid midtextures (Effect 4, same rule as `P_LineOpening`, e.g. rope fences); entering a death pit (section 1 = 6, 7, 8). |
| 3D floors | `K_NavSurfaceAt`: a kart at height z drives on the highest solid surface it can reach (the sector floor, or the top of a solid 3D floor no more than a step above z). A bridge over a pit is road; only the pit floor is a pit. The ceiling is the sector ceiling or the bottom of the lowest solid 3D floor above. Each node stores the height of its surface. |
| Solid scenery | Cells within (object radius + kart radius) of a solid, non-moving object are blocked. On MAP01 this blocked nothing; it is kept because other maps have solid scenery. |
| Jumps over pits | Pits are blocked; gaps are crossed only by *jump edges*: from a pit-edge cell, straight across (8 directions, up to 16 cells at first, 96 now) to the first non-pit cell, if no wall is in between, the landing is lower than the take-off, and the gap is shorter than a kart flies while falling that height at about 30 units/tic (`gravity` × `mapobjectscale`). |
| Costs | 10 straight, 14 diagonal; +20/+12/+6/+3 to enter a cell 0/1/2/3 cells from a wall or pit edge (was +20 next to a wall only, see step 5); +80/+40/+20 for cells 0/1/2 cells from a pit edge; +40 per jump. No terrain costs (owner's scope). |
| Targets | Gates are "Starpost Activator" sectors (section 4 = 1), numbered by the starpost inside them (same lookup as the engine), plus finish-line sectors (section 4 = 10). Starposts without an activator fall back to the cell they stand in. All 75 stock race maps have activator sectors. |
| Distance fields | One backwards Dijkstra per target (`K_NavDijkstra`). **One-way gates:** the search may enter another gate's cells but not leave that gate, except for the gate just before the target in lap order (the finish line for checkpoint 1, the last checkpoint for the finish). This gives the track direction: going backwards would mean crossing other gates. |
| Target choice | `K_NavPlayerTarget`: the lowest-numbered checkpoint the game would accept (above `starpostnum`, below `starpostnum + numstarposts/2` on circuits) that has a route from the bot's cell, else the finish line once `starpostnum >= numstarposts - numstarposts/2`. The choice is kept until the bot's checkpoint or lap changes (`navchoice`). |
| Steering point | Follow the chosen field downhill up to 10 cells (jump edges included; the chain stops after a jump). Aim at the farthest chain cell the kart can reach in a straight line. If the next step is a jump, aim at the landing; if a jump is further on, look only as far as its take-off cell. Off the grid or no route: aim at the closest routed cell within 3 cells. Inside the target area: look ahead along the next target. |
| Driving (`k_bot.c`) | Steer at the point: proportional, full lock at 20 degrees off. More than 60 degrees off: rubber-burn turn when slow, lift off the throttle when above 25 units/tic, otherwise hold accelerate. Stuck recovery (nearly stopped for 1 s) reverses toward the route. No route at all: Phase 2 wander. Items unchanged from Phase 2. |
| Developer | `botdebug on` prints, once a second per bot: position, checkpoint, lap, cell, target, distance, chain, the steer point, and the jumps on the rest of its route. |

*How it was tested* (headless, scratch `HOME`, MAP01 only):

- Lua probes loaded with `-file` (in the session scratchpad, not committed):
  - checkpoint, lap and finish logging;
  - per-second traces of position, sector, floor height and speed;
  - per-tic physics (momentum, inputs, offroad);
  - dumps of lines and objects around a point.
- `view 16` switches the camera to bot slot 15 for screenshots.
- `botdebug on` shows what the route tells the bot.
- Results vary between runs (items, collisions and `M_Random` differ), so a
  change needs several runs to judge.

*What does not work yet, and why.* Each item was observed on MAP01.

1. **Jumps are not taken.** *Fixed, see step 2 below: the cause was a fence
   the graph ignored.* Bots reach MAP01's ramp jump (take-off around
   (2464, −8096), landing around (2208, −8352)) and circle near the take-off.
   - *Why:* the steer point is the take-off cell itself, and the landing only
     becomes the target once the bot is inside that exact cell. So it
     arrives slow and pointing the wrong way, and never launches.
   - *Fix tried* (in the code since commit `f2e72334c`; the progress
     tracker shows it does not work, see step 1 below): when a
     jump is in the chain and a straight jump from the bot's current position
     to the landing is valid (`K_NavTrace` with jump set, from `mo->z`), aim at
     the landing immediately.
2. **Checkpoint 9 is unreachable for most of the map.** *Fixed (step 3:
   the missing bridge).* Its field reaches
   5,817 of 56,789 cells; the others reach about 55,000.
   - *Effect:* after checkpoint 8, bots usually target the finish line
     directly (allowed by the lap rule).
   - *Why:* not investigated yet. Likely candidates: the activator is past the
     jump or on a 3D-floor layer the single-height grid misses, or the
     one-way gate rule seals it.
3. **One height per cell.** *Fixed by layered cells (step 3).* **Blocked MAP01** (the straight after checkpoint
   8 is a bridge over the checkpoint 5 road; see step 2 below). Where a
   road passes under a bridge, only the level reached first by the flood
   fill is mapped.
   - *Why:* nodes are 2D cells.
   - *Fix direction:* layered nodes (several per cell, keyed by surface).
4. **Graph and physics disagree on slopes and offroad.** Terrain is ignored by
   design, so routes cross steep grass slopes beside pits. There the kart is
   slowed by offroad and pulled by the slope, crawls along fences, or slides
   into the pit (Lakitu then respawns it at the last checkpoint). The pit
   margins reduced this but did not remove it. The owner's terrain decision
   (§9) will matter here.
5. **Steering has no speed control.** Bots go flat out through tight sections
   and overshoot near edges. The steer point can also flicker when
   visibility along the chain changes.
6. **Stuck detection is speed-based.** *Fixed: progress tracking (step 1).* A bot rocking back and forth (speed 1
   to 11) never counts as stuck.
   - *Missing:* progress-based detection (no drop in route distance for a few
     seconds) with a local reaction, such as reversing, picking another chain
     cell, or temporarily penalizing the cells it is stuck in.
7. **Not modelled:** polyobjects, moving 3D floors, floors moved by linedef
   executors, springs, zoom tubes, boost panels and ramp launches. The jump
   reach assumes a flat launch, so ramp jumps that land higher than the
   take-off are missing.
8. **Assumption:** checkpoints are numbered in track order. True for the
   stock maps (the anti-skip rule depends on it), but not checked.
9. **Only MAP01 was tested.** This is now the intended scope of Phase 2b.
   Items 7 and 8 do not block MAP01 as far as we know and can wait for
   the other maps. Item 3 was on this list too, but it does block MAP01.

*Approaches tried and replaced.* Kept here so they are not retried.

| Tried | What went wrong | Replaced by |
|---|---|---|
| Plain distance fields to each target | Routes ignore track direction: from checkpoint 6, the "nearest" target was reached by driving backwards | One-way gates |
| One-way gates for every other gate | Bots start behind the finish line, so checkpoint 1 was sealed off | The previous gate in lap order is let through |
| Target = closest allowed target | Bots chased shortcuts to higher checkpoints that they could not drive | Lowest-numbered allowed target with a route |
| No commitment to a target | The target flipped between two allowed ones, and bots turned back and forth at the top of the jump ramp | `navchoice` commitment |
| Pits passable at a cost, heights ignored over pits | The graph let karts climb out of a pit onto a 700-unit-high ramp | Pits blocked, plus explicit jump edges |
| Jump edges with no physics limit | 4,373 jumps, many impossible; bots hovered at take-offs | Landing lower than take-off, plus a fall-time reach limit |
| One centre trace per move | It slipped through a vertex at a pit corner, so the graph crossed the pit on the ground | Two offset traces at the kart's radius |
| Solid midtextures ignored | Bots pinned against rope fences | Effect 4 midtexture rule |
| 3D floors ignored | MAP01's bridge over water looked like a pit; bots got stuck at the cliff fence beside it | `K_NavSurfaceAt` |
| Lifting off the throttle on any sharp turn | Slow karts rolled back down slopes | Lift off only above 25 units/tic |

*Next steps (MAP01 only):*
1. **DONE, 2026-12-17.** **Track progress first** (item 6; owner priority, 2026-12-17). Progress
   means the bot's route distance to its target going down. Two events:
   - *Stall:* no drop for a few seconds. Report it and react locally
     (reverse, pick another chain cell, or briefly penalize the cells the
     bot is stuck in).
   - *Setback:* the distance jumps up, for example after a fall and a
     respawn at the last checkpoint. Report it.

   Each event is printed (with `botdebug`) with the bot, its position, cell,
   checkpoint and target. This is also the tool that measures the other
   steps: a fix counts as working when the events at that spot go away over
   several runs.

   *As built* (`k_bot.c`, `K_BotTrackProgress`; distance from
   `K_BotNavProgress` in `k_botnav.c`): stall after 3 s free to drive with
   no new best distance; setback when the distance rises more than 300
   above the best; falls reported when `k_respawn` starts, and the distance
   lost to a fall is not reported again as a setback. A stall backs the bot
   out for 1 s, then 1.5 s and 2 s on stalls in a row, turning toward the
   route and then to alternating sides. Time spent respawning, spun out,
   squished, under `pw_nocontrol` or already backing out is not counted.
   The old speed-based check (1 s nearly stopped) still runs. Output:
   `botdebug events` ([§8.1](#81-running-a-race-with-bots-developer-commands)).

   *First result* (7 bots, 7 runs with different seeds): in every run all 7
   bots pass checkpoint 8 (52 s to 67 s in), then nearly all stall at the
   ramp jump (x 2400 to 2900, y −7600 to −8700) for the rest of the race.
   No bot finished; in 2 of the 7 runs one bot completed one lap. In three
   of the runs, 184 to 186 of about 188 stalls each were at the jump. Their
   best distance to the finish line (12980) never improves. Backing out
   does not help there. The jump fix described in item 1 is already in the
   code (it went in with commit `f2e72334c`, untested), so it does not
   work as it is; step 2 starts from there.
2. **DONE, 2026-12-17.** Apply the jump fix (item 1). Check: no stalls at
   the MAP01 ramp take-off.

   *Cause found:* the "jump" was not a real one. The rail along the west
   side of the ramp (lines 1217, 1265, 3479, 5271 at x = 2432: Effect 4
   solid midtexture, texture 2395) separates the ramp from sector 129, a
   death pit (section 1 = 7). In `PTR_NavLine`, a jump trace entering a pit
   returned before the solid-midtexture check, so jump edges ignored every
   fence on a pit edge. The graph sent bots west across the rail to
   (2208, −8352); in the game the rail stops them. *Fix:* the midtexture
   rule is now a helper (`K_NavMidtexBlocks`) and is also checked when a
   jump crosses into a pit, at the take-off height.

   *Result* (3 full races, 7 bots, 330 s, different seeds; the race ends
   about 40 s after the first finisher): 13 of 21 bots finished (185 s to
   201 s), against none before. No stalls remain at the ramp take-off. Not
   checked yet: whether any real jump is still in the route.

   *Still failing:* most bots that do not finish get stuck right after
   checkpoint 8, at x 3000 to 4000, y −8500 to −7500. That area is sloped
   grass (sectors 1059 to 1075, floors 700 to 900, no offroad special), and
   most of its sectors are Starpost Activators (special 4096, section 4 =
   1), so it is a large checkpoint gate. The route distance there jumps by
   about 500 while the bot barely moves (for example 12872 → 13368 at
   (3705, −8003)), which points at the distance field around the gate (the
   one-way gate rule) rather than at driving physics. This is likely the
   same problem as checkpoint 9 (item 2), so step 3 comes next.

   *Cause found (2026-12-17):* one height per cell (item 3). After
   checkpoint 8 the course runs north along a straight that is a solid 3D
   floor (top at 700, 32 thick) over the checkpoint 5 road at floor 100,
   from y −7500 to −4300, with a death pit (sector 910) under its south end.
   The flood from the starts reaches the lower road first, so the bridge
   cells were never added and the graph has no way forward from checkpoint
   8: its distance to the finish is 13590, the long way round a full lap.
   Bots that finish do it by luck: on the bridge, they are matched to the
   lower road's cells, whose routes also lead north. This also explains
   checkpoint 9 (item 2): it is reachable only from the cells after the
   bridge. Found with `botnavdump` and a rendered image of the grid
   (§8.1). *Fixed by layered cells, see step 3.*

   *Also changed:* jump edges may now land up to `MAXSTEPMOVE` above the
   take-off (an airborne kart steps up like a grounded one, `P_TryMove`),
   so small gaps on level road can be jumped. Before, a landing had to be
   lower than the take-off. MAP01 went from 248 to 388 jumps and about
   2,000 more cells; checkpoint 9 is still reachable from only 5,817 cells
   because of the bridge.
3. **DONE, 2026-12-17.** Investigate checkpoint 9 (item 2). Check: bots
   pass checkpoint 9 before the finish line.

   *Cause:* the missing bridge (item 3, see step 2). *Fix: layered cells.*
   A grid cell now holds one node per drivable surface, linked through
   `navnode_t.nextlayer`; `navindex` points at the first. Each node stores
   the node its move in each of the 8 directions reaches (`nbr[d]`,
   replacing the `out` bits), so a move from the bridge lands on the bridge
   and a move from the road under it stays on the road. Heights within
   `MAXSTEPMOVE` are the same surface (`K_NavFindLayer`). A bot is matched
   to the highest surface not above it plus a step (`K_NavLayerUnder`), and
   the off-grid fallback compares 3D distance. *Gates by surface:* a node
   belongs to a sector's gate only when it is on that sector's floor, or to
   the gate of the control sector of the solid 3D floor it is on
   (`K_NavGateSector`). The engine's Starpost Activator triggers anywhere
   in the sector, so a kart on the bridge does touch checkpoint 5's gate,
   but that is harmless (checkpoint 5 is already passed) and, for routing,
   counting it would let the one-way gate rule seal the bridge.

   *Result:* MAP01 has 60,614 nodes (was 58,772) and 509 jumps; the build
   takes about 386 ms. Checkpoint 9 is reachable from 59,337 nodes (was
   5,817); from checkpoint 8 the route to the finish costs about 1,600
   (was 13,590, a whole lap). In 6 full races of 7 bots, every bot passes
   checkpoint 9 every lap.
4. **DROPPED, 2026-12-17 (owner):** pits are no longer a problem, so this
   step is not needed for Phase 2b. In the 6 races after the layered cells, no bot fell into a pit
   and stalls dropped from over 100 to 7 to 11 per race. The slope losses
   were most likely the route sending bots the wrong way around the gate
   area. Original step: get bots off the grass slopes beside pits (item 4)
   and reduce overshooting near edges (item 5). **Required** (owner,
   2026-12-17): the
   bots have no decision that makes them leave a slope, so once on one they
   are truly stuck, crawling along fences or sliding into the pit and
   starting over from the same place. Do only what MAP01 needs; full speed
   control is Phase 2c. Check: no repeated stalls or setbacks on MAP01's
   slopes.
5. Confirm, over several runs with 7 bots, that bots finish 3 laps on MAP01.

   *Result so far (2026-12-17):* 6 full races with 7 bots and different
   seeds: **41 of 42 bots finished 3 laps**, between 177 s and 202 s. The
   one that did not was on its last lap when time ran out after the first
   finisher: its checkpoint 5 to 6 section took 60 s (normally 3 to 8 s)
   without a stall, so it was slowed, not stuck. Slow sections seen
   (more than 15 s): checkpoint 1 to 2 (22 to 23 s, normally about 8 s)
   and checkpoint 5 to 6 (16 to 60 s). Causes not investigated yet
   (candidates: item hits, crawling along a wall). No falls in any of the
   6 races. **Confirmed by the owner's own test (2026-12-17).**

   *Owner's test (2026-12-17):* acceptable, but on the bridge every bot
   drives into the right wall. *Cause:* routes head for the nearest cell of
   the next gate (checkpoint 9's gate reaches furthest south on its east
   side), so on the bridge the shortest line drifts right, and only the
   cell against a wall cost extra (+20). The route ran one cell (64 units)
   from the right edge, and karts scraped along it. *Fix:* the wall cost
   now fades over 4 cells (+20, +12, +6, +3 by distance from the nearest
   wall or pit edge, `walldist`, computed like the pit margins by
   `K_NavMargins`). The route along the bridge now keeps 6 cells from the
   right edge. *Measured* with a Lua probe (smallest gap between a bot's
   side and the bridge's right edge, per pass, 2 races each): old cost 1 to
   13 units on almost every pass; new cost 190 to 370 units, with two
   outliers (10 and 144, likely bumps). All 14 bots finished, and the
   races ended about 15 s earlier (173 s against 185 to 202 s). This is a
   clearance rule, not a racing line; the line through curves is Phase 2c.

*After Phase 2b:* try other stock maps and record how bots behave there
(MAP01 is a hard first map: bridge, jump, pits, fences). Whether fixing other
maps is a separate phase or part of Phase 2c is the owner's call. Not
started.

*Known leftovers on MAP01* (not blocking, not investigated): sections that
occasionally run slow without a stall (checkpoint 1 to 2, about 22 s against
8 s; checkpoint 5 to 6, up to 60 s against 3 to 8 s); items 4 (slopes and
offroad), 5 (no speed control), 7 (moving geometry, springs, boost panels)
and 8 (checkpoint order assumed) above. Replay sync was not re-checked after
the Phase 2b changes; the AI stays read-only toward the world.

Build cost on MAP01: about 330 ms at the first bot tic (56,789 cells, 292
jumps, 10 targets). That is acceptable during the countdown, but large maps
should be measured.

**Phase 3: drifting, items, difficulty.**
- Implement [§5.3](#53-driving-behavior) drifting, [§5.4](#54-items) and
  [§5.5](#55-difficulty).
- Behavior and difficulty follow what the owner approves from the proposals in
  §5.3 to §5.5.
- **Done when:** the owner signs off on how the bots feel.

**Phase 4: Offline mode front end.**
- Add bot options to Multiplayer → Offline, plus any pause-menu and
  post-race changes the owner approves.
- The menu and flow follow the owner's decisions on [§6](#6-offline-mode-user-experience).
- Add guards G3, G7 and G8. Remove or hide the developer command.
- **Done when:** the full flow works from Multiplayer → Offline and back. Records,
  unlocks and stats behave as described in [§6.3](#63-records-unlocks-and-stats).

**Phase 2c: optimal line and noisy following.** First pass done on MAP01,
2026-12-17: one optimal line per map with a speed profile, followed by pure
pursuit. Per-bot lines are not done (see "Not done yet" below).
- Implement 5.2.7 steps 3 and 4: the per-map optimal line, its speed profile,
  and per-bot lines with widened curves, followed with pure pursuit.
- Per-bot widening and the challenger/cohort rules follow §5.6.
- **Done when:** bots complete races on stock maps following the computed
  line, without driving identically, and replays stay in sync.

Scope set by the owner for the first pass (2026-12-17): **MAP01 first**
(general algorithm, no map hacks, tested on MAP01 only); **offroad is the
edge of the track**; for now bots only need to avoid offroad, and the
per-bot spread (§5.6) waits. The radius rule in §5.6 cannot work as written
(see the note there), so it needs an owner decision before step 4 is built.

*What was built* (the first version; [§5.7](#57-algorithms-in-use) has the current
one). New module `src/k_botline.c` / `k_botline.h`, added to CMake and the Makefile. Everything is AI-side; no shared engine code
changed.

| Piece | How it works |
|---|---|
| Offroad in the graph (`k_botnav.c`) | Nodes on offroad surfaces (section 1 = 2, 3, 4; for 3D floors, the control sector, as `K_CheckOffroadCollide` reads it) get `NAVF_OFFROAD` and cost +30 to enter (now +80). Routes, and so the fallback steering, cross offroad only where there is no other way. |
| Lap path | `K_BotNavLapPath`: from a player start, follow every target's distance field in lap order (skipping targets with no route) to the finish line, then record the next full lap, finish to finish. A closed loop of cell centres through every gate. |
| Spine | The lap path resampled every 32 units (the count is a multiple of 64), then smoothed (3 passes, moving average over ±8 samples; a point moves only if it stays on the grid, on the same surface). |
| Corridor | At each sample, the free width to the left and right along the normal, walked across the grid (`K_BotNavFreeWidth`): walls, steps and pits block, offroad is an edge unless the spine itself is on offroad. Margins: 24 units from walls, 80 from pit edges, 8 from offroad. Each bound is the tightest one within ±4 samples (the grid makes edges jagged). On the inside of a spine curve, the offset stays within 0.8 times its radius (beyond that, neighbouring samples would cross). Jumps and 3 samples around them stay on the spine. |
| Line | Each offset moves, within its range, to where the time to drive the three corners around it is lowest, at the speed each corner allows (the model below, for a middle-stats kart), plus a curvature penalty (`LINE_CURVCOST` × κ² × length). Golden-section search per sample, Gauss-Seidel order, coarse to fine: samples 64 apart (2048 units) down to 4 apart (128 units). The samples in between are placed on a Catmull-Rom spline (now cubic Bezier). |
| Gate check | The line must still enter every gate the spine enters (with a little slack), or laps would not count. A missed gate pins that stretch to the spine and the line is rebuilt. On MAP01 no gate is missed. |
| Corner speed | `K_GetKartTurnValue` scales a full turn by (3T − v) / (3T + weight), T = top speed. A curve of curvature κ needs v·κ radians per tic, so v_max = 3·g·A·T / (κ·(3T + w) + g·A), with A = 800 × 2π / 65536 and grip g = 0.8 (momentum lags the facing, `K_MomentumToFacing`). κ is measured over ±12 samples (±384 units, about the look-ahead at speed): a kart following by pure pursuit cuts anything tighter. |
| Target speed | Per bot, per tic, from its own stats: the lowest of (v_max of each sample up to 1600 units ahead + 0.04 × distance to it). 0.04 per unit is what coasting loses: momentum keeps about 0.96 of itself per tic (`ORIG_FRICTION`), measured in game. |
| Following (`k_bot.c`) | Pure pursuit: the look-ahead point is 128 + 6·v units along the line; steer = full turn × gain 1.2 × (2·v·sin α / distance) / (turn rate of a full turn now). (Replaced by the 2026-12-18 steering rework below.) Below 10 units/tic, plain proportional steering (full lock at 20 degrees). Throttle: accelerate; coast when more than 1 unit/tic over the target; brake when more than 5 over. |
| Joining and leaving | A bot is placed on the line by the nearest sample near last tic's (or anywhere after a respawn), on its layer (the kart within 96 below to 400 above the line's surface, so the bridge and the road under it are told apart). It joins within 256 units and 60 degrees of the line's direction, and leaves beyond 448 units or 100 degrees. Off the line, it steers by the Phase 2b route, which leads back. Stall recovery and backing out are unchanged. |
| Developer | The build prints one summary line (see §8.1). `botdebug on` adds a line per bot per second while on the line. The finish event reports the share of the race spent on the line. `botnavdump` also writes the line. |

Build cost on MAP01: about 260 ms for the line, on top of about 380 ms for
the grid, both on the first bot tic.

*How it was tested* (headless, scratch `HOME`, MAP01, 7 bots, 230 s per
run, as in §8.1):

- Offline prototypes of the optimisation (a small C program reading the
  `botnavdump` line records), judged by an estimated lap time (each
  sample's length over its corner speed), the smallest radius, the
  number of samples on a bound, and rendered images of the grid with the
  spine, bounds and line.
- Race runs with `botdebug events`, compared with 3 runs of the Phase 2b
  build made the same day.
- A Lua probe tracing one bot every 2 tics (position, speed, steer,
  throttle), compared offline with the line. That trace found the
  too-slow corner speeds (see the table below).
- The bridge probe from Phase 2b (gap between a bot and the bridge's right
  wall).
- A replay recorded with `netdemo_record 2` (ended with `exitlevel`) and
  played back with `playdemo`.

*Results.*

| | Phase 2b (same day) | Phase 2c |
|---|---|---|
| Bots finished (3 races × 7) | 20 of 21 | 21 of 21 (and 21 of 21 in 3 more races) |
| Finish times | 164 s to 177 s | 152 s to 160 s (149 s to 159 s in the other 3) |
| Stalls / falls / setbacks, first race of each run, 3 runs | 8 / 1 / 7 | 0 / 0 / 0 (0 / 0 / 3 in the other 3 runs) |
| Share of the race on the line | | 89% to 98% |
| Smallest gap to the bridge's right wall | 190 to 370 units (after the 2b wall fix) | 386 units, median 702 |

The replay played back to the end of the round with no "desynced" warning,
and the AI did not run during playback.

*Approaches tried and replaced.* Kept here so they are not retried.

| Tried | What went wrong | Replaced by |
|---|---|---|
| Elastic band on the offsets: each sample moves toward the point given by the fourth-difference stencil (−1, 4, 4, −1)/6 of its neighbours, mixed with a second-difference (length) term | The length term dominates at fine levels (it scales with spacing squared, the bending term with spacing to the fourth), so the line converged to the shortest path, which hugs apexes. Without it, the stencil still penalises uneven spacing; points tied to normals that fan out round a curve are spaced wider on the outside, so it *prefers* the inside. Offsets barely moved. | Lap-time objective |
| K1999-style update (set each sample's curvature to the mean of its neighbours') | Unstable: a zigzag grows about 3 times per pass. The line came out ten times too long. | Lap-time objective |
| Cubic through the four neighbours, at the sample's own position along the tangent (spacing-independent stencil) | Folded wherever the spine had kinks | Smoothed spine |
| Linearised minimum curvature (κ ≈ κ_spine + α″, a convex quadratic) | Worked, but its estimated lap was slightly slower than the lap-time objective's (36.7 s against 36.1 s) | Kept the lap-time objective |
| Spine moved to the middle of the corridor (shift by half the width difference, then smooth) | The widths jump between samples (capped in open areas, crossing into other parts of the track), so the shifts did too, and the spine tied knots: neighbouring normals pointing opposite ways | Smoothing only |
| Optimising down to samples 1 or 2 apart | Below 4 samples (128 units), the spine still carries the grid's noise, and the line picked up sharp kinks (radius 15) | Stop at 4 apart, spline in between |
| Bounds used as measured | The line hugged grid steps on inside edges: corners of radius 170 where the corner as a whole is about 460 | Tightest bound within ±4 samples |
| Corner speed from curvature over ±4 samples (128 units) | Short wiggles read as hairpins: bots coasted to 10 units/tic at corners where they needed only half lock | ±12 samples |
| Blocked-step check at the spine's height | False alarms on sloped roads, where the line is far to the side of the spine | Each line sample gets its own surface height |

*MAP02 test (2026-12-17, owner's request).* With the Phase 2b algorithm,
bots got lost about three quarters of the way round. The first Phase 2c
runs gave the same result: 0 of 21 finished. Causes found and fixed:

| Problem | Cause | Fix |
|---|---|---|
| Bots "off the grid" east of x ≈ 18400 (after checkpoint 6), wandering | **Integer overflow:** cell lookups computed `(x - navorgx) / navcell` in 16.16 fixed point, which overflows beyond 32767 units from the grid's origin. MAP02's grid is 38080 units wide, so its east end mapped to the wrong cells. MAP01 is narrower. | All grid arithmetic in 64 bits (`K_NavCellIndex`, `K_NavCellX/Y`) |
| The route ran across scenery and skipped most of checkpoint 7's area | Sector 92 (the map's outer scenery: floor 372, ceiling 500) is filled by a solid 3D floor from 372 to 500. The headroom test ignored a 3D floor whose bottom is exactly at the kart's height, so the scenery looked like a drivable plateau. | A 3D floor whose bottom is at or above the kart's height is its ceiling (`K_NavCeilingAbove`) |
| No route past checkpoint 8 (checkpoint 9 missing) | A ramp launch: a sneaker panel and a 30-degree lip throw karts over a death pit onto a road about 400 units *higher* than the take-off. Jump edges allowed landings only a step above. | Jump edges are ballistic: launch angle from the lip's slope, speed 30 (52 with a boost panel within 8 cells before the take-off), landing up to 90% of the arc's height (`K_NavScanJump`, `K_NavIsBoost`) |
| Endless falls right after checkpoint 5 | The deep area there is water whose control sector is a death pit (special 7). Only the floor's own sector was checked for pits, so the route drove into it. | A surface inside a non-solid 3D floor whose control sector is a pit counts as a pit (`K_NavSurfaceAt`) |
| Falls after checkpoint 10 | The sneaker panel before the rise there sends karts flying over the turn into a pit | Partly: a **crest limit** in the speed profile. Where the road stops rising, a kart leaves the ground above √(g/κv) (κv = vertical curvature). It applies only if the line turns more than 15 degrees within 1500 units after the crest. Panel boosts still overpower it. |

*MAP02 results* (3 races of 7 bots, 330 s each, last build): **15 of 21
finished**, 254 s to 296 s (none before). MAP01 in the same session: 14 of
14, 155 s to 163 s (149 s to 161 s before the crest limit; it may cost a
few seconds there).

*Still failing on MAP02:*

- **Falls after checkpoint 10** (about 200 per 3 races): every bot arrives
  with a fresh sneaker from the map's panel (52 to 59 units/tic) and flies
  over the rise; about half land in the pit. Bots that fall and bots that
  make it launch at the same speeds and similar headings. The right fix is
  to model this as a jump in the graph (a launch from a crest, no pit
  needed), so the line aims the take-off at the landing. Not done.
- **Falls at the water jump after checkpoint 5** (about 50 per 3 races):
  there is no boost panel on the bots' line, so they launch at 27 to 32
  units/tic, which is barely enough, and they steer while airborne.
- **Stalls after checkpoint 6** around (18500 to 19000, 1000 to 1500), about
  75 per 3 races. Not investigated.
- Checkpoint 6 has no target: its starpost is not inside an activator
  sector that the graph reaches. The lap rules let bots skip it.

*Other maps (2026-12-17, owner's tests).* The owner saw bots get lost on
MAP48 (MKSC Sky Garden) and finish MAP60 (Crimson Core) clumsily, hesitating
at its springs. **How the engine orders checkpoints:** there is no "next
checkpoint" link. The waypoint list (`waypointcap`, chained by `tracer`) is
every `MT_BOSS3WAYPOINT` in spawn order, used only to break position ties.
The order comes from the starpost numbers alone: a starpost counts if its
number is above the player's `starpostnum` and below `starpostnum +
numstarposts/2`; the finish line counts once `starpostnum >= numstarposts -
numstarposts/2` (`p_inter.c`, `p_spec.c`). The bots already follow that rule
with one distance field per checkpoint (§7, Phase 2b), so the failures were
in reading map geometry, not in ordering:

| Problem | Map | Fix |
|---|---|---|
| The road is a 3D floor with no thickness over a death pit. The headroom test (as changed for MAP02) took a 3D floor whose bottom is at the kart's height as a ceiling, even when its top is too: the road itself. | MAP48 | A 3D floor counts as a ceiling only if its top is above the kart (`K_NavCeilingAbove`) |
| Flood seeds used the sector floor (the pit) | MAP48 | Seeds use the height a player spawns at (`P_MovePlayerToSpawn`: floor or ceiling plus the start's offset) and drop to the first solid surface below |
| Checkpoint gates are non-solid 3D floors on the track, whose control sectors are off-map sectors holding the starposts | MAP48 (and MAP02's checkpoint 6) | A node is in a gate when the kart's body overlaps a non-solid 3D floor whose control sector is a Starpost Activator or finish line (`K_NavFOFGate`) |
| Spring panels (section 3 = 1 or 3) throw karts over gaps; not modelled | MAP48's gap, MAP60's springs | Spring jump edges: the arc is followed cell by cell (`K_DoPogoSpring`: vertical speed sin 22.5° × clamp(1.5 × speed, 48, 72), 2.5× gravity while sprung; type 3 caps speed at 28), landing where the kart comes down, unless in a pit (`K_NavScanSpring`). Checked against the owner's MAP48 Time Attack replay (apex about 200 units, about 1300-unit flight at 50 units/tic). |
| Jumps flew under 3D floors (no headroom test over pits) | MAP48 | Headroom tested over pits too |
| A solid block over a pit (MAP48's divider, 0 to 32 high) looked like a pit to jump from a kart at height 8: the surface below was taken, ignoring the block the kart would hit | MAP48 | A solid 3D floor that overlaps the kart's body and is too tall to step onto is a wall (`K_NavSurfaceAt`) |
| Routes stepped up exactly 24 units from a cell-centre height the kart never has at the edge | MAP48 | Graph steps keep a quarter-step margin (18 units instead of 24) |

*Results* (7 bots per race, after all fixes): MAP48 11 of 14 finished in 2
races (157 s to 185 s; before: no route at all, bots wandered); MAP60 6 of
7; MAP02 4 of 7; MAP01 14 of 14 in 2 races (152 s to 160 s). Remaining on
MAP48: 26 falls and 7 stalls over the 2 races, not investigated. The
racing line on MAP60 is short for the course (about 10,400 units), which
suggests its lap path takes a shortcut; not investigated.

*MAP02 deep dive (2026-12-17, owner's request: "trust the thrust").*
Baseline with the build above (3 races of 7 bots): 14 of 21 finished. Problem
spots: 232 falls right after checkpoint 10, 90 falls at the water after
checkpoint 5, 87 stalls after checkpoint 6 around (18500, 1000).

How a human drives it: MAP02's staff ghost plays back with
`playdemo MAP02S01 -force` (version warning, crashes only at the end), and a
Lua probe logs its position, speed and sneaker timer:

- **Water after checkpoint 5:** the expert hits the sneaker panel at about
  (13700, 2813). That panel is also a small kicker (floor -200, -191, -166,
  then back to -200, heading east), so at 58 to 62 units/tic the kart is
  launched, climbs to about 172 and flies straight over the water for about
  2000 units. The graph only scanned jumps from pit-edge cells, up to 16
  cells (1024 units), so this jump did not exist; bots took a diagonal they
  barely make unboosted, slowed for a corner before it, and fell.
- **After checkpoint 9:** the expert takes the north lane (sneakers at
  (2927, -3415) and (-44, -3989), checkpoint 10 at about (-1583, -4147),
  then a sneaker at (-2355, -4199) that launches it over a pit strip to land
  near x -5300). Bots take the south lane: its sneaker (x about 2680) and
  bumps at x 404 and -108 (floor -200 to -160) launch them at sneaker speed;
  they fly on diagonally and land in the pit north of checkpoint 10.
- **After checkpoint 6** there is no pit (the owner remembered one): the
  road loops east and south at -1000 with raised offroad (-750) beside it,
  and part of checkpoint 7's gate is on that offroad. The stalls there are
  not investigated yet.

*Built but not raced yet* (committed as work in progress; only the graph
was checked, on MAP02):

1. **Kicker jumps (`K_NavScanKicker`, `K_NavArc`).** Where the floor rises
   at least 8 units over a cell to a crest, the slope launch is followed
   cell by cell (speed 30, or 52 with a boost panel up to 8 cells before;
   angle from the rise; gravity 0.8). If the kart comes down on ground at
   least 3 cells on, a jump edge is added; if it comes down in a pit, the
   crest is marked `NAVF_LAUNCHRISK` and costs +200 to enter. Springs now use
   the same arc code. Flights are scanned up to 64 cells (now 128). The flood and the
   kicker scan alternate until no new cells appear. On MAP02 this gives the
   expert's straight jump over the water ((13656, 2424..2936) to
   (17304, -1000)), a jump from the south-lane bump at x 408 onto the
   sneaker strip at x -1704, and 29 launch-risk cells.
2. **Offroad cost 80** (was 30), as the owner suggested: bots took the
   offroad path to the finish line on MAP02.
3. **Bug, since fixed:** a flight that meets a floor far above the
   kart (the 3000-high outer walls) is taken as a landing; for example jumps
   "land" at height 3000 near (1400, -5576). `K_NavArc` now returns -1 (a wall) when the
   surface found is more than a step above the flight height.

*Next steps for MAP02, as planned then (later races are reported below):* fix the bug above, race MAP02 and compare with the
baseline (14 of 21), check the offroad change, then re-check MAP01, MAP48
and MAP60 for regressions. Also still open: stalls after checkpoint 6;
bots launch off the water kicker only if their line crosses it straight,
since the line is pinned to the spine only on jump samples; and bots steer
in the air, which turns the facing (the momentum follows it on landing).

*MAP02 sludge (2026-12-18, owner's request: why do bots take the offroad
between checkpoint 10 and the finish line?).* Tested with the new
`playerautopilot 1` command (the CPU drives the player) and a Lua probe. The
slow part is not offroad: `kartstuff[k_offroad]` stays 0 and `boostpower` is
1.0, yet the kart, accelerating flat out, decays from 58 to 11 units/tic once
its sneaker ends. The sectors (for example 29, floor JEWELFK) carry no
special; they are tagged by **friction linedefs (type 540)** with a front
sidedef x offset of 13 or 24 (friction below `ORIG_FRICTION`: sludge, no
sound). 216 sectors share tag 3. The graph knew nothing about friction, so
those cells cost the same as road. Fix (`K_NavBuildFields`): every sector
under a friction thinker below `ORIG_FRICTION` (a 3D floor's friction goes to
its control sector) gets `NAVF_OFFROAD`, so it costs 80 to enter and is an
edge of the racing-line corridor. Result on MAP02, one bot alone: checkpoint
11 to the finish line 10.4 s to 5.9 s, lap 80 s to 64 s. Still open: an
occasional fall right after checkpoint 10 (seen in 2 of 3 runs).

*Steering rework (2026-12-18, owner's request: bots steer too much on
straights and hit the walls twice per lap on MAP01).*

- **Wandering removed.** With neither racing line nor route for 3 s (and not
  being carried, spun out or squished), the bot is out of the race:
  `P_DoTimeOver`, the same explosion as a racer who cannot finish before the
  countdown ends. Backing out keeps its own steer.
- **Cause of the wall hits.** The kart travels along its momentum, which
  follows the facing with a lag: `K_MomentumToFacing` pulls it by
  `1 - friction` (4%) per tic, so 25 tics, and at most
  `(1 - friction) sin(angle)` radians per tic. The old steering aimed the
  facing at the look-ahead point, so the kart slid sideways (facing and
  momentum 45 degrees apart for a second at a time, measured) and the corner
  speeds assumed only the facing's turn rate. Bots do not drift.
- **New steering (`K_BotPursuitSteer`).** Pure pursuit on the travel
  direction: the facing leads it by `lag * 2 v sin(e) / L` (clamped), the
  steer brings the facing there, with a 0.6 degree dead zone. On a straight
  with the kart on the line the lead is zero, so the steer is zero. Also used
  for the route fallback (was 40 steer per degree).
- **Corner speed** also limited by `v <= 0.8 (1 - friction) / curvature`
  (`K_LineCornerSpeed`), and **full lock means lift off** (the corner is too
  fast; the speed settles where less lock will do).
- **Tuning knobs** (developer, not saved): `botsteergain` (60),
  `botsteerlead` (50), `botlineslip` (80, 0 = off), `botsatcoast` (On).
  `botdebug 3` prints a `bottrace` line per tic (`L` racing line, `R` route)
  and a `botline` line; wall hits are counted and reported at the finish.
- **Lateral tolerance** (same day, second request: still too much steering).
  On a stretch where the line is straight ahead (`botline_straight`: curvature
  under 0.0012 over the look-ahead plus 256 units), the bot leaves the wheel
  alone near the line. It engages within half of `botlatol` (40 units),
  travelling within 1 degree of the line's heading, with facing and travel
  within 2.5 degrees; it releases at the full tolerance, 3 and 5 degrees. The first version judged this from the look-ahead bearing,
  which cannot tell an offset from a heading error, and made the bots weave
  and lose 12 s a lap; the line's own heading and signed offset
  (`botline_heading`, `botline_lateral`) fixed that. The dead zone on the
  facing error was tried at 1.2 degrees; it is 0.6 now. Steer episodes in the first
  50 s of MAP01: 235 to 186; small corrections (under 300 of 800): 23% to 6%
  of the tics. Cost: about 6 s a lap on MAP01 (53 s to 59 s, noisy).
- **Results.** MAP01, one bot: 5 wall hits in 3 laps before, 0 after, same
  lap time (50 s). MAP01, 7 bots: 7 of 7 finish (155 to 167 s), 5 wall hits
  in 21 laps. MAP02, 7 bots: 7 of 7 finish (192 to 208 s; the 2b/2c runs had
  about two thirds). Steer above 40 (of 800) on straight stretches: 24% of
  the tics before, 13% after.

*MAP05 and the heat line (2026-12-18, owner's request).*

- **`botdebug 4`: heat line.** Draws the racing line near the viewed player
  as small markers, yellow where it can be driven flat out, through gold and
  orange, to red where the bot has to brake (the line's corner-speed profile
  with the braking distance worked back from each corner, as a fraction of
  top speed), blue for jumps. Levels 2 and 3 (state, trace) no longer print
  at 4.
- **Probes.** `botnavprobe x y` prints the sector, its 3D floors and the
  graph nodes (with their neighbours' heights) at a point; `botnavroute x y z
  checkpoint` prints the graph's route from a point to a checkpoint, marking
  jumps and height changes.
- **MAP05 cause.** The bot never got past checkpoint 2 (the staff ghost takes
  14 s). The route from checkpoint 1 climbed a ramp to (2464,-608) at height
  163 and stepped onto the top of a solid 3D-floor pillar (0 to 512) at
  (2528,-672), a 349-unit step, then took a jump from its top that landed at
  checkpoint 2. `K_NavTrace` ended the path with `K_NavSurfaceAt`, which
  answers with the height of what blocks the way when the end point is
  against a solid block taller than a step; the trace took that as the
  surface. Now a trace that ends against a solid 3D floor's top more than a
  step above is blocked (`K_NavIsFOFTop`). The route is now the ghost's:
  west through the spiral, up the ramp to height 192 at (2272,-2272), east,
  and down to checkpoint 2.
- **Results.** MAP05, 7 bots: 7 of 7 finish (182 to 192 s), one bot alone laps
  in 62 s. MAP01: 7 of 7 (178 to 182 s; 155 to 167 s before the lateral
  tolerance). MAP02: 7 of 7 (203 to 222 s). MAP02's graph went from 98762 to
  67552 cells with this change (MAP05 lost 31 cells); not checked what the
  rest were, the race still finishes.

*Not done yet.*

1. **Per-bot lines (§5.2.7 step 4, §5.6).** Waiting on the owner: the
   radius rule cannot work as written (see §5.6). All bots follow the same
   line; they still differ by stats, items, collisions and when they leave
   the line.
2. **Other maps.** MAP01, MAP02, MAP05, MAP48 and MAP60 finish at least in
   part (above); MAP03 does not. Sprint maps were not considered: the lap path assumes a circuit.
3. **Two "blocked steps" on MAP01**, both on the narrow ramp and bridge
   stretch after checkpoint 8 (samples near (3068, −7350) and
   (2723, −6903)). The line is pinned to the spine there and bots pass
   with no stall; probably the trace catching a pit-edge vertex. Not
   investigated.
4. **Corner speed is the limit.** With no drifting (Phase 3), the tightest
   MAP01 corners need about 14 units/tic, and acceleration back to top
   speed takes seconds (the approach to top speed has a time constant of
   about 80 tics). The line optimisation counts each corner's speed but
   not the time spent accelerating out of it.
5. **Tuning constants were not swept in game:** grip 0.8, steering gain 60%,
   look-ahead 128 + 6·v, curvature penalty 1000, margins.

**Phase 5: optional line refinements.**
- Improve the line with waypoints, staff ghosts or the player's replays where
  they exist ([§5.2.7](#527-design-an-optimal-line-followed-with-noise) step 5).

**Later:** Grand Prix and cups, Lua access to `racebot` and the AI hooks,
Battle bots, removal of the legacy `b_bot.c`.

---

## 8. Testing and verification

### 8.1 Running a race with bots (developer commands)

Bots are not in the menus yet (that is Phase 4). Until then, they are added
with console commands. Open the console with the console key (`` ` ``, the
key under Esc, by default).

**Quick start** (from the title screen):

```
offlinebots 7
botdebug events
offlinerace MAP01
```

This starts a Race on MAP01 with you and 7 bots, and prints race events for
each bot to the console.

| Command | What it does |
|---|---|
| `offlinebots <0-15>` | How many bots fill the grid. Default 0 (no bots, Offline plays exactly as before). **Not saved**: set it again every time the game starts. Capped at 15 minus your extra splitscreen players. Read when a map starts, so a change during a race takes effect at the next map. Bots only join the Race gametype; with Battle the count is ignored. |
| `offlinerace <map>` | **Temporary.** Starts an offline Race on `<map>` (a map code such as `MAP01`, or a map name). Only works from the title screen; if a game is running, use `exitgame` first. Refuses maps that are not race maps. It is the same as Multiplayer → Offline → Race → Start, which also works for starting a race with bots. |
| `botdebug off` / `events` / `on` / `trace` / `heat` | `events` prints a line each time a bot passes a checkpoint, completes a lap, finishes, stalls, has a setback or falls (see below). `on` prints the events plus one navigation line per bot every second; with many bots that is hard to read, so use `offlinebots 1` when following one bot. `trace` (3) prints steering lines every tic; `heat` (4) draws the line's speed profile in the world. |
| `playerautopilot <n>` | Lets the AI drive player `n` (1 is the first player); the same number again gives control back, `0` releases everyone. Refused in netgames. It does not check for Time Attack (see §1). |
| `botnavprobe <x> <y>` | Prints the sector, 3D floors, nearby linedefs and graph nodes at a point. |
| `botnavroute <x> <y> <z> <checkpoint>` | Prints the graph's route from a point to a checkpoint. |
| `botsteergain` (60), `botsteerlead` (50), `botlineslip` (80), `botsatcoast` (On), `botlatol` (40) | Steering and speed tuning ([§5.7.3](#573-aligning-with-the-line-k_botlinec-k_botc)). Not saved. |
| `view <slot or name>` | Existing engine command: moves your camera to another player. Bots fill player slots from the top, so the first bot is slot `15`, the next `14`, and so on (slot numbers start at 0). A bot can also be picked by the start of its name, which is its character's name. `view` with your own slot number (`0` when playing alone) returns the camera to you. |
| `botnavdump [file]` | Writes the current map's navigation grid to a text file in the game's home folder (default `botnav.txt`): every cell with its height, gate and distance to each target, plus the jumps, then the racing line (`linehdr`/`line` records: each sample's position, spine, bounds, offset, curvature, edges and normal). The formats are described above `K_BotNavDump` in `k_botnav.c` and `K_BotLineDump` in `k_botline.c`. Used to draw the grid and the line as an image when something looks wrong. |
| `map MAP01` | Restarts the race, or changes map, keeping the bots and applying a new `offlinebots` value. |
| `exitgame` | Leaves the race and goes back to the title screen. |

**Reading `botdebug events` output.** Every event line starts the same way:

```
botev  53.4s bot 15 (Tails) @3448,-8367 sp=8 lap=0: checkpoint 8
```

That is: race time since the start signal, player slot, name, position, last
checkpoint passed, laps completed, then the event:

| Event | Meaning |
|---|---|
| `checkpoint N (+T s)` | Passed checkpoint N, T seconds after the previous checkpoint or lap. Unusually long sections show where a bot was slowed even without stalling. |
| `lap N done (+T s)` | Crossed the finish line, N laps completed |
| `finish (+T s), stalls=… setbacks=… falls=… walls=… online=…%` | Finished the race, with that race's counts and the share of the race spent following the racing line |
| `stall #N in a row, target=… node=… best=… now=… speed=…` | 3 s free to drive without getting closer to its target along the route. `best` is the closest it got, `now` where it is (route cost, see `dist` below). The bot then backs out; `#N` counts stalls with no progress in between. |
| `setback, target=… dist A -> B` | Its route distance jumped from A up to B (more than 300) without a fall, for example knocked back or driving the wrong way |
| `fall (respawn)` | Fell into a pit; Lakitu carries it back to the last checkpoint. The position is where it fell. |
| `wall hit, speed=N` | Bounced off a wall |
| `no route: out of the race` | 3 s with neither racing line nor route; the bot is timed out |

To see where bots lose time, list the stalls and falls
(`grep -E 'botev.*(stall|fall)' run.log`) and look for positions that
repeat.

**Reading `botdebug on` output.** Besides the events, one line per bot per
second, for example:

```
bot 15 @2464,-8096 sp=7 lap=0 node=40213 target=8 dist=1520 chain=10 jump=-1 -> steer 2390,-8200
```

| Field | Meaning |
|---|---|
| `bot 15` | Player slot of the bot |
| `@x,y` | Position in map units |
| `sp` | Last checkpoint (starpost) passed |
| `lap` | Laps completed |
| `node` | Grid cell the bot is in; `-1` means off the grid |
| `target` | Checkpoint number it is heading to (`0` is the finish line); `-1` means none |
| `dist` | Route cost from its cell to the target (10 per straight cell); `4294967295` means no route |
| `chain` | Number of route cells looked ahead |
| `jump` | Position in that chain where a jump starts; `-1` means no jump ahead |
| `-> steer x,y` | The point the bot is steering at. `none` means it has no route (after 3 s with no racing line either, it is out of the race). |

Up to three more lines starting with `jump` list the next jumps (take-off →
landing) on the rest of its route.

While a bot follows the racing line (Phase 2c), it also prints:

```
bot 15 line idx=1790/1792 off=-231 off-line=218 v=22.5 vt=133.3 -> steer 1042,991
```

| Field | Meaning |
|---|---|
| `idx` | Nearest line sample / number of samples |
| `off` | That sample's offset from the spine (left positive) |
| `off-line` | Distance from the bot to that sample |
| `v`, `vt` | Speed and target speed (units per tic). `vt` above the kart's top speed means no curve ahead limits it. |
| `-> steer x,y` | The pure-pursuit look-ahead point |

**The racing line's build summary**, printed once per map on the first bot
tic, for example:

```
Bot racing line: 1792 samples, 52878 units (spine 57344), 18 pinned, usable width 16 to 2014, 2 blocked steps, 0 normal flips, 0 gates re-pinned, closing gap 91, 259.6 ms
```

`pinned` samples have no room to move (narrow, or at a jump); `usable
width` is the range of the others; `blocked steps` are line steps a kart
could not drive straight (listed one by one with `botdebug events`);
`normal flips` are places where the spine turns too sharply for its normals
(should be 0); `gates re-pinned` counts gates the line first missed;
`closing gap` is the distance between the lap path's last and first cell.

**From the command line** (tested). This runs a 4-minute race with no
window or sound and quits, saving the console output:

```
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy lsdl2srb2kart -nosound -nomusic \
  +botdebug events +offlinebots 7 +offlinerace MAP01 +wait 8400 +quit > run.log 2>&1
```

`wait` counts tics (35 per second). Once the first racer finishes, the
others get a time limit (about 40 s), then the next map starts; the log
then continues with that race, and its times restart from 0. Look at the
first race only. The game seeds its random numbers from
the clock, to the second, when it starts, so **two runs started in the same
second play out identically**. Start parallel runs at least 2 seconds apart.
Running with a scratch `HOME` keeps your own config and records untouched.

**Online unchanged (every phase).**
- `git diff` must show no changes to packet structs, `PACKETVERSION`, `XD_*`
  ids, netsave (`p_saveg.c`), netvar definitions or `DEMOVERSION`. Any change
  to `d_clisrv.c`, `d_netcmd.c` or `g_game.c` must be one of the labeled
  categories in [§2](#2-the-hard-rule-online-is-untouched).
- Host with the modified build and join with an unmodified build of the base
  commit, and the other way around. Play a full race, a map change and a vote
  with no desync, kick or resynch.
- An online replay recorded before the change still plays back in sync.

**Offline.**
- Bots: 0, 1, 7, and the maximum the menu allows.
- Maps with full waypoints, sparse waypoints (MAP21, MAP33) and no waypoints.
- Sprint maps (`LF_SECTIONRACE`).
- A race completes, the intermission awards points, the next map starts with
  score carried over, and quitting mid-race returns to the menu.
- A recorded Offline replay plays back in sync to the end.
- Time Attack still works and its records and ghosts are unaffected.
- The offline splitscreen server (existing mode) is unchanged.
- No out-of-bounds access: run a debug build with AddressSanitizer through a
  full session. A sanitizer build option for CMake may be needed.

---

## 9. Open questions

Decide these before or during the phase that needs them. Move each answer to
the decision log.

### Game design (owner decides)

1. **Bot behavior and difficulty.** One default difficulty for now. Accept,
   change or replace the proposals in
   §5.3 to §5.5.
2. **Offline menu and flow.** Which options, their ranges and defaults, the
   pause menu, and what happens after a race (§6.1, §6.2).
3. **Bot count limit.** The engine supports up to 15 bots (`MAXPLAYERS` is 16).
4. **Grand Prix / cups.** Do we want them eventually? The answer affects
   whether the offline state in `k_bot.c` should already track a map sequence.
5. **Offline-specific rewards.** Any later rewards on top of what the game
   already allows.
6. **Choosing challengers** (§5.6): leaning toward random per session; to
   be confirmed.
7. **Shortcuts and risk:** how willing bots are to take offroad, jumps or
   routes near pits. For now offroad is the track edge (owner, Phase 2c).
8. **How less-optimal bots differ** (§5.6): the radius rule cannot work as
   written; pick one of the proposals in the note in §5.6, or another rule.

### Technical (can be decided during the work)

9. **Optional line refinements (Phase 5):** which sources to use (waypoints,
   staff ghosts, the player's Time Attack replays). If a source changes what
   the player sees or does (for example, needing Time Attack runs first), it
   goes to the owner.
10. **Legacy cleanup.** Should `b_bot.c`, `botskin`/`botingame`, `player_t.bot`
   and the `BotTiccmd`/`BotAI` Lua hooks be removed after Offline ships?
   Removing `player_t.bot` changes the Lua API (`player.bot` is readable), so it
   needs care.
11. **Lua.** Should `player.racebot` be exposed read-only, and should Lua be
   allowed to override bot ticcmds (a new hook)?

---

## 10. Decision log

| Date | Decision | Why |
|---|---|---|
| 2026-12-16 | Bots exist only in a new Offline mode, and online multiplayer is untouched | Requirement. Avoids protocol, compatibility and fairness problems. |
| 2026-12-16 | Do not reuse `player_t.bot` or `b_bot.c`; add `player_t.racebot` | `bot` blocks starposts, laps, linedef triggers and respawn ([§3.1](#31-the-legacy-bot-code-and-why-we-do-not-use-it)) |
| 2026-12-16 | Offline sessions use `netgame=0`, `multiplayer=1`, `modeattacking=NONE` | Reuses the offline-server flow: HUD, points, intermission, no record writes |
| 2026-12-16 | Bots are nodeless slots (`playernode=UINT8_MAX`) created by a direct call, not a new `XD_` command | Keeps the network protocol unchanged |
| 2026-12-16 | Bot ticcmds are injected in `G_Ticker` after the `netcmds` copy | Deterministic, recorded in replays for free, skipped on playback |
| 2026-12-16 | AI uses a private PRNG, is read-only toward the world, and the simulation never branches on `racebot` | Keeps replays in sync. Rules out physics rubber-banding. |
| 2026-12-16 | Navigation in stages: checkpoint waypoints first, racing lines from ghosts later | The maps have no racing-line data; get the pipeline working before line quality |
| 2026-12-16 | Game design is decided by the project owner; agents only propose | Owner's instruction |
| 2026-12-16 | **Owner:** Offline races allow every emblem, unlock and stat the game allows today; Offline-specific rewards may come later | Owner's decision; guards G4 and G5 dropped |
| 2026-12-16 | **Owner:** bots fill the grid in the existing Multiplayer → Offline mode; no new main-menu entry | Owner's decision; that mode already covers offline races, including splitscreen |
| 2026-12-16 | Bots are added and removed in `Got_Mapcmd` before `G_InitNew`, not in `D_MapChange` | Runs on every map change in command order after human slots are assigned, and before level setup and demo start |
| 2026-12-16 | The offline flag and the stale `racebot` flags are cleared in `CL_Reset` and `SV_StartSinglePlayerServer` | `SV_ResetServer` does not clear `players[]`, and netsave doesn't write `racebot` |
| 2026-12-16 | G1 and G2 test `racebot`, not `playernode == UINT8_MAX` | Online clients can see other players with no node, so a `playernode` test would change client behavior |
| 2026-12-16 | Bots only in Race; Battle gets 0 bots | The bots know nothing about Battle; changing this is a game-design call |
| 2026-12-16 | **Owner:** Phase 2 is only "bots execute commands and move", with no logical navigation; navigation becomes Phase 2b | Owner's decision |
| 2026-12-16 | **Owner:** bots should be adaptive and able to drive any course, including modded ones (not the current focus) | Owner's goal; navigation is built only from data every race map must have (§5.2) |
| 2026-12-16 | **Owner:** "adaptive" means an agnostic algorithm: it computes an optimal line for any course, and bots follow it with noise for dynamism. No learning between races. | Owner's definition; shapes §5.2.7. Implemented in Phase 2c, not 2b. |
| 2026-12-16 | **Owner:** in each race, at least three challengers stay near the optimal line; the rest open the curves more (graded, harder bots widen less); no weaving | Owner's decision; §5.6. Variation comes from per-bot widened lines, not lateral noise (§5.2.7 step 4). |
| 2026-12-16 | **Owner:** with fewer than three bots, all are challengers | Owner's decision; §5.6 |
| 2026-12-16 | **Owner:** widening is set by curve radius: challengers 1.2× the optimal radius, non-challengers 2.0× (provisional) | Owner's decision; §5.6, applied in §5.2.7 step 4. Two tiers for now. |
| 2026-12-16 | **Owner:** one default difficulty for now | Owner's decision; §5.5 stays a proposal |
| 2026-12-16 | **Owner:** Phase 2b scope is routing between the course's sectors, avoiding walls and death pits, with no terrain modifiers; done when bots finish 3 laps | Owner's decision |
| 2026-12-17 | **Owner:** progress tracking (stalls and setbacks) is the first Phase 2b step and is used to judge the other fixes. Getting bots off grass slopes beside pits (and limiting overshoot) is required for Phase 2b. | Owner's decision: bots have no decision that makes them leave a slope, so they stay stuck there |
| 2026-12-17 | **Owner:** Phase 2b targets MAP01 only; done when bots finish 3 laps on MAP01. Other maps are tried afterwards. | Owner's decision: get one course fully working before generalizing |
| 2026-12-16 | Phase 2b uses a uniform grid, not BSP subsectors | Vanilla subsectors lack the edges along BSP splits (minisegs), so their adjacency is incomplete. A grid flood from the starts is simple and naturally ignores the void. |
| 2026-12-16 | Track direction comes from one-way checkpoint gates; targets are the lowest allowed checkpoint number with a route | Plain distance fields and "closest target" sent bots backwards or after shortcuts (§7, Phase 2b) |
| 2026-12-16 | Death pits are blocked; gaps are crossed only by jump edges limited by landing height and fall-time reach | Treating pits as passable produced impossible routes |
| 2026-12-16 | 3D floors: one drivable surface per point (the highest reachable solid surface), one height per cell | Needed for bridges such as MAP01's. Layered cells are left for later. |
| 2026-12-17 | Layered grid cells: one node per drivable surface, with explicit neighbours | MAP01's straight after checkpoint 8 is a bridge over an earlier road; with one height per cell the bridge was missing and checkpoint 9 was unreachable |
| 2026-12-17 | For routing, a node belongs to a gate only when on that sector's floor or on a 3D floor whose control sector is the gate | The engine triggers Starpost Activators anywhere in the sector, but counting a bridge as the gate under it lets the one-way rule seal the bridge. The extra activation is harmless in the game (that checkpoint is already passed). |
| 2026-12-17 | **Owner:** Phase 2b is complete on MAP01; step 4 (slopes beside pits) is dropped because pits are no longer a problem | Owner's test confirmed bots finish; no falls in 6 headless races |
| 2026-12-17 | **Owner:** Phase 2c is not started yet | Owner's decision |
| 2026-12-17 | Wall cost fades over 4 cells (+20/+12/+6/+3) | With only the cell against a wall penalized, routes ran one cell from walls and bots scraped along MAP01's bridge |
| 2026-12-17 | Jump edges may land up to `MAXSTEPMOVE` above the take-off | Airborne karts step up like grounded ones (`P_TryMove`); small gaps on level road were missing |
| 2026-12-17 | **Owner:** Phase 2c first pass: MAP01 first; offroad is the edge of the track; per-bot spread postponed, for now bots only avoid offroad | Owner's decision. The §5.6 radius rule cannot work as written (§5.6 note). |
| 2026-12-17 | Offroad nodes cost +30 to enter in the route graph | Offroad is the track edge (owner); routes and the lap path stay on the road where they can |
| 2026-12-17 | The racing line minimises the time to drive its corners (speed from the turning model) plus a curvature penalty, coarse to fine down to 128-unit spacing, spline in between | The curvature stencils tried first favoured the inside of curves, zigzagged or folded (§7, Phase 2c) |
| 2026-12-17 | The racing line lives in a new module, `k_botline.c`, fed by exports from `k_botnav.c` | Keeps the grid and routing separate from the line; `k_botnav.c` was already large |
| 2026-12-17 | Corner speed is measured over ±384 units of line and the target speed per bot from its own stats | Pure pursuit cuts tighter wiggles anyway; the stats change top speed and turning |
| 2026-12-17 | Navigation grid arithmetic is done in 64 bits | Fixed point overflows beyond 32767 units from the grid's origin; MAP02 is wider than that |
| 2026-12-17 | Jump edges are ballistic (launch angle from the ramp's lip, boosted speed after a boost panel) and may land up to 90% of the arc's height above the take-off | MAP02's ramp over a pit lands about 400 units higher than it takes off |
| 2026-12-17 | Non-solid 3D floors whose control sector is a death pit are pits; a solid 3D floor starting at the kart's height leaves no headroom | MAP02's deadly water, and its scenery sector filled by a solid 3D floor |
| 2026-12-17 | Speed profile: crest limit √(g/κv), only before a turn | Karts flying off crests sailed past turns on MAP02 |
| 2026-12-17 | Checkpoint order stays "lowest allowed starpost number with a route"; no ordering from waypoints | The engine has no "next checkpoint" link: the waypoint list is in spawn order and starpost numbers alone decide the order (§7, Phase 2c, other maps) |
| 2026-12-17 | Spring panels get jump edges from a ballistic model of `K_DoPogoSpring`; non-solid 3D floors can be gates; solid blocks over pits are walls; graph steps keep a quarter-step margin | MAP48 and MAP60 (§7, Phase 2c, other maps) |
| 2026-12-17 | Kicker launches are jump edges (or launch-risk crests); offroad cost 80 | MAP02: the expert's line launches off sneaker kickers; bots avoided them and fell. Offroad: owner's suggestion. Not yet validated in races. |
| 2026-12-18 | No wandering: a bot with no line and no route for 3 s is timed out | Wandering only hid the problem |
| 2026-12-18 | **Owner:** the course minimap is not used as a navigation guide | A 100x100 hand-drawn picture is unreliable |
| 2026-12-16 | Per-bot AI state is kept in `k_bot.c`, not `player_t` | It is not simulation state. Keeping it out of `player_t` avoids touching netsave, demos and `G_PlayerReborn`. |

---

## 11. Progress log

Add an entry per working session: date, who, what changed, what's next.

| Date | Phase | Notes |
|---|---|---|
| 2026-12-16 | 0 | Researched bots, sessions, ticcmd flow, navigation data and menus. Wrote this document. No code changed. |
| 2026-12-16 | 0 | Separated game design (owner decides) from technical design. Applied the owner's emblem and unlock decision. |
| 2026-12-16 | 1 | Phase 1 done: nodeless bot slots in Multiplayer → Offline, input hook, G1 and G2, developer `offlinebots` variable and `offlinerace` command. Verified headless; see §7. Next: interactive check through the menu, then Phase 2 (driving). |
| 2026-12-16 | 2 | Phase 2 done: bots accelerate, wander-steer, reverse when stuck and use items. Replay playback stays in sync. Next: owner testing, then Phase 2b (navigation) per owner decisions. |
| 2026-12-16 | 2b | Inventoried what exists for a pathfinder (engine, geometry, terrain, stock map counts) and rewrote §5.2 around a region graph oriented by starposts and the finish line. No code changed. |
| 2026-12-16 | 2b | Recorded the owner's definition of "adaptive" (agnostic optimal line plus noisy following). Rewrote §5.2.7 and added Phase 2c. No code changed. |
| 2026-12-16 | 2b | Recorded the owner's bot-field rules (at least three challengers, graded curve widening, no weaving) as §5.6, and changed §5.2.7 step 4 from lateral noise to per-bot widened lines. No code changed. |
| 2026-12-16 | 2b | Recorded: all bots are challengers when there are fewer than three; radius multipliers 1.2 / 2.0; one default difficulty; challenger choice leaning random per session (explained what a session is). No code changed. |
| 2026-12-16 | 2b | Built the pathfinder (`k_botnav.c`): grid flood, walls, steps, fences, 3D floors, blocked pits with jump edges, one-way gates, lap-rule targets. On MAP01 bots reach checkpoint 8 of 9 but no full lap yet. Paused by the owner; status, failures with causes, and approaches already tried are in §7, Phase 2b. |
| 2026-12-17 | 2b | Owner narrowed Phase 2b to MAP01. Documented the developer commands for running a race with bots (`offlinebots`, `offlinerace`, `botdebug`, `view`) in §8.1. No code changed. |
| 2026-12-17 | 2b | Reordered the MAP01 next steps: progress tracking first, used to check the jump and checkpoint 9 fixes; slope/pit/overshoot work kept as a required step (owner). No code changed. |
| 2026-12-17 | 2b | Step 1 done: progress tracking (stalls, setbacks, falls, checkpoints, laps, finish) with `botdebug events`, and stall reaction (backing out). Verified the command-line start. First result: all 7 bots stall at MAP01's ramp jump after checkpoint 8; the jump fix already in the code does not work. Next: step 2 (jump). |
| 2026-12-17 | 2b | Step 2 done: jump traces ignored solid-midtexture fences on pit edges, so the route crossed the rail beside MAP01's ramp. Fixed in `PTR_NavLine` (`K_NavMidtexBlocks`). 13 of 21 bots now finish (none before). Also: progress tracking skipped outside `GS_LEVEL` (stall burst at race end). Remaining blocker: the checkpoint gate after checkpoint 8; next: step 3. |
| 2026-12-17 | 2b | Found why bots get stuck after checkpoint 8 and why checkpoint 9 is unreachable: the straight after checkpoint 8 is a 3D-floor bridge over the checkpoint 5 road, and the grid keeps one height per cell (item 3), so the bridge is missing. Added `botnavdump`. Jumps may now land up to a step higher than the take-off. Next: layered cells. |
| 2026-12-17 | 2b | Layered grid cells (one node per surface) and gates by surface: the bridge after checkpoint 8 is in the graph, checkpoint 9 is reachable. Steps 2 and 3 done. 41 of 42 bots finished 3 laps over 6 races of 7 bots; no falls. Checkpoint events now show section times. Step 4 not observed since; waiting for the owner's test and decision on step 4. |
| 2026-12-17 | 2b | Owner test: bots hit the bridge's right wall. Cause: route one cell from the wall (only the wall cell was penalized). Wall cost now fades over 4 cells; gap to the wall went from 1-13 to 190-370 units, 14 of 14 bots finished, races about 15 s faster. |
| 2026-12-17 | 2b | **Phase 2b done (MAP01).** Owner confirmed in their own test that bots finish; step 4 dropped. Phase 2c not started (owner). Next: owner's call (other maps, Phase 2c, or Phase 3). |
| 2026-12-17 | 2c | Phase 2c started (owner: MAP01 first, offroad = track edge, per-bot spread postponed). Built `k_botline.c`: lap path, smoothed spine, corridor with offroad edges, lap-time line optimisation, speed profile from the turning model, pure-pursuit following with the 2b route as fallback. MAP01: 42 of 42 bots finished over 6 races, 149 s to 160 s (2b: 164 s to 177 s the same day), no stalls or falls in any of the 6; replay in sync. Found that the §5.6 radius rule cannot work as written (note in §5.6). Next: owner's test and decision on per-bot lines; then other maps. |
| 2026-12-17 | 2c | MAP02 test (owner): 0 of 21 finished at first. Fixed a 32-bit overflow in grid lookups (east of x ≈ 18400 was garbage), solid 3D floors read as plateaus, deadly water not seen as a pit, and ramp launches that land higher than the take-off. Added a crest speed limit. Now 15 of 21 finish on MAP02; MAP01 still 14 of 14. Remaining MAP02 problems listed in §7, Phase 2c. Next: owner's MAP02 test; then a crest-launch jump for checkpoint 10. |
| 2026-12-17 | 2c | Owner tested other maps: lost on MAP48 (Sky Garden), clumsy on MAP60 (Crimson Core). Confirmed the engine has no "next checkpoint" link (numbers only). Fixed map reading: zero-thickness 3D-floor roads, spawn height, gates made of non-solid 3D floors, spring panels as jumps, jumps under 3D floors, solid blocks over pits, a step margin. MAP48 now 11 of 14 finish (no route before); MAP01, MAP02, MAP60 still finish. Next: owner's tests on more maps. |
| 2026-12-17 | 2c | MAP02 deep dive with the staff ghost (`playdemo MAP02S01 -force`): the expert launches off sneaker kickers (water after checkpoint 5, lanes after checkpoint 9). Added kicker jumps and launch-risk crests, offroad cost 80; graph checked, not raced. A wall-landing bug in the arc code is known and described in §7. Committed as work in progress (owner). Next: that fix, then MAP02 races and regressions. |
| 2026-12-18 | 2c | Arc wall-landing bug fixed; sludge treated as offroad; `playerautopilot`; steering rework and lateral hold; no more wandering; heat line and route probes; MAP05 fix; offset smoothing, Bezier fill-in, MAP01 bridge and MAP03 wall leaks; dynamic avoidance; rejoin line; minimap mask tried and removed. Details in §7 and the sections after §11. MAP03 is still incomplete. |

## Racing line quality (MAP01 review)

- `botlatol` default is 40, steering dead zone 0.6 degrees.
- Heat line (`botdebug 4`) is drawn as small bubbles again (the paper-sprite ribbon looked glitchy in game).
- MAP01 cp5 -> cp6: the line crossed the offroad strip beside the cp6 gate. Cause: `K_LineSmoothSpine`
  (moving average) cut the inside of the corner into offroad cells, since it only checked that the new
  point is on the grid. It now refuses a move onto offroad from a non-offroad point
  (`K_BotNavOffroadAt`).
- MAP01 bridge after cp8: the line enters the bridge diagonally and settles to the left (it is lining
  up for the left turn at cp9). This is the optimiser's real racing line, not a lost route. A pull toward
  the corridor middle was tried and rejected: it made MAP02 bots fall (1/7 finished), so it was removed.

### B-spline spine (tested, rejected)

The spine (lap path) can be smoothed with a uniform cubic B-spline instead of the moving average
(`LINE_BSPLINE` in `k_botline.c`, control points every N samples, each the average of the raw path
around it). Tested on MAP01 only, 7 bots, 200 s:

| Spine smoothing | Finished | Wall hits |
|---|---|---|
| Moving average (default) | 7/7, 172-181 s | 3 |
| B-spline, N=8 (256 units) | 1/7 | 10 |
| B-spline, N=4 (128 units) | 0/7 | 12 |

The bridge wobble after cp8 stays with the B-spline: it comes from the optimiser leaning left for
the cp9 turn, not from the spine. The B-spline also left a kink and a gap near the cp9 gate.
`LINE_BSPLINE` is 0 (off); the code is kept for reference.

### Offset smoothing (2026-12-18)

The jitter came from the optimiser moving each control sample (every 4th) on its own, not from the
spine. `K_LineSmoothOffsets` (`LINE_OFFSMOOTH`, 8 passes then and 2 now, 0 = off) now low-pass filters the optimised
offsets along the line with Taubin smoothing (a shrinking step then a slightly larger inflating one,
so apexes keep their size), clamped to the corridor bounds, pinned samples fixed, before the
Catmull-Rom fill-in (now Bezier, below). MAP01, 7 bots: 7/7 finished (171-183 s), 3 wall hits in the first 5 s plus 3
over the race. Not yet compared with a steer-episode count against the old line.

### MAP01 bridge "L" (2026-12-18): fence textures were placed at the kart's height

- **Minimap:** it is a pre-rendered picture (`MAPxxR` lump, `P_InitMinimapInfo`); the engine only
  takes the BSP bounding box from the geometry. It holds no course data.
- **Cause of the "L":** the bridge is a solid 3D floor (top 700) over sectors 910 and 913, split by
  long Effect-4 linedefs (2631, 3147) with a midtexture. `K_NavMidtexBlocks` placed that texture
  against the kart's height; the engine places it against the sectors' floor/ceiling opening
  (`P_LineOpening`), far below a bridge. So every sector border on the bridge was a wall, cells
  next to it lost their diagonal links, the width measure returned 0 there, and the corridor
  collapsed (`lo == hi`): 9 samples pinned to the spine on the diagonal, then a turn.
- **Fix:** `K_NavMidtexBlocks` now uses the sector opening. MAP01: pinned samples 28 -> 17,
  blocked steps 2 -> 1, the line is one sweeping arc; 7/7 bots finish (171-178 s). Jump edges
  went 1129 -> 1650 (jump traces over pits are also no longer stopped by fences at floor level):
  watch for new bad jumps.
- `botnavprobe` now also lists the linedefs within 96 units.

### Bezier fill-in, less offset smoothing, MAP03 wall leaks (2026-12-18, second pass)

- **Final line:** the samples between the optimised control points (every 4th) are now cubic Bezier
  segments (handle = a third of the chord along the neighbours' direction) instead of Catmull-Rom.
  `LINE_OFFSMOOTH` went from 8 to 2 passes. Spine smoothing was *not* reduced: span 4/3 with 2
  passes gave bending energy 10-13 against 2.1 and a 1.8 rad/sample spike (`LINE_SMOOTHSPAN`,
  `LINE_SMOOTHPASSES` are now overridable defines for tuning).
- **MAP03 leaks:** `K_NavTrace` let moves through walls and cliffs that cross the move at a shallow
  angle between the two side traces (an impassable diagonal wall at 15 degrees; a 200-unit cliff into
  a pit at about 5 degrees). Fixes: side traces extend `NAV_TRACEEXT` (half a kart radius) past both
  ends, and a move that ends in a death pit is a pit. A third centre trace was tried and rejected:
  cell centres sit exactly on map vertices, and it cut half the course. Result on MAP03: 88k -> 69k
  cells, jumps 5431 -> 2121; bots now pass checkpoints 1-4 (before: stuck at (-2700,4380) after
  checkpoint 1). MAP01 (7/7, 167-176 s), MAP02, MAP05, MAP48 (3 bots each) still finish.
- **MAP03 still incomplete:** bots stall near (6300..6600, 250..500) before checkpoint 5, and
  checkpoints 8-12 have no route. The staff ghost (`playdemo MAP03S01 -force`) stays at z 1000 and
  flies/climbs over the whole bottom of the map (z up to 1784, from (8918,-6680) to (-3156,-8449));
  the old graph "connected" it with a fake 288-unit step up a cliff at (1312,-9000). The real
  connection needs long ramp jumps or steep roads that the graph does not model.

### The course minimap as a guide: tried and removed (2026-12-18)

The `MAPxxR` picture was tried as a soft mask on the nav grid (cells outside
the drawn course cost more and bounded the line's corridor). The owner judged
it unreliable (it is a 100x100 picture, about 250 units a pixel, drawn by the
author for the HUD, not geometry), and all of it was removed: the mask, the
`botminimap` cvar and the `minimap` record of `botnavdump`. Consequence: MAP03's
park behind an iron fence (no line in the map data) is no longer kept out by
the graph, and MAP03 is stuck there again (3 bots: dozens of wall hits and
stalls around (6320,260)-(6450,390) from checkpoint 4 on). The wall-hit memory
of the dynamic avoidance below does not fix it: the fence is long and the
bots keep rubbing along it. Open problem: find what makes that fence solid
(it is not a line in the data read so far), or teach the avoidance to treat
a stretch with many hits as a wall to route around.

### Dynamic avoidance (2026-12-18, owner's request)

The line is planned from geometry, so it cannot know what the geometry hides.
Bots now follow it until the stretch ahead is blocked, then aim sideways of
it (`K_LineAvoid`, `k_botline.c`) and let the shift go again once past.

- **Look-ahead:** every tic, the line samples from the bot to
  `look + 192 + 4v` units ahead are tested with `K_LineBlockedAt`: solid
  things found through the blockmap (read-only, no `P_CheckPosition`;
  players, pickups and missiles are ignored) and the wall-hit memory.
- **Detour:** the smallest sideways shift (steps of 48, up to 480) that
  clears every blocked sample plus one on each side, inside the corridor
  (`lo`/`hi` minus a margin). The side chosen last is tried first so the
  choice does not flip. The shift moves the pure-pursuit target, at most
  10 units per tic, and the straight-line wheel hold is off while it is
  applied. It returns to 0 when nothing is in the way.
- **Wall-hit memory:** `K_BotLineNoteHit` (called where `k_bot.c` counts a
  wall hit) records the point just ahead of the kart; later bots detour
  around it. This is for what the map data does not show. Reset per map.
- **Always on:** no cvar.
- **Test (MAP03 only, as asked):** a Lua script spawned two solid blocks
  (radius 56) on the racing line at tic 700, after the grid was built.
  3 bots, avoidance disabled: a wall hit and a stall at the first block.
  avoidance on: all three passed both blocks with no hit.
- **Not done:** other karts are not avoided; no speed reduction while
  detouring; nothing replans the nav graph itself. MAP03 checkpoints 8-12
  still have no route (the gap in the bottom straight), so bots leave the
  race there; this is separate from avoidance.

### Rejoin line (2026-12-18, owner's request)

Off the ideal line, the bot used to aim at the line's normal look-ahead
point, which turns sharply when the sideways error is large. Now the aim
point moves farther along the line the farther off it is (`LINE_REJOIN` = 2 units
ahead per unit of sideways error, always on, no cvar; capped at 1600), so
the kart runs at a shallow angle straight to a rejoin point, and the point
comes back to the normal look-ahead as the error closes. It is used only
while the line is straight over that distance (a chord across a curve
would cut it). The route and the ideal line are unchanged.

Measured (3 bots, 1500 tics of MAP03, steering log): mean |steer| 260 ->
230 and mean tic-to-tic change 235 -> 199 at rejoin 5 (then a cvar) (10 was no
better). MAP01, 3 bots, 3 laps: off 162-165 s, no wall hits; 5: 171-174 s
with a wall hit each; 2: 166-174 s, 1 wall hit on two bots. So gentler
steering costs lap time and a few wall hits on MAP01 so far (runs are not
deterministic; only one race per setting). Open question for the owner:
keep it at 2, or remove it? It has no runtime switch
(`LINE_REJOIN` in `k_botline.c`), so turning it off means changing the code.
