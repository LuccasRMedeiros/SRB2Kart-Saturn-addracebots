# Moving to CMake only

**Status: not done.** The Makefiles are still in the repository. This records the
goal and what has to be handled first (checked 2026-12-18).

## Goal

One build recipe: keep CMake, remove the Makefiles.

## What we know

- CMake is confirmed to build on 64-bit x86 Linux only
  (see [BUILDING.md](BUILDING.md)).
- `.gitlab-ci.yml` builds with `make` only: Linux amd64, i386 and arm64,
  Windows 32 and 64-bit, and Clang. The `origin` remote is on GitHub, so these
  jobs are not expected to run for this fork.
- CI builds with `ERRORMODE=1` (warnings are errors). No equivalent was found in
  the CMake files, nor for `USEASAN=1` (AddressSanitizer).
- The CMake files have some MinGW handling, but a Windows build with CMake has
  not been tried.
- Removing the Makefiles without testing that drops the known Windows build.

## Files involved

| Files | Note |
|---|---|
| `Makefile`, `src/Makefile`, `src/Makefile.cfg`, `src/*/Makefile.cfg`, `src/sdl/SRB2Pandora/Makefile.cfg`, `src/sdl/Make*.cfg` | The Make build itself |
| `comptime.mk`, `cpdebug.mk` | Used by the Code::Blocks and Dev-C++ projects |
| `.gitlab-ci.yml`, `.travis.yml`, `appveyor.yml`, `.circleci/` | CI configurations that run `make` |
| `SRB2.cbp`, `Srb2.dev` | IDE projects that use the `.mk` files |
| `Android.mk`, `android/Android.mk`, `src/Android.mk` | A separate Android build; decide on its own |
| `debian-template/` | Its notes call `make`; check the packaging before removing |

This list comes from a search for file names and `make` calls; it may not be
complete.

## Before removing

1. Decide which platforms the project supports.
2. Build each of them with CMake.
3. Decide whether warnings-as-errors and AddressSanitizer options are wanted in
   CMake.

## Documents to update afterwards

[BUILDING.md](BUILDING.md), [ARCHITECTURE.md](ARCHITECTURE.md),
[profiling.md](profiling.md) (lists `make` options) and
[RACING_BOT.md](RACING_BOT.md) (mentions the Makefile).
