# Console commands and settings

The console commands and settings for the features listed in the
[README](../README.md). Open the console with `` ` `` (the key under Esc), by
default.

## Commands

| Command | What it does |
|---|---|
| `addfilelocal <file>` | Like `addfile`, but completely client sided. For those who want to use things like their custom HUD in netgames. |
| `showmusiccredit` | Shows the current music track again |
| `listskins` | Lists all skins currently loaded |
| `map <map>` | Changes map. Saturn added a small cooldown, because spamming it caused a crash. |

## Settings

| Setting | Values (default) | What it does |
|---|---|---|
| `maxdemosize` | 10 to 100 (10) | Maximum replay size, in MiB |
| `connectawaittime` | 1 to 60, or `Inf` (5) | Minutes to wait to join a full server |
| `downloadspeed` | 1 to 300 (300) | HTTP addon download speed |
| `chatlogsize` | 8 to 256 (64) | Number of chat messages kept in the log |
| `showallmaps` | `Yes` / `No` (`No`) | Shows all maps in the map select screen, including hidden and hell maps |
| `maptitle` | `On` / `Off` (`On`) | The stage title card |
| `gr_screentextures` | `Off` / `Wipes Only` / `All` (`All`) | OpenGL screen textures. Turning them off is a large gain on low-end hardware, but breaks intermission backgrounds, heat wave effects and the like. |
| `r_ffloorclip` | `On` / `Off` (`On`) | Software renderer only: faster on maps with many floor-over-floor sectors |
| `ps_thinkframe_page` | 1 and up (1) | Page of the Lua perfstats display |

## Race bots

The commands for offline race bots are in
[RACING_BOT.md §8.1](RACING_BOT.md#81-running-a-race-with-bots-developer-commands).
