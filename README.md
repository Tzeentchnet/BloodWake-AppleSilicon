# Blood Wake Recomp for Apple Silicon

Blood Wake (Xbox, 2001) running natively on Apple Silicon Macs. The game's own
program is translated from your disc into C with
[xboxrecomp](https://github.com/sp00nznet/xboxrecomp), compiled for arm64 with
Apple Clang, and drawn with a Metal renderer written for this port.

This is a fork of
[Blood Wake Recomp](https://github.com/minimalice92/bloodwake-recomp), the
Windows version. If you want the Windows game, its launcher or its installer,
use that project.

You need your own North American retail copy of the game. This repository does
not contain it or download it, and it is not affiliated with the game's or
hardware's rights holders.

## Status

This is a development build, not a finished release.

| Area | On Apple Silicon today |
| --- | --- |
| Playing the game | Boots, menus work, and the game is playable. Confirmed by hands-on play. |
| Graphics | Metal, drawn at up to your display's resolution, 4:3 picture only. |
| Frame rate | Original runs at the console's 30 FPS. Remastered held about 60 FPS at 2560x1920 in the one Battle Mode scene measured on an Apple M5. |
| Controls | Keyboard, with optional mouse. **Gamepads do not work yet.** |
| Sound | On by default through CoreAudio. Not yet checked by ear for quality or dropouts. |
| Editions | Original and Remastered both run. Remastered lacks the features listed in [EDITIONS.md](docs/EDITIONS.md). |
| Not yet tested | Saves across restarts, movies, split screen and most missions. |

[CURRENT_STATUS.md](docs/CURRENT_STATUS.md) has the details and the evidence.

## Install

You need:

- An Apple Silicon Mac with macOS 13 or newer. Only macOS 27 has been tested.
- Your own North American retail Blood Wake disc image or extracted disc
- About 3.4 GB of free space and an internet connection

1. Download the disk image from
   [Releases](https://github.com/Tzeentchnet/BloodWake-AppleSilicon/releases)
   and open **Blood Wake Setup** in it.
2. macOS will say it could not verify the app, because this project has no paid
   Apple Developer ID. Click **Done**, open **System Settings > Privacy &
   Security**, and click **Open Anyway** next to Blood Wake Setup.
3. Choose your copy of the game and click **Install**. If Apple's Command Line
   Tools are missing, Setup asks macOS to install them first.

Setup contains no part of the game. It checks your copy, builds the game on your
Mac (2 minutes on an Apple M5 with a fast connection), and puts two apps in
Applications: **Blood Wake**, the game as it shipped, and **Blood Wake
Remastered**. The same app updates and uninstalls. [BUILDING.md](docs/BUILDING.md#the-installer) says what it puts where
and how to run it from Terminal instead.

The rest of this page builds the game by hand, which suits changing the code.

## Requirements for building by hand

- An Apple Silicon Mac
- Xcode Command Line Tools
- CMake 3.20 or newer
- SDL2 2.0.14 or newer
- Python 3.13 and Git
- About 2.6 GB of free space
- Your own North American retail Blood Wake disc image or extracted disc

## Quick start

From the repository root, set up the tools and the pinned toolkit:

```sh
git config core.hooksPath tools/git-hooks
python3.13 -m venv build/venv
build/venv/bin/python -m pip install capstone==5.0.9

git clone https://github.com/sp00nznet/xboxrecomp.git build/xboxrecomp
git -C build/xboxrecomp checkout --detach 343b6d8901723b37ce568b2418c5df4e1fe1d223
```

Check your disc and translate its program:

```sh
build/venv/bin/python tools/build_from_disc.py \
  --disc "/path/to/your/disc.iso" \
  --install-dir game/prepare \
  --toolkit build/xboxrecomp \
  --prepare-only
```

Build the game. `BW_EXPERIMENTAL_MACOS_KEYBOARD_HOOK=ON` is required: a build
without it starts, but nothing can control it. The first line tells CMake where
Homebrew keeps SDL2:

```sh
export CMAKE_PREFIX_PATH="$(brew --prefix sdl2)"

cmake -S . -B build/bloodwake-macos \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DXBOXRECOMP_DIR="$PWD/build/xboxrecomp" \
  -DBW_GEN_DIR="$PWD/game/prepare/work/gen" \
  -DPython3_EXECUTABLE="$PWD/build/venv/bin/python" \
  -DBW_EXPERIMENTAL_MACOS_KEYBOARD_HOOK=ON

cmake --build build/bloodwake-macos --target bloodwake --parallel
```

Play:

```sh
BW_GAME_DIR="$PWD/game/prepare/game/disc" \
BW_MACOS_KEYBOARD_HOOK=1 \
BW_MOUSE=1 \
BW_METAL_QUINCUNX_APPROX=1 \
BW_METAL_RENDER_SCALE=auto \
./build/bloodwake-macos/bloodwake
```

| Switch | Why it is there |
| --- | --- |
| `BW_GAME_DIR` | Where the unpacked disc is. |
| `BW_MACOS_KEYBOARD_HOOK=1` | Connects the keyboard and mouse to the game. |
| `BW_MOUSE=1` | Optional. Turns on the gameplay mouse. |
| `BW_METAL_QUINCUNX_APPROX=1` | Lets the renderer approximate one Xbox anti-aliasing filter the game uses. Without it, the game stops when it reaches that filter. |
| `BW_METAL_RENDER_SCALE=auto` | Draws at your window's resolution. Original otherwise draws at 640x480; Remastered does this by default. |

Add `BW_EDITION=remastered` to play Remastered. To avoid typing the switches
each time, [put them in the settings file](docs/SETTINGS.md#save-your-switches).

[BUILDING.md](docs/BUILDING.md) explains each step and common problems.

## Controls

| Key | Xbox control |
| --- | --- |
| W A S D, or keypad 8 4 2 6 | Left stick |
| I J K L | Right stick |
| Arrow keys | D-pad |
| Z, X, C, V | A, B, X, Y |
| 1, 3 | Left and right triggers. The left one fires the guns. |
| Q, E | White, Black. Black moves or hides the HUD. |
| Enter, Backspace | Start, Back |
| Shift, Ctrl | Left and right stick click |
| F1 | Settings panel. The game keeps running while it is open. |

With the mouse on, hold the right mouse button to steer. Escape, F1 or
switching to another app releases the pointer. Menus use the keyboard; you
cannot click on them.

## Documentation

**Play and build**

- [Building](docs/BUILDING.md): the installer, build steps, options and troubleshooting
- [Settings](docs/SETTINGS.md): every setting, and whether it works on Metal
- [Editions](docs/EDITIONS.md): what Original and Remastered do on a Mac

**Project state**

- [Current status](docs/CURRENT_STATUS.md): what works, what doesn't, what's next
- [Validation](docs/VALIDATION.md): test results and measured runs
- [Work completed](docs/WORK_COMPLETED.md): what has been implemented
- [Native feature roadmap](docs/NATIVE_FEATURE_ROADMAP.md): planned features and what blocks them

**How the port works**

- [Port guide](docs/APPLE_SILICON_HANDOFF.md): how the macOS port is put together, and rules to keep when changing it
- [Diagnostics](docs/DIAGNOSTICS.md): the sandboxed test runner and its options
- [Lighting and rendering](docs/LIGHTING_RENDERING.md), [Metal quality](docs/METAL_QUALITY.md) and [Metal pipeline artifacts](docs/METAL_PIPELINE_ARTIFACT.md)
- [Water rendering](docs/WATER_RENDERING.md), with its [modernization plan](docs/water/MODERNIZATION.md) and [task list](docs/water/ROADMAP.md)
- [Performance task list](docs/performance/ROADMAP.md) and [measurements](docs/performance/EVIDENCE.md)
- [Upstream baseline](docs/UPSTREAM_BASELINE.md) and [toolkit and portability notes](docs/UPSTREAM_ISSUES.md)
- [GPU capture fixture](docs/GPU_CAPTURE.md) and [guest-memory inventory](docs/GUEST_MEMORY_INVENTORY.md)

## Privacy and legal

Keep disc images, unpacked files, generated C, binaries, saves, logs, traces,
archives and captures private. Do not commit or share anything made from the
game. See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution and takedown
guidance.

Blood Wake is by Stormfront Studios and was published by Microsoft Game
Studios. This fork builds on Blood Wake Recomp, xboxrecomp and xemu. See
[credits](docs/CREDITS.md), [NOTICE.md](NOTICE.md), [LICENSE](LICENSE) and
[LICENSES/](LICENSES/) for attribution and licence details.
