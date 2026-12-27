# Building on Apple Silicon

There are two ways to get the game running: [the installer](#the-installer), or
the steps after it, which explain the [quick start](../README.md#quick-start) and
suit changing the code. Either way everything happens on your own Mac: your
disc's files, the C code generated from them and the program you build never
leave it.

## The installer

**Blood Wake Setup**, from
[Releases](https://github.com/Tzeentchnet/BloodWake-AppleSilicon/releases), is a
window over `installer/macos/setup.sh`. You can run that script from a clone
instead, which also avoids macOS's warning about an unverified app:

```sh
installer/macos/setup.sh --own-the-game --disc "/path/to/your/disc.iso"
```

It needs Apple's Command Line Tools and nothing else. It downloads fixed versions
of Python, CMake, capstone, SDL2 and the toolkit (about 90 MB), checks each
against a SHA-256, and runs steps 2 to 4 below. It does not use Homebrew.

| What | Where |
| --- | --- |
| The two apps | `/Applications`, or `~/Applications` if you cannot write there |
| The game's files, the source and the build tools, about 2.2 GB | `~/Library/Application Support/Blood Wake Recomp` |
| Messages from the last two runs | `run/original` and `run/remastered` in that folder |
| Saves and settings | [As for any build](#where-your-files-are), and shared with it |

- **Editions.** Each app always starts its own edition, so F1's Edition setting
  has no effect in them. The mouse is off until you turn it on in F1.
- **Updating.** Open a newer Setup and click **Update**, or run the script without
  `--disc`. It builds again from the copy already installed.
- **Uninstalling.** Click **Uninstall**, or run
  `installer/macos/setup.sh --uninstall`. Saves, settings and your disc image are
  kept.
- **If the game stops with an error**, the app shows the last messages and can
  open the log.

`--app-dir`, `--data-dir` and `--jobs` change where things go and how many
compilers run; `--help` explains them.

### Making a release

```sh
python3 installer/macos/build_setup.py
```

This puts the repository's tracked files into Blood Wake Setup and writes a disk
image to `installer/out`. It refuses uncommitted changes and anything that must
never ship. The version is `VERSION` in `installer/macos/mac_setup.py`; tag
releases `mac-v<version>`, because the plain `v` tags are upstream's. The app is
signed "ad hoc", so people who download it have to allow it in System Settings.

## 1. Install the tools

| Tool | Version | Notes |
| --- | --- | --- |
| Mac | Apple Silicon | Intel Macs are not supported. Python must also be a native arm64 build. |
| Xcode Command Line Tools | current | `xcode-select --install`. The full Xcode is optional; see [Metal shaders](#metal-shaders). |
| CMake | 3.20 or newer | |
| SDL2 | 2.0.14 or newer | Window, keyboard, mouse and sound output |
| Python | 3.13 | 3.10 or newer runs, but the published fingerprints were made with 3.13. |
| capstone | exactly 5.0.9 | `pip install capstone==5.0.9`. The other packages in `tools/requirements.txt` are not needed for this build. |

CMake must be able to find SDL2. With Homebrew, run this in each
new Terminal window before configuring:

```sh
export CMAKE_PREFIX_PATH="$(brew --prefix sdl2)"
```

Turn on the commit guard in your clone. It stops game files and generated code
from being committed:

```sh
git config core.hooksPath tools/git-hooks
```

## 2. Get the toolkit

The build needs xboxrecomp v0.17.0 at one exact commit:

```sh
git clone https://github.com/sp00nznet/xboxrecomp.git build/xboxrecomp
git -C build/xboxrecomp checkout --detach 343b6d8901723b37ce568b2418c5df4e1fe1d223
```

Keep this checkout clean. The build script, the diagnostic runner and CMake
all check it.

## 3. Prepare the game

```sh
build/venv/bin/python tools/build_from_disc.py \
  --disc "/path/to/your/disc.iso" \
  --install-dir game/prepare \
  --toolkit build/xboxrecomp \
  --prepare-only
```

`--disc` takes a folder with your disc's files, an Xbox ISO (XISO) or a full
disc image. The script:

1. works out which of those you gave it;
2. checks the toolkit commit;
3. copies the disc's files to `game/prepare/game/disc`;
4. checks every file against `fingerprints/retail.json`, which only an
   unmodified North American retail copy passes;
5. translates the game's program to C in `game/prepare/work/gen`; and
6. checks that C against `fingerprints/generated.json`. These are hashes, so a
   match shows your translation equals the project's without publishing any
   code. On macOS the check also accepts files that differ only in line
   endings.

Running it again replaces `work/gen`. To rebuild the program, you only need
step 4.

**If you prepared the game before 2026-12-25, prepare it again.** The
fingerprints now describe xboxrecomp v0.17.0's translation, and the build
refuses older ones. You don't need the disc: use your existing copy with
`--disc game/prepare/game/disc`. Your saves and settings are not touched.

### Script options

| Option | What it does |
| --- | --- |
| `--disc <folder or image>` | Your copy of the game. Required. |
| `--install-dir <folder>` | Where the game goes. Created if needed. Required. |
| `--toolkit <folder>` | A clean xboxrecomp checkout at the pinned commit. Without it, the script downloads that commit and checks its SHA-256. |
| `--work-dir <folder>` | Where the generated C, the build and `logs/` go. Default: `<install-dir>/work`. It can be on another volume. |
| `--jobs N` | Parallel compile jobs. |
| `--check-only` | Only identify and check your copy. Nothing is unpacked. |
| `--prepare-only` | Stop after step 6 above, without building. |
| `--progress json` | Print one JSON object per line, for other programs to read. |

Without `--prepare-only` the script also builds the game, with keyboard support
included, and puts it in the install folder. You can then skip step 4 and play
from there:

```sh
cd game/prepare
BW_MACOS_KEYBOARD_HOOK=1 BW_METAL_QUINCUNX_APPROX=1 ./build/Release/bloodwake
```

This guide builds in a separate step so that you can change the source and
rebuild without translating the game again.

### Exit codes

| Code | Meaning |
| --- | --- |
| 0 | Done. |
| 2 | Not a supported, unmodified retail copy. |
| 3 | Something needed is missing; the message says what. |
| 4 | Translating the program failed. |
| 5 | The generated C doesn't match the fingerprints, usually because of a different capstone or toolkit version. |
| 6 | The build failed. |
| 7 | Not enough disk space, or a file couldn't be read or written. |

## 4. Build the program

```sh
cmake -S . -B build/bloodwake-macos \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DXBOXRECOMP_DIR="$PWD/build/xboxrecomp" \
  -DBW_GEN_DIR="$PWD/game/prepare/work/gen" \
  -DPython3_EXECUTABLE="$PWD/build/venv/bin/python" \
  -DBW_EXPERIMENTAL_MACOS_KEYBOARD_HOOK=ON

cmake --build build/bloodwake-macos --target bloodwake --parallel
```

The build reads `game/prepare/work/gen` and never changes it. Keep the build
folder private, like the generated C: both contain code translated from the
game.

| CMake option | Default | What it does |
| --- | --- | --- |
| `BW_EXPERIMENTAL_MACOS_KEYBOARD_HOOK` | `OFF` | Compiles in keyboard and mouse input. Needed to play. |
| `BW_EXPERIMENTAL_SYNTHETIC_INPUT` | `OFF` | Adds scripted input for [diagnostics](DIAGNOSTICS.md). Needs the hook as well. |
| `BW_METAL_OFFLINE_SHADERS` | `ON` | Compiles the Metal shaders during the build when the tools are available. |

### Metal shaders

The shaders are in `src/gpu/bw_metal_shaders.metal`. If your Xcode provides
`metal` and `metallib`, the build compiles them and embeds the result.
Otherwise CMake prints a warning and embeds the source, which the game
compiles each time it starts. Both work.

The Command Line Tools alone may not include the Metal compiler. With the full
Xcode selected, install and check it with:

```sh
xcodebuild -downloadComponent metaltoolchain
xcrun --find metal
xcrun --find metallib
```

## 5. Play

```sh
BW_GAME_DIR="$PWD/game/prepare/game/disc" \
BW_MACOS_KEYBOARD_HOOK=1 \
BW_MOUSE=1 \
BW_METAL_QUINCUNX_APPROX=1 \
BW_METAL_RENDER_SCALE=auto \
./build/bloodwake-macos/bloodwake
```

The [README](../README.md#quick-start) says what each switch is for and lists
the controls. [SETTINGS.md](SETTINGS.md) covers everything else, including how
to save the switches in a file. Without `BW_GAME_DIR`, the game looks for
`game/disc` in the folder you start it from.

## Where your files are

| What | Where |
| --- | --- |
| Settings | `~/.config/BloodWake/settings.ini` |
| Original's saves | `~/.local/share/xboxrecomp` |
| Remastered's saves | `~/.local/share/xboxrecomp/editions/remastered` |

If you set `XDG_CONFIG_HOME` or `XDG_DATA_HOME`, those replace `~/.config` and
`~/.local/share`. Rebuilding does not touch any of these files.

## When something goes wrong

| What you see | What to do |
| --- | --- |
| The game runs but ignores the keyboard | Build with `-DBW_EXPERIMENTAL_MACOS_KEYBOARD_HOOK=ON` and start with `BW_MACOS_KEYBOARD_HOOK=1`. Both are needed. |
| `experimental keyboard hook was not included in this build` | The program was built without the hook. Configure and build again with the option on. |
| `guest USB MMIO is unavailable on macOS` | Unset `RECOMP_USB`. Any value is refused, including `0`. |
| `RECOMP_AC97_READY is managed by BW_MACOS_AUDIO` | Unset `RECOMP_AC97_READY`. Use `BW_MACOS_AUDIO=0` or `1` instead. |
| The game stops at startup because no sound device opened | Connect an output that accepts 48 kHz stereo, or start with `BW_MACOS_AUDIO=0` to play without sound. |
| `cannot open default.xbe under BW_GAME_DIR` | Point `BW_GAME_DIR` at the folder that contains `default.xbe`. |
| `Could not find a package configuration file provided by "SDL2"` | Set `CMAKE_PREFIX_PATH` as shown in [step 1](#1-install-the-tools) and configure again. |
| CMake's first compiler test fails to link | Your default SDK may be newer than your linker. Pick an older installed one, for example `export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk`. See the [toolchain note](UPSTREAM_ISSUES.md#local-toolchain-note). |
| `input source does not match the generated-code fingerprint` | The game was prepared with an older toolkit. [Prepare it again](#3-prepare-the-game). |
| `Carried patch for ... changed` | The toolkit is not at the pinned commit. Repeat step 2. |

The renderer stops with a message when it meets a graphics state it doesn't
support, instead of drawing something wrong. If that happens, open an issue as
described in [CONTRIBUTING.md](../CONTRIBUTING.md), with the message but
without screenshots or game files.

## For developers

- Generated C must never be committed or shared, nor anything else made from
  the game.
- `src/toolkit_patches/` holds changed copies of toolkit files, compiled in
  place of the originals, plus a few files of this project's own. Each changed
  copy has a `.diff`. CMake checks the SHA-256 of the toolkit file it came
  from, so a toolkit change stops the build until the patch is reviewed.
- Test commands and results are in [VALIDATION.md](VALIDATION.md). Sandboxed
  test runs of the real game are covered in [DIAGNOSTICS.md](DIAGNOSTICS.md).

## Windows

This fork still contains the upstream Windows sources, but Windows has not been
tested since the Apple Silicon work began. For Windows, use
[Blood Wake Recomp](https://github.com/minimalice92/bloodwake-recomp), which
has an installer and a launcher.
