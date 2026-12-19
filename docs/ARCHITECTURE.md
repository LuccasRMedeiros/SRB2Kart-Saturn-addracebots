# Architecture of SRB2Kart Saturn

How the code is organized, what each module does, what depends on what, and
which third-party libraries and tools are used. To build the project, see
[BUILDING.md](BUILDING.md).

## 1. Overview

The game is a single C executable descended from Doom, through Doom Legacy,
Sonic Robo Blast 2 (SRB2) and SRB2Kart. Three ideas explain most of the code:

- **Fixed-rate simulation.** The game state advances 35 times per second
  (`TICRATE`). Each step is a *tic*. Rendering can run faster and interpolates
  between tics (`r_fps.c`).
- **Commands drive the simulation.** A player's input for one tic is a
  `ticcmd_t`. Netplay and replays transmit or store these commands, so the same
  commands must produce the same result on every machine. Offline race bots
  are built on this: the AI only writes `ticcmd_t`s
  (see [Race bots](#race-bots)).
- **Modules are a naming convention.** They are file-name prefixes with no
  enforced boundaries. They share global state (mostly declared in
  `doomstat.h`) and call each other directly.

### Source layout

| Path | Contents |
|---|---|
| `src/` | Engine and game, grouped by file-name prefix |
| `src/sdl/` | Platform layer built on SDL2 |
| `src/hardware/` | OpenGL scene renderer |
| `src/hardware/r_opengl/` | Low-level OpenGL backend |
| `src/blua/` | Embedded Lua interpreter |
| `src/win32/` | Windows resources and support code |
| `src/android/` | Old Android port, not part of the Make build |
| `libs/` | Bundled libraries, mostly for Windows builds |
| `cmake/`, `assets/` | CMake modules and scripts, asset packaging |
| `tools/` | Developer scripts (`bench.sh`) |
| `docs/` | All documentation, including old upstream notes and the SRB2 manual |

### File-name prefixes

| Prefix | Meaning |
|---|---|
| `am_` | Automap |
| `d_` | Main loop, networking, core definitions |
| `f_` | Finale, intro, title screen, screen wipes |
| `g_` | Game state, input, replays |
| `hu_`, `st_`, `y_` | Heads-up display, status display, intermission and voting |
| `hw_` | Hardware (OpenGL) renderer |
| `i_` | Interface to the operating system |
| `k_` | Kart-specific code |
| `lua_` | Bindings between C and Lua |
| `m_` | Menus and miscellaneous utilities |
| `p_` | Playsim: world, physics, objects |
| `r_` | Software renderer and shared rendering data |
| `s_` | Sound and music |
| `v_` | 2D drawing |
| `w_` | WAD and PK3 file access |
| `z_` | Zone memory allocator |

## 2. Module relationships

An arrow from A to B means **A uses functions or data from B**. A double arrow
means both directions. Only the main relationships are drawn, and `Base` is left
without arrows because every module uses it.

```mermaid
flowchart TB
    platform["Platform<br/>sdl/"]
    startup["Startup and main loop<br/>d_main"]

    subgraph control["Control"]
        net["Network and commands<br/>d_clisrv, d_netcmd"]
        game["Game state<br/>g_game, g_input"]
    end

    subgraph simulation["Simulation"]
        play["Playsim<br/>p_*"]
        kart["Kart rules<br/>k_*"]
    end

    subgraph content["Content and scripting"]
        data["Assets and definitions<br/>w_wad, info, dehacked"]
        luaapi["Lua bindings<br/>lua_*"]
        luavm["Lua VM<br/>blua/"]
    end

    subgraph presentation["Presentation"]
        ui["UI<br/>m_menu, console, hu_stuff"]
        video2d["2D video<br/>v_video, screen"]
        swr["Software renderer<br/>r_*"]
        hwr["OpenGL renderer<br/>hardware/hw_*"]
        glbackend["OpenGL backend<br/>r_opengl"]
        sound["Sound<br/>s_sound"]
    end

    base["Base, used by all modules<br/>z_zone, m_fixed, m_random, command"]

    platform --> startup
    startup --> net
    startup --> game
    startup --> data
    startup --> ui
    startup --> swr

    net <--> game
    game <--> play
    game --> kart
    play <--> kart

    data --> play
    data --> luaapi
    luaapi --> play
    luaapi --> kart
    luaapi --> luavm

    ui --> net
    ui --> game
    ui --> kart
    ui --> video2d
    swr --> play
    swr --> data
    hwr --> swr
    hwr --> play
    hwr --> glbackend
    video2d --> platform
    glbackend <--> platform
    play --> sound
    sound --> platform
```

### What depends on what

These lists come from the symbols each compiled object imports from the others,
strongest dependency first. Read *Used by* before changing a module: those are
the modules most likely to be affected.

| Module | Depends mainly on | Used by mainly |
|---|---|---|
| Startup | UI, Game, Base, Software renderer | UI, Network, Platform |
| Network | Game, Base, UI, Platform | UI, Playsim, Kart |
| Game | UI, Base, Playsim, Network | Playsim, UI, Network |
| Playsim | Game, Base, Software renderer, Network | Assets, Lua bindings, Software renderer |
| Kart | Game, Network, Playsim, Base | UI, Playsim, Lua bindings |
| Assets | Playsim, Game, Base, Lua VM | UI, Software renderer, Playsim |
| Lua bindings | Playsim, Kart, Lua VM, Base | Assets, Playsim, UI |
| Lua VM | Startup, Base, Platform (one symbol each) | Lua bindings, Assets |
| UI | Game, Network, 2D video, Base | Network, Game, Playsim |
| 2D video | UI, Software renderer, Base, OpenGL renderer | UI, Lua bindings, Software renderer |
| Software renderer | Base, Playsim, Assets, 2D video | OpenGL renderer, Playsim, UI |
| OpenGL renderer | Software renderer, OpenGL backend, Playsim, Base | UI, Base, 2D video |
| OpenGL backend | Platform, Base | OpenGL renderer, Platform |
| Sound | Platform, Base, Game, Assets | Playsim, UI, Lua bindings |
| Platform | Base, OpenGL backend, Startup, UI | UI, Network, Sound |
| Base | Playsim, Game, Network, UI | Network, Playsim, UI |

Some of these are not obvious:

- **The dependencies are circular.** Every module can reach every other one, so
  none can be built or tested on its own.
- **Base is not a clean bottom layer.** It calls back into the game.
- **The OpenGL renderer needs the software renderer.** The `r_*` files also own
  textures, sprites, skins and camera state, whichever renderer is active.
- **Assets depend heavily on Playsim.** The object tables in `info.c` point to
  action functions in `p_enemy.c` and other playsim files.
- **Network is more than networking.** `d_netcmd.c` defines many of the game's
  console variables and commands, which is why UI and Kart depend on it.

## 3. Modules

File names are relative to `src/` and omit `.c`.

### Startup

Initializes every subsystem and runs the main loop.

| File | Responsibility |
|---|---|
| `d_main` | `D_SRB2Main` (initialization), `D_SRB2Loop` (main loop), `D_Display` (frame composition) |
| `comptime` | Embeds build date, branch and commit |

### Network

Decides which tics can run and keeps machines synchronized. It is also used in
single player, where the local machine is the server.

| File | Responsibility |
|---|---|
| `d_clisrv` | Client/server protocol, joining, tic distribution, consistency checks |
| `d_net` | Packet delivery and acknowledgement |
| `d_netcmd` | Console variables, commands and synchronized game commands |
| `d_netfil` | Addon and file transfer |
| `i_tcp` | UDP/IP sockets (despite the name) |
| `mserv`, `http-mserv` | Master server client |
| `d_protocol` | `srb2kart://` links and replay download |
| `discord`, `stun` | Discord Rich Presence, when enabled |

### Game

Owns the high-level state: level, intermission, voting, title screen and so on
(`gamestate_t` in `g_state.h`).

| File | Responsibility |
|---|---|
| `g_game` | State transitions, building `ticcmd_t`, replays, ghosts, game data |
| `g_input` | Key, mouse and controller bindings |

### Playsim

The simulated world.

| File | Responsibility |
|---|---|
| `p_setup` | Level loading |
| `p_tick` | Tic order and the list of *thinkers* (things updated every tic) |
| `p_user` | Player update and cameras |
| `p_mobj` | Map objects (`mobj_t`): spawning, movement, states |
| `p_map`, `p_maputl` | Collision and spatial queries |
| `p_inter` | Touch and damage interactions |
| `p_enemy` | Object action functions (`A_*`) |
| `p_spec` | Linedef and sector specials |
| `p_floor`, `p_ceilng`, `p_lights` | Moving floors and ceilings, lighting effects |
| `p_polyobj`, `p_slopes` | Moving polygon objects, slopes |
| `p_sight`, `p_telept` | Line of sight, teleporting |
| `p_saveg` | Serialization of game state for saves, joining and rewind |

### Kart

| File | Responsibility |
|---|---|
| `k_kart` | Driving, drifting, items, positions, battle rules and the kart HUD |
| `k_director` | Automatic spectator camera target |
| `k_stats` | Player statistics |
| `k_bot` | Offline race bots: player slots, console commands, building each bot's `ticcmd_t` |
| `k_botnav` | Bot pathfinding: a grid graph of each map and routes to every checkpoint |
| `k_botline` | Bot racing line, speed profile and obstacle avoidance |

### Assets

| File | Responsibility |
|---|---|
| `w_wad` | Loads WAD, KART, PK3, SOC and Lua files, and gives access to their lumps |
| `info` | Built-in object types, states and sprite names |
| `sounds` | Built-in sound table |
| `dehacked` | SOC script parser and names of constants exposed to addons |
| `filesrch` | File search |

### Lua bindings

| File | Responsibility |
|---|---|
| `lua_script` | Interpreter lifecycle, script loading, state synchronization |
| `lua_hooklib` | Events that scripts can hook |
| `lua_baselib`, `lua_mathlib` | General game and math functions |
| `lua_mobjlib`, `lua_playerlib`, `lua_skinlib` | Objects, players, skins |
| `lua_maplib`, `lua_blockmaplib`, `lua_thinkerlib` | Map and world queries |
| `lua_infolib` | Object, state and sound tables |
| `lua_consolelib` | Commands and console variables |
| `lua_hudlib`, `lua_hudlib_drawlist` | HUD drawing |
| `lua_glib`, `lua_udatalib` | Global variable and userdata field access |

Saturn's additions to the Lua API are listed in [LUASTUFF.md](LUASTUFF.md).

### Lua VM

`blua/` is a modified Lua 5.1.4. Its file I/O library (`liolib`) is adapted to
the game's directories.

### UI

| File | Responsibility |
|---|---|
| `m_menu` | All menus |
| `m_textinput` | Text editing |
| `console` | In-game console |
| `hu_stuff` | Chat, fonts, scoreboard |
| `st_stuff` | In-level overlay, which calls the kart HUD |
| `y_inter` | Intermission and map voting |
| `f_finale`, `f_wipe` | Intro, title, credits, screen transitions |
| `am_map` | Automap |

### 2D video

| File | Responsibility |
|---|---|
| `v_video` | Patches, text, fills and palettes, for both renderers |
| `screen` | Resolution and video mode changes |
| `m_anigif`, `apng` | GIF and animated PNG capture |

### Software renderer and shared render data

| File | Responsibility |
|---|---|
| `r_main` | View setup and entry point (`R_RenderPlayerView`) |
| `r_bsp` | BSP traversal |
| `r_segs`, `r_plane`, `r_sky` | Walls, floors and ceilings, sky |
| `r_things` | Sprites and skins |
| `r_draw` | Pixel drawers (includes `r_draw8.c`) |
| `r_data` | Textures, flats and colormaps |
| `r_patch`, `r_patchrotation` | Patch conversion and rotation |
| `r_portal`, `r_splats` | Portals, floor splats |
| `r_fps` | Interpolation and frame rate cap |

### OpenGL renderer

| File, in `hardware/` | Responsibility |
|---|---|
| `hw_main` | Scene traversal and entry point (`HWR_RenderPlayerView`) |
| `hw_bsp`, `hw_clip` | Level geometry, visibility clipping |
| `hw_batching` | Groups polygons to reduce draw calls |
| `hw_cache` | Converts game graphics to GL textures |
| `hw_draw` | 2D drawing |
| `hw_shaders` | GLSL shaders |
| `hw_portal` | Portals |
| `hw_md2`, `hw_md2load`, `hw_md3load`, `hw_model` | 3D models |
| `u_list` | Linked-list helper |

### OpenGL backend

`hardware/r_opengl/r_opengl` makes the OpenGL calls. The renderer calls its
`GL_*` functions, declared in `hardware/hw_gl.h`.

### Sound

`s_sound` selects sounds and music, positions them and manages channels.
Playback is done by the platform layer.

### Platform

The rest of the game reaches the platform through the `i_*.h` headers.

| File, in `sdl/` | Responsibility |
|---|---|
| `i_main` | Process entry point |
| `i_system` | Joystick and console input, timers, files, shutdown, crash reports |
| `i_video` | Window, renderer selection, keyboard, mouse and controller events |
| `ogl_sdl` | OpenGL context and buffer swap |
| `mixer_sound` | Sound and music playback |
| `i_threads` | Threads and mutexes |
| `i_net` | Network driver setup |
| `hwsym_sdl` | Dynamic symbol lookup |
| `dosstr`, `endtxt` | String helpers, exit text |

### Base

| File | Responsibility |
|---|---|
| `z_zone` | Tagged memory allocator (`Z_Malloc`, `PU_*` tags) |
| `command` | Command buffer and console variable system |
| `m_fixed`, `tables`, `m_bbox` | Fixed-point math, trigonometry tables, bounding boxes |
| `m_random` | Synchronized and unsynchronized random numbers |
| `i_time` | Game clock |
| `m_misc` | Config files, screenshots, file helpers |
| `m_argv` | Command-line arguments |
| `m_cheat`, `m_cond` | Cheats and debug commands, unlockables |
| `m_perfstats` | Performance overlay |
| `m_queue`, `m_aatree`, `qs22j` | Queue, balanced tree, sorting |
| `md5`, `lzf`, `string` | Checksums, compression, string helpers |
| `b_bot` | Follower bot left over from SRB2, not used. The race bots are `k_bot*` ([Kart](#kart)) |

## 4. Runtime flow

### Startup

```text
main                         sdl/i_main.c
├── I_StartupSystem          SDL initialization
├── D_SRB2Main               d_main.c
│   ├── IdentifyVersion      locate the game data
│   ├── Z_Init               memory
│   ├── load and verify game files
│   ├── I_StartupGraphics    window and renderer
│   ├── register commands, load config
│   ├── M_Init, R_Init       menus, render data
│   ├── sound, music, HUD
│   └── title screen, map or replay
└── D_SRB2Loop               never returns
```

### One iteration of the main loop

```text
D_SRB2Loop
├── TryRunTics                        d_clisrv.c, when a new tic is due
│   ├── COM_BufTicker                 queued console commands
│   ├── NetUpdate
│   │   ├── Local_Maketic             poll input, build local ticcmds
│   │   ├── send and receive packets
│   │   ├── SV_Maketic                server: close the tic
│   │   └── M_Ticker, CON_Ticker      menus and console
│   └── for each tic ready to run
│       └── G_Ticker                  g_game.c
│           ├── P_Ticker              in a level
│           │   ├── Lua PreThinkFrame
│           │   ├── P_PlayerThink     calls K_KartPlayerThink
│           │   ├── P_RunThinkers     objects and moving world
│           │   ├── P_PlayerAfterThink
│           │   ├── Lua ThinkFrame
│           │   ├── specials, game rules, ghosts
│           │   ├── Lua PostThinkFrame
│           │   └── director and cameras
│           └── or the ticker of the current game state
├── D_Display                         when a frame is due
│   ├── R_RenderPlayerView or HWR_RenderPlayerView
│   ├── HUD, menu, console
│   └── I_FinishUpdate                present the frame
├── S_UpdateSounds
├── LUA_Step                          clears the Lua stack if something was left on it
└── sleep until the frame cap allows the next iteration
```

### Path of an input

1. SDL reports an event and `sdl/i_video.c` (`I_GetEvent`) queues it with
   `D_PostEvent`. Joystick polling is in `sdl/i_system.c`.
2. `D_ProcessEvents` offers it to the menu and console, then to `G_Responder`.
3. `G_BuildTiccmd` turns the control state into a `ticcmd_t`.
4. The network module assigns the command to a tic and shares it.
5. `G_Ticker` copies it to the player.
6. `P_PlayerThink` and `K_KartPlayerThink` act on it.

### Race bots

Race bots exist only in offline games. They are players without a network
node, and the AI takes the place of steps 1 to 4 above.

| When | Call | From |
|---|---|---|
| Startup | `K_RegisterBotCvars` | `d_netcmd.c` |
| Starting from the Multiplayer menu | `K_SetOfflineRace` | `m_menu.c` |
| Map change, before `G_InitNew` | `K_UpdateRaceBots` adds or removes bots | `d_netcmd.c` |
| Level setup | `K_BotNavReset` | `p_setup.c` |
| Every tic | `K_BuildBotTiccmd` replaces the copied command of bot (and autopilot) players | `G_Ticker`, `g_game.c` |
| Leaving the game | `K_ClearRaceBots` | `d_clisrv.c` |

The design, the algorithms and the developer commands are in
[RACING_BOT.md](RACING_BOT.md).

## 5. Making changes

### Where to start

| To change | Start in |
|---|---|
| Driving, drifting, items | `k_kart.c`, then `p_user.c` |
| Collision | `p_map.c`, `p_inter.c` |
| An object type | `info.h`, `info.c`, `dehacked.c` (names) |
| A map special | `p_spec.c` |
| Race HUD | `K_drawKartHUD` in `k_kart.c`, `st_stuff.c` |
| A menu | `m_menu.c` |
| A setting or command | `d_netcmd.c`, or the module that owns it |
| A control | `g_input.h`, `g_input.c`, `G_BuildTiccmd`, `m_menu.c` |
| Something visual in the world | Both `r_*` and `hardware/hw_*` |
| A function or field for addons | The matching `lua_*lib.c` |
| A new source file | `OBJS` in `src/Makefile`, and `src/CMakeLists.txt` |
| Race bots | `k_bot.c`, `k_botnav.c`, `k_botline.c`; read [RACING_BOT.md](RACING_BOT.md) first |

### Rules that keep netplay and replays working

- Simulation code must depend only on synchronized state and ticcmds, never on
  frame rate, the local camera, local settings or wall-clock time.
- Use fixed point (`fixed_t`), not floating point, in the simulation.
- Use `P_Random*` in the simulation and `M_Random*` for local-only effects.
  Adding or removing a `P_Random*` call breaks compatibility with existing
  replays.
- Settings that affect gameplay need `CV_NETVAR`. Player-triggered actions
  outside the ticcmd are sent as NetXCmds (`RegisterNetXCmd`, `SendNetXCmd`).
- New fields in synchronized structures must be saved and loaded in `p_saveg.c`,
  in the same order.

### Rules for race bots

- Online play must not change. Bot code in shared files is gated by
  `K_OfflineRaceActive()` or `player_t.racebot`, or cannot fire for a human
  player ([RACING_BOT.md §2](RACING_BOT.md#2-the-hard-rule-online-is-untouched)).
- The AI never calls `P_Random*` and only reads the world.
- The simulation never branches on `racebot`, which replays don't store.
- Bots have no network node: code that indexes `playernode[]` must skip them.

## 6. Third-party libraries

### Linked in the Linux build

| Library | Purpose | Used in |
|---|---|---|
| SDL2 | Window, input, audio device, timers, threads, GL context | `sdl/` |
| SDL2_mixer | Sound mixing and music decoding | `sdl/mixer_sound.c` |
| libopenmpt | Tracker music | `sdl/mixer_sound.c`, `s_sound.c` |
| Game Music Emu (libgme) | Video game music formats | `sdl/mixer_sound.c` |
| libpng | Screenshots, animated PNG, model textures | `m_misc.c`, `apng.c`, `hardware/hw_md2.c` |
| zlib | PK3 and compressed audio data | `w_wad.c`, `sdl/mixer_sound.c` |
| libcurl | Master server, HTTP addon and replay downloads | `http-mserv.c`, `d_netfil.c`, `d_protocol.c` |
| libbacktrace | Crash stack traces (linked statically) | `sdl/i_main.c`, `sdl/i_system.c` |
| OpenGL | Hardware rendering (loaded at runtime through SDL) | `hardware/r_opengl/`, `sdl/ogl_sdl.c` |

```mermaid
flowchart LR
    platform["Platform"] --> sdl["SDL2"]
    platform --> mixer["SDL2_mixer"]
    platform --> mpt["libopenmpt"]
    platform --> gme["libgme"]
    platform --> bt["libbacktrace"]
    platform --> zlib["zlib"]
    sound["Sound"] --> mpt
    data["Assets"] --> zlib
    video2d["2D video"] --> png["libpng"]
    base["Base"] --> png
    hwr["OpenGL renderer"] --> png
    net["Network"] --> curl["libcurl"]
    glbackend["OpenGL backend"] --> gl["OpenGL"]
```

### Copied into the source tree

These are compiled as part of the game and need no installation.

| Component | Location | Purpose |
|---|---|---|
| Lua 5.1.4, modified | `src/blua/` | Addon scripting |
| liblzf 1.7 | `src/lzf.c` | Compression |
| MD5, from the GNU C Library | `src/md5.c` | File checksums |
| qs22j, by Raymond Gardner | `src/qs22j.c` | Sorting |
| apng, by James R. | `src/apng.c` | Animated PNG writing |
| strcasestr, by James R. | `src/strcasestr.c` | Case-insensitive search |

### Optional or platform-specific

| Library | When it is used | Purpose |
|---|---|---|
| Discord RPC | Make: Windows by default, elsewhere with `HAVE_DISCORDRPC=1`. CMake: off by default | Rich presence |
| MiniUPnP | 32-bit Windows by default | Router port forwarding |
| Dr. MinGW | 32-bit Windows | Crash reports, in place of libbacktrace |
| GNU gettext | With `GETTEXT=1` | Translations |

`libs/` holds copies of the libraries for Windows builds. The Linux build uses
the system's packages.

## 7. Tools

### Required to build

| Tool | Purpose |
|---|---|
| GCC | C compiler, also generates header dependencies |
| CMake | Build system described in [BUILDING.md](BUILDING.md) |
| GNU Make | Run by CMake; also runs the Makefiles that GitLab CI uses |
| GNU binutils | Linker, and `objcopy` to separate debug symbols |

The Makefiles also need pkg-config, `sdl2-config`, `libpng-config`,
`curl-config` and a POSIX shell (for `comptime.sh`).

### Optional

Variables such as `CC=clang` or `USEASAN=1` are for the Makefiles.

| Tool | Purpose | How it is enabled |
|---|---|---|
| Git | Embeds branch and commit | Automatic |
| Clang | Alternative compiler | `CC=clang` |
| ccache, distcc | Faster compilation | `CCACHE=1`, `DISTCC=1` |
| MinGW-w64 | Windows builds | `MINGW=1` or `MINGW64=1` |
| Valgrind | Memory debugging | `VALGRIND=1` |
| AddressSanitizer | Memory debugging | `USEASAN=1` |
| gprof | Profiling | `PROFILEMODE=1` |
| msgfmt | Compiles translations | `GETTEXT=1` |
| appimagetool | Linux packaging | `APPIMAGE=1` |
| Doxygen | API reference from source comments | `Doxyfile` |
| GitLab CI | Automated builds | `.gitlab-ci.yml` |

The repository also contains older configurations for Travis CI, AppVeyor,
CircleCI, Debian packaging and several IDEs.
