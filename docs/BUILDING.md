# Building SRB2Kart Saturn

These steps are for 64-bit x86 Linux and were tested on Debian 13 (trixie) with
GCC 14.2 and CMake 3.31. Other platforms and compilers are not covered here.

Build with CMake. The Makefiles in the repository are still used by GitLab CI,
but are not covered here.
See [BUILD_CONSOLIDATION.md](BUILD_CONSOLIDATION.md) for the plan to remove them.

Run all commands from the repository root.

## 1. Install the dependencies

On Debian 13:

```sh
sudo apt update
sudo apt install build-essential cmake libsdl2-dev libsdl2-mixer-dev \
    libpng-dev zlib1g-dev libcurl4-openssl-dev libgme-dev libopenmpt-dev
```

| Package | Provides |
|---|---|
| `build-essential` | GCC, GNU Make (run by CMake), binutils and the C library headers |
| `cmake` | CMake |
| `libsdl2-dev` | SDL2 |
| `libsdl2-mixer-dev` | SDL2_mixer |
| `libpng-dev` | libpng |
| `zlib1g-dev` | zlib |
| `libcurl4-openssl-dev` | libcurl |
| `libgme-dev` | Game Music Emu |
| `libopenmpt-dev` | libopenmpt |

The build also links libbacktrace, which Debian's GCC already includes.

Git is optional. The build uses it to embed the branch and commit in the game.

Only this step needs network access or a local package mirror. The remaining
steps work offline. The game data is not needed to build.

## 2. Build

Release build (the default):

```sh
cmake -S . -B build
cmake --build build -j"$(nproc)"
```

Debug build (no optimization, extra runtime checks):

```sh
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug -j"$(nproc)"
```

**Read the warnings printed by the first command.** A missing library does not
stop CMake: it warns and leaves that feature out. Without SDL2, it warns and
builds no game at all.

A successful build ends with `Built target SRB2SDL2`. The debug build currently
prints a few compiler warnings, which don't stop it.

## 3. Find the output

| Build | Executable | Debug symbols |
|---|---|---|
| Release | `build/bin/Linux64/Release/lsdl2srb2kart` | `build/bin/Linux64/Release/lsdl2srb2kart.debug` |
| Debug | `build/debug/bin/Linux64/Debug/lsdl2srb2kart` | `build/debug/bin/Linux64/Debug/lsdl2srb2kart.debug` |

## 4. Rebuild after changes

Repeat only the `cmake --build` command from step 2. It picks up edits to
sources, headers and CMake files, as well as new commits and branch switches.

Start from scratch if you installed, removed or updated a library or the
compiler, as CMake doesn't reliably detect these changes:

```sh
rm -rf build
```

This deletes both the release and the debug build. Then repeat step 2.

## 5. Run without network access

The game needs its data files (`srb2.srb` and the `.kart` files), which it looks
for in `$SRB2WADDIR`, the current directory and `~/.srb2kart`.

To play with no network access at all:

```sh
unshare --map-current-user --net ./build/bin/Linux64/Release/lsdl2srb2kart
```

`unshare` comes with util-linux and doesn't need root. Online play can't work
when the game is started this way. Start the executable directly for that.
