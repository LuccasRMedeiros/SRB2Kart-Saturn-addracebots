# Building, benchmarking and profiling SRB2Kart Saturn

Reference notes from the first profiling pass (December 2026, Linux, branch
`Saturn`). It covers how to build the game, how to get repeatable performance
numbers, how to profile with `perf`, and what the first profile found.

The README's build section only links to the SRB2 wiki. Use this file instead.

---

## 1. Building on Linux

### Which build system

- **GNU Make in `src/` is the real build.** Every GitLab CI job
  (`.gitlab-ci.yml`) uses it. The top-level `Makefile` just forwards to `src/`.
- `CMakeLists.txt` exists but CI doesn't use it, and it's updated less often.
- `.circleci`, `.travis.yml` and `appveyor.yml` are leftovers from upstream
  SRB2 and are not maintained.

### Dependencies (Debian 13 "trixie")

```sh
sudo apt install pkgconf build-essential libsdl2-dev libsdl2-mixer-dev \
    libpng-dev zlib1g-dev libcurl4-openssl-dev libgme-dev libopenmpt-dev \
    libbacktrace-dev
```

The README's dependency list is out of date:

- `pkg-config` (`pkgconf`) is required. The Makefile uses it to find every
  library, and fails in confusing ways without it.
- libcurl, libpng and zlib are needed but not listed.
- libupnp is listed but not used.
- On Linux, `libbacktrace` comes from the system (`libbacktrace-dev`). The copy
  in `libs/libbacktrace` is only used for 64-bit Windows builds
  (`src/sdl/Makefile.cfg`). Use `NOLIBBACKTRACE=1` to build without it.

**If apt says "unmet dependencies" for the `-dev` packages,** your system
probably has runtime libraries from Debian testing or sid (the `-dev` packages
need the exact same version). `apt list --installed | grep 'local\]'` lists
packages that no configured repository provides. Fix the apt sources and
downgrade those packages, or build in a container (below).

### Build commands

```sh
make -C src LINUX64=1 -j$(nproc)              # release: -O3 -g
make -C src LINUX64=1 DEBUGMODE=1 -j$(nproc)  # -O0 plus RANGECHECK/PARANOIA checks
make -C src LINUX64=1 clean                   # needed after changing flags or libraries
```

| Output | Path |
|---|---|
| Release binary | `bin/Linux64/Release/lsdl2srb2kart` |
| Debug symbols | `bin/Linux64/Release/lsdl2srb2kart.debug` (split out with objcopy; the binary points to it, so gdb, perf and valgrind find it automatically) |
| Debug build | `bin/Linux64/Debug/` |

A clean release build takes about 25 s on 8 threads and produces no warnings.

Useful `make` options (see the comment block at the top of `src/Makefile`):

| Option | Effect |
|---|---|
| `DEBUGMODE=1` | `-O0` plus extra checks (`-DPARANOIA -DRANGECHECK ...`) |
| `PROFILEMODE=1` | adds `-pg` (gprof) |
| `USEASAN=1` | AddressSanitizer |
| `USELTO=1` | link-time optimisation (release only) |
| `ERRORMODE=1` | turns warnings into errors (what CI does) |
| `NOOPENMPT=1` `NOCURL=1` `NOLIBBACKTRACE=1` | build without that library |

The build does **not** keep frame pointers (`-fno-omit-frame-pointer` isn't
set), which is why the perf commands below record DWARF call stacks.

### Building in a container (alternative)

If host packages can't be installed, build in a `debian:trixie` image with the
packages above. Mount the repo, run as your own user so the output files belong
to you, and add `git config --global --add safe.directory /src` so
`comptime.sh` can read the commit. The resulting binary runs on a host with the
same or newer library versions.

## 2. Game data

The repo has no game data. Copy these from an SRB2Kart v1.6 install:

- **Required:** `srb2.srb`, `gfx.kart`, `textures.kart`, `chars.kart`,
  `maps.kart`, `sounds.kart`, `music.kart`.
- **Optional:** `extra.kart`, `extra2.kart`, `extra3.kart` (used by some Saturn
  HUD features).
- **Not needed:** `patch.kart`. Loading it is turned off
  (`//#define USE_PATCH_KART`, `src/doomdef.h:131`).

The game uses the first of these locations that contains `srb2.srb`
(`locateWad()`, `src/sdl/i_system.c:2452`):

1. `$SRB2WADDIR`
2. the current directory
3. **`~/.srb2kart/`** (recommended; it's also where the game keeps its config,
   replays and crash logs)
4. `/usr/local/share/games/SRB2Kart`, `/usr/local/games/SRB2Kart`,
   `/usr/share/games/SRB2Kart`, `/usr/games/SRB2Kart`

To test data loading without opening a window:
`./bin/Linux64/Release/lsdl2srb2kart -dedicated -warp 1`

## 3. Benchmarking with replays (`tools/bench.sh`)

### How it works

`-timedemo <replay>` plays a replay as fast as possible: one game tick per
frame, no vsync or frame cap. When it ends, it prints:

```
Loaded level in 0.54 sec
timed 4816 gametics in 737 realtics - 4814 frames
21.063 seconds, 228.55 avg fps
```

`-nodraw` added to `-timedemo` skips all rendering, which measures game logic
on its own.

### `tools/bench.sh`

```sh
tools/bench.sh                         # 3 runs, full render, default replay
tools/bench.sh -n 5 --nodraw           # game logic only, reported in tics/s
tools/bench.sh --perf                  # also saves a perf profile of each run
tools/bench.sh replay/kart/MAP02-x.lmp # any replay (relative to ~/.srb2kart, or a ~/.srb2kart/... path)
tools/bench.sh --help
```

- The output header shows the commit measured, with `+dirty` if there are
  uncommitted changes.
- It prints per-run results plus the median, mean, min and max.
- Logs and profiles go to `~/kart-profiles/` (change with `-o`).
- It stops a run immediately on a load error, and after 240 s at most (`-t`).

### Things that will trip you up

- **Replay paths must be relative to `~/.srb2kart`.** `playdemo` always adds
  the game's home folder in front of any path with a file extension
  (`Command_Playdemo_f`, `src/d_netcmd.c:2336`). An absolute path ends up as
  `~/.srb2kart//home/...` and fails with "Failed to read file". `bench.sh`
  converts `~/.srb2kart/...` paths for you.
- **The game doesn't quit after a timedemo.** It goes back to the title screen
  (`G_StopTimingDemo` calls `D_StartTitle`). `bench.sh` stops the game once the
  result line appears.
- **Time Attack replays are saved to**
  `~/.srb2kart/replay/kart/MAPxx-<skin>-{time-best,lap-best,last}.lmp`.
  `time-best` is the full race. `last` may be a retry that was quit right away.
- **Runs vary by about 5%** in full-render mode on this laptop (the CPU changes
  clock speed). Use `-n 5` or more when you expect a small gain. For changes in
  game logic, compare with `--nodraw`, where the change is a larger share of
  the total.
- **Replay playback has a cost that normal play doesn't.** While a replay
  plays, the game regularly saves its full state for the rewind feature
  (`G_ReadDemoExtraData` → `CL_SaveRewindPoint`, `src/d_clisrv.c:6954` →
  `P_NetArchiveWorld`, `src/p_saveg.c:519`). That's where the texture-name
  lookups (`R_CheckTextureNumForName` / `strncasecmp`) and some `memset` time
  in the profile come from. Ignore them when judging gameplay performance.
- **Time Attack has only one racer.** There are no bots and few objects, so
  game logic looks cheaper than in a real race. Record a race with bots to
  profile game logic under a realistic load.

### Timedemo timer fix (made during this investigation)

The original timedemo reported nonsense (for example "26671 seconds, 0.18 avg
fps" for a 21-second run). There were two bugs:

1. `I_InitializeTime` set `oldenterprecise = 0`, so the first `I_UpdateTime`
   measured from the high-precision counter's zero point (system boot) and
   added the whole uptime to `g_time`. Introduced by the "Uncapped" commit
   (`8f354ad9c`). Fixed in `src/i_time.c:55` by starting from the current time.
2. The timer was only restarted after a level loaded when the level came from
   the network map command (`src/d_netcmd.c`), never during replay playback.
   Now `G_DoPlayDemo` calls `G_DoneLevelLoad()` after `G_InitNew`
   (`src/g_game.c:7394`).

The timedemo timer also now uses `I_GetPreciseTime()` instead of `I_GetTime()`,
because `g_time` doesn't advance steadily while a level loads. The output
format is unchanged.

## 4. Profiling with `perf`

### Setup

```sh
sudo apt install linux-perf
sudo sysctl kernel.perf_event_paranoid=1           # Debian default (3) blocks perf for normal users
echo 'kernel.perf_event_paranoid = 1' | sudo tee /etc/sysctl.d/99-perf.conf   # optional: keep after reboot
```

No reboot is needed. The `sysctl` change takes effect immediately, but a
reboot undoes it unless the `/etc/sysctl.d` file exists.

### Recording

`tools/bench.sh --perf` records with
`perf record -F 250 -g --call-graph dwarf,8192`. DWARF stacks are needed
because the build has no frame pointers. A full-render race produces about
40 MB at these settings.

**Don't write profiles to `/tmp` on this machine.** It's a 2.7 GB partition.
An earlier attempt at `-F 499` with 16 KB stacks, left recording while the game
idled on the title screen, filled it completely. Keep `-o` on `/home`, which is
the default.

### Analysing

Use `LC_ALL=C` with any script that parses `perf` timestamps. With a pt_BR
locale they use a decimal comma and get cut off.

Limit analysis to the race itself, because startup is dominated by
`md5_process_block` (the startup file checksum, `W_VerifyFileMD5`). Find the
time window from the first and last game-tick sample:

```sh
cd ~/kart-profiles; export LC_ALL=C
P=MAP01-sonic-time-best.1.perf
TID=$(perf script -i $P -F tid | sort | uniq -c | sort -rn | awk 'NR==1{print $2}')
W=$(perf script -i $P --tid $TID -F time,ip,sym | awk '/^ *[0-9]+\.[0-9]+:/{t=$1+0} /P_Ticker/{if(!s)s=t; e=t} END{printf "%.6f,%.6f",s,e}')

perf report -i $P --time $W                                          # interactive
perf report -i $P --time $W --no-children --sort dso,sym --stdio -g none | head -40   # self time
perf report -i $P --time $W --comm lsdl2srb2kart --children --sort sym --stdio -g none --percent-limit 4  # inclusive
perf report -i $P --time $W --sort comm --stdio -g none              # per thread
perf report -i $P --time $W --sort dso  --stdio -g none              # per library
```

To find the direct callers of a hot function:

```sh
perf script -i $P --time $W --comm lsdl2srb2kart -F ip,sym | awk '
  /^$/ {next}
  { if (want) { c[tgt" <- "$2]++; want=0 } if ($2=="P_FindSpecialLineFromTag") { tgt=$2; want=1 } }
  END { for (k in c) print c[k], k }' | sort -rn | head
```

Valgrind's callgrind also works on this build, but it slows the game down about
50x. Use it for short, targeted sections where exact call counts matter.

## 5. Baseline and findings (first pass)

### Setup measured

- Commit `204935364` plus the timer fix.
- Intel Core i5-10210U (4 cores / 8 threads), Intel UHD Graphics (CML GT2),
  Mesa 25.0.7, 16 GB RAM.
- OpenGL renderer with shaders, portals and horizon lines on and
  `gr_renderdistance` at Max; MSAA off.
- Replay `MAP01-sonic-time-best.lmp`: Green Hills Zone, Time Attack, one
  racer, 4,816 ticks.

### Baseline numbers

| Mode | Result |
|---|---|
| Full render (no perf) | **228.6 fps** median, range 220.4 – 232.1 (3 runs), about 21 s per race |
| Logic only (`--nodraw`) | **about 5,200 – 5,500 tics/s**, 0.87 – 0.92 s per race |
| Level load | about 0.55 s |

So in this replay **rendering takes about 96% of frame time**: about 4.2 ms
per frame for the whole game, versus about 0.17 ms per tick for game logic
alone.

### Where the time goes (full render, race window, all threads)

| Share | Component |
|---|---|
| ~42% | Game renderer preparing geometry on the CPU (`HWR_RenderFrame` → `HWR_RenderViewpoint`) |
| ~18% | ↳ BSP walk: `HWR_RenderBSPNode` (`hardware/hw_main.c:3175`), `HWR_Subsector` (`:2845`), `HWR_AddLine` (`:2314`), `HWR_ProcessSeg` (`:1315`) |
| ~9% | ↳ `HWR_RenderBatches` (`hardware/hw_batching.c:215`), including the polygon sort |
| ~5% | ↳ sprites (`HWR_DrawSprites`, `HWR_DrawSprite`) |
| ~32% | Mesa's Intel driver (`libgallium`), including its own thread `gdrv0` (12%) |
| ~11% | Presenting the frame (`I_FinishUpdate` → `OglSdlFinishUpdate` → DRI3 swap) |
| ~16% | Game logic (`G_Ticker` → `P_Ticker`): collision (`P_CheckPosition`, `P_MobjFloorZ`/`CeilingZ`), thinkers, `R_UpdateMobjInterpolators` |

By thread: main thread 86%, `lsdl2srb:gdrv0` (Mesa) 12%, SDL audio and
PulseAudio about 2%.

Game logic takes a larger share in the full-render run than in the logic-only
run. That's most likely because rendering pushes game data out of the CPU
cache. It hasn't been verified.

### Hotspots worth investigating

1. **Heat-wave check, about 2.8% of the whole frame.** `P_CameraCheckHeat`
   (`src/p_mobj.c:3130`) calls
   `P_FindSpecialLineFromTag(13, sector->tag, -1)` on every tick to decide
   whether to apply the heat-wave screen effect. Lines are grouped into hash
   chains by tag, so for an untagged sector (tag 0, the common case) the lookup
   in `src/p_spec.c:930` follows the chain of every untagged line in the map.
   The same pattern is in `P_CameraCheckHeatFirstperson`
   (`src/p_user.c:4158`).
   *Idea:* record at level load whether the map has any line with special 13,
   and return early if it doesn't. Measure with `--nodraw -n 5`.
2. **Polygon sorting, about 3.7%.** `qs22j` + `comparePolygons` called from
   `HWR_RenderBatches` (`hardware/hw_batching.c:268`), re-sorting every polygon
   by shader and texture every frame. A smaller share comes from
   `HWR_SortVisSprites` (`hardware/hw_main.c:4154`).
3. **BSP walk and wall setup, about 18%.** The largest part of the game's own
   rendering code. `HWR_AddLine` and `HWR_ProcessSeg` have the highest self
   time of any game functions. They're the main candidates for deeper
   optimisation, such as better culling or caching wall geometry between
   frames.
4. **Mesa driver plus frame presentation, about 43%.** This is time spent in
   the driver, so reducing it means making fewer, larger draw calls and fewer
   state changes (batching), not code changes on the driver side.

### Not representative of gameplay (ignore)

- `md5_process_block`: startup file checksum, outside the race window.
- `R_CheckTextureNumForName` / `strncasecmp`, and part of the `memset` time:
  the replay rewind state saves (`CL_SaveRewindPoint`).

## 6. Suggested next steps

- Record a replay of a race with bots on a heavier map, and rerun the
  logic-only profile under that load.
- Compare the Software renderer (`renderer.txt` in `~/.srb2kart`), which has a
  completely different profile.
- When trying an optimisation, record a baseline with `tools/bench.sh -n 5`
  (and `--nodraw` for game-logic changes) before and after the change, on the
  same power and thermal state.
