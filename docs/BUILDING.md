# Building SRB2Kart Saturn

These steps are for 64-bit x86 Linux and were tested on Debian 13 (trixie) with
GCC 14.2 and GNU Make 4.4. Other platforms and compilers have not been tested.

Build with GNU Make. The CMake files in the repository are not covered here.

Run all commands from the repository root.

## 1. Install the dependencies

On Debian 13:

```sh
sudo apt update
sudo apt install build-essential pkgconf libsdl2-dev libsdl2-mixer-dev \
    libpng-dev zlib1g-dev libcurl4-openssl-dev libgme-dev libopenmpt-dev
```

| Package | Provides |
|---|---|
| `build-essential` | GCC, GNU Make, binutils and the C library headers |
| `pkgconf` | `pkg-config`, used by the Makefile to locate libraries |
| `libsdl2-dev` | SDL2 |
| `libsdl2-mixer-dev` | SDL2_mixer |
| `libpng-dev` | libpng |
| `zlib1g-dev` | zlib |
| `libcurl4-openssl-dev` | libcurl |
| `libgme-dev` | Game Music Emu |
| `libopenmpt-dev` | libopenmpt |

The build also links libbacktrace, which Debian's GCC already includes.

Git is optional. The build uses it to embed the branch and commit in the game.
Without Git metadata, `pre-build` may print `Error 1 (ignored)`, which is
harmless.

Only this step needs network access or a local package mirror. The remaining
steps work offline.

## 2. Build

Release build:

```sh
make -C src LINUX64=1 -j"$(nproc)"
```

Debug build (no optimization, extra runtime checks):

```sh
make -C src LINUX64=1 DEBUGMODE=1 -j"$(nproc)"
```

A successful build ends with `Build is done`. The debug build currently prints a
few compiler warnings, which don't stop it.

## 3. Find the output

| Build | Executable | Debug symbols |
|---|---|---|
| Release | `bin/Linux64/Release/lsdl2srb2kart` | `bin/Linux64/Release/lsdl2srb2kart.debug` |
| Debug | `bin/Linux64/Debug/lsdl2srb2kart` | `bin/Linux64/Debug/lsdl2srb2kart.debug` |

## 4. Rebuild after changes

Repeat the build command from step 2. Make recompiles the files affected by
your edits, including changes to headers and `#include`s.

Clean before building only if you did any of the following:

- changed the options passed to `make`
- changed a Makefile or `.cfg` build file, including by pulling or switching branches
- moved a `.c` file to another directory
- updated the compiler or a library

Make does not detect these changes. Skipping the clean can break the build, or
produce an executable containing outdated objects without reporting any error.

Release and debug objects are separate, so clean each configuration you use.

Release:

```sh
make -C src LINUX64=1 clean
make -C src LINUX64=1 -j"$(nproc)"
```

Debug:

```sh
make -C src LINUX64=1 DEBUGMODE=1 clean
make -C src LINUX64=1 DEBUGMODE=1 -j"$(nproc)"
```

Run `clean` as its own command, as shown, and not in the same parallel `make`
invocation as the build. It removes object files and generated dependency
information, and leaves the previous executable in place until the next
successful build replaces it.
