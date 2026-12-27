# Diagnostics on Apple Silicon

`tools/macos_diagnostic.py` boots the real game for a limited time inside a
macOS sandbox and reports what happened. Use it to collect evidence about
rendering, sound, timing or crashes without risking your saves or your
prepared game files. It is not a way to play, and a clean run is not proof that
the game plays correctly.

Everything a run writes is private: logs, saves, traces, images and hashes can
all come from the game. Never commit or share them.

For the test suites that need no game files, see
[VALIDATION.md](VALIDATION.md#running-the-regression-suites).

## Isolated native diagnostic

Build the program and prepare the game first ([BUILDING.md](BUILDING.md)).
Then choose a **new** output folder outside the repository, the prepared game
and the toolkit:

```sh
mkdir -p "$HOME/bw-private-diagnostics"
build/venv/bin/python tools/macos_diagnostic.py \
  --exe "$PWD/build/bloodwake-macos/bloodwake" \
  --prepared-tree "$PWD/game/prepare" \
  --toolkit "$PWD/build/xboxrecomp" \
  --output-dir "$HOME/bw-private-diagnostics/boot-001" \
  --edition original --quincunx-approx --seconds 45 --gpu-audit
```

Before starting, the runner checks the disc and generated-code fingerprints
and that the toolkit is clean at its pinned commit. It prints the program's
SHA-256, which identifies the program but does not prove which sources built
it. Afterwards it confirms that the game files, toolkit and program are
unchanged.

During the run:

- writes are allowed only inside the output folder, and network access and
  starting other programs are blocked. The runner tests this first and stops if
  the sandbox doesn't hold;
- home, settings, temporary and save folders are new and empty, and your own
  game settings are ignored;
- each boot has a time limit, and logs are capped at 32 MiB in total.

**Exit code 124 is expected.** It means the run reached its time limit.

### Basic options

| Option | What it does |
| --- | --- |
| `--seconds N` | Time limit for one boot, 1 to 3600 |
| `--edition original\|remastered` | Default: `original` |
| `--quincunx-approx` | Turns on the anti-aliasing filter approximation. Without it, a run stops when the game uses that filter. |
| `--render-scale auto\|N` | Drawing scale, `auto` or 0.5 to 10 |
| `--frame-cap 30\|60\|120` | Remastered's frame rate target |
| `--gpu-audit` | Writes a summary of what the game asked the renderer to do. Slows the run. |
| `--disable-audio` | Runs without sound, for when CoreAudio cannot start |

### Following restarts

Blood Wake restarts itself between the menus and gameplay. By default the
runner saves that request and stops. With `--follow-relaunches` it starts the
next boot, each in its own sandbox. `--max-boots` (default 4, up to 16) and
`--total-seconds` (default 300, up to 3600) limit the whole run. Reaching
`--max-boots` is reported as a failure even though the results so far are
printed.

### Starting from a saved point

`--save-seed` and `--launch-seed`, used together, start directly in a scene
from an earlier run instead of going through the menus. The save folder is
copied, so the original is not changed.

## Sound without a sound device

`--headless-audio-audit` keeps the Xbox sound chip running but plays nothing.
It reports totals such as signal level, clipping and timing, and stores no
sound. Use it when timing matters and CoreAudio is unavailable. It says nothing
about how the game sounds.

It works only when `--seconds` is 300 or less; the game refuses longer runs. It
cannot be combined with `--disable-audio`.

## Scripted input

These need a build with `-DBW_EXPERIMENTAL_SYNTHETIC_INPUT=ON` as well as the
keyboard hook, and all but guided capture need `--experimental-keyboard-hook`.
None of them touch your real keyboard, and none prove that real input works.

| Option | What it does |
| --- | --- |
| `--synthetic-input-script <name>` | Plays a built-in script from boot to gameplay. Remastered only. |
| `--guided-input-capture` | You type commands while the game runs and check progress in saved frames. |
| `--synthetic-input` | Holds Start, Down and A, to check that the game reads input. |

There are two scripts: `remastered-boot-menu-to-gameplay-v1` for one player and
`remastered-boot-menu-to-gameplay-2p-v1` for two. They send button presses each
time the game reads the controller, so they do not depend on timing. For
example:

```sh
build/venv/bin/python tools/macos_diagnostic.py \
  --exe "$PWD/build/bloodwake-native-synthetic-input/bloodwake" \
  --prepared-tree "$PWD/game/prepare" \
  --toolkit "$PWD/build/xboxrecomp" \
  --output-dir "$HOME/bw-private-diagnostics/scripted-001" \
  --edition remastered --quincunx-approx \
  --experimental-keyboard-hook \
  --synthetic-input-script remastered-boot-menu-to-gameplay-v1 \
  --headless-audio-audit --gpu-audit \
  --follow-relaunches --max-boots 3 --total-seconds 300 --seconds 90
```

**Guided capture** gives the game two virtual controllers. Append commands to
`guided-pad.txt` in the output folder, such as `start:500`, `a:250`,
`down:250` or `p2-a:250`, where the number is milliseconds. The current game
picture is saved every two seconds as `guided-frame-NNNNN.bmp`. It can run
alongside a script to supply a missing press. Saving frames slows the game, so
do not use these runs to measure speed.

## Water

These need `--edition remastered`.

| Option | What it does |
| --- | --- |
| `--water-preset retail\|realistic` | Chooses the water. A Realistic run fails if the shader never activates. |
| `--water-benchmark` | Compares GPU time for both in the same scene. Needs `--water-preset retail --gpu-audit`. |
| `--water-capture` | Saves four frames. Needs `--gpu-audit` and the one-player script. |

The benchmark runs Retail, Realistic, Realistic, Retail. Each block skips 10
frames and measures 50. The time covers every GPU command in a buffer that
contains water, not the water shader alone.

After every run, the runner prints counts of the water markers it saw. Zero
means the run never reached a scene with an ocean.

## Performance

For clean timing, use `--frame-timing` and leave out `--gpu-audit`, captures
and profiling.

| Option | What it does |
| --- | --- |
| `--frame-timing` | Frame, GPU and presentation times |
| `--pipeline-timing` | When Metal pipelines are created, and how long they take |
| `--pipeline-trace` | Saves the pipelines a run needed as a private `.bwmpa` file |
| `--pipeline-warmup <file>` | Loads such a file, so those pipelines are ready before play |
| `--profile` | Samples the program's threads about 1,000 times a second |
| `--profile-from`, `--profile-to` | Limits profiling to part of each boot, in seconds |
| `--profile-callers` | Shows which function is waiting when a thread is idle |

Frame timing cannot say when the display was due to refresh, because the way
this port presents frames does not expose it. Those fields are recorded as
unavailable instead of being guessed.

A warm-up file must be outside the repository, the prepared game and the
toolkit, and readable only by you. If it doesn't match your Mac, macOS or
program, it is rejected and pipelines are created as usual. The rules are in
[METAL_PIPELINE_ARTIFACT.md](METAL_PIPELINE_ARTIFACT.md).

### Vertex programs

The game's vertex programs run on the CPU, 16 vertices at a time. Two
environment variables test that. The isolated runner does not pass them on, so
set them for a build you start yourself:

| Variable | What it does |
| --- | --- |
| `BW_VSH_BATCH=0` | Runs one vertex at a time, as before |
| `RECOMP_VSH_CHECK=1` | Also runs every vertex alone, and prints `[VSH-CHECK]` lines saying how many differ. Slow. |

### Comparing frames between builds

`--indexed-frame-capture` saves the frames shown at flips 300, 550, 800 and
1050 of a single seeded boot. Compare them between builds only after two runs
of the *same* build match. The current Battle seed fails that test: its camera
and boats differ on every boot.

### Long qualification runs

The performance plan's 30- and 60-minute runs (PERF-037 and PERF-038 in
[performance/ROADMAP.md](performance/ROADMAP.md)) start from a seed, with no
script:

```sh
build/venv/bin/python tools/macos_diagnostic.py \
  --exe build/bloodwake-native-synthetic-input/bloodwake \
  --prepared-tree game/prepare \
  --toolkit build/xboxrecomp \
  --output-dir /private/BWQ-XX-device-S30 \
  --seconds 1800 \
  --edition remastered \
  --quincunx-approx \
  --experimental-keyboard-hook \
  --frame-timing \
  --pipeline-timing \
  --pipeline-warmup /private/BWQ-XX-device.bwmpa \
  --save-seed /private/BWQ-XX-save \
  --launch-seed /private/BWQ-XX-relaunch.bin
```

Use `--seconds 3600` for the 60-minute run. Do not add a render scale, frame
cap, GPU audit, capture or profile.

Measure power and temperature in a separate run, so that measuring does not
slow the timed one. This needs administrator rights and samples every five
seconds for 30 minutes; use 720 samples for 60 minutes:

```sh
sudo /usr/bin/powermetrics \
  --sample-rate 5000 \
  --sample-count 360 \
  --samplers cpu_power,gpu_power,thermal \
  --show-plimits \
  --handle-invalid-values \
  --format plist \
  --output-file /private/BWQ-XX-device-T30-powermetrics.plist
```

Do not compare `powermetrics` power figures between different Macs. When
describing the Mac in public, give only the model, chip, memory, macOS build
and display refresh rate. Leave out serial numbers, hardware IDs and user
names.
