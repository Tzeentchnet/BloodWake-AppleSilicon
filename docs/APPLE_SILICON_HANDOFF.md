# Apple Silicon port guide

How the macOS port is put together, and the rules to keep when changing it.
Read this before working on the code. For what works today, see
[CURRENT_STATUS.md](CURRENT_STATUS.md).

"Guest" means the translated Xbox game and the memory and devices it expects.
"Host" means the macOS program around it.

## From disc to screen

1. `tools/build_from_disc.py` checks your disc and uses xboxrecomp to translate
   the game's x86 program into C. The result is private and is never committed.
2. CMake compiles that C with Apple Clang for arm64, together with the toolkit
   runtime, this project's patched copies of some toolkit files, and the macOS
   host.
3. At run time the game writes commands for the Xbox's graphics chip, the NV2A.
   The executor reads them and hands complete draws to the Metal backend.
4. Metal draws them at the chosen resolution and presents the result.

The toolkit is pinned to xboxrecomp v0.17.0, commit
`343b6d8901723b37ce568b2418c5df4e1fe1d223`.

## Where things are

| Part | Files |
| --- | --- |
| Startup, configuration, shutdown | [`bw_macos_main.c`](../src/bw_macos_main.c) |
| Parent process and game restarts | [`bw_macos_boot.c`](../src/bw_macos_boot.c) |
| Window, events, F1 | [`fb_present_sdl.c`](../src/toolkit_patches/video/fb_present_sdl.c) |
| F1 panel | [`bw_macos_settings_panel.m`](../src/bw_macos_settings_panel.m) |
| Settings and editions | [`bw_settings.c`](../src/bw_settings.c), [`bw_edition.c`](../src/bw_edition.c), [`bw_fixes.def`](../src/bw_fixes.def) |
| Keyboard and mouse into the game | [`bw_macos_input_bridge.c`](../src/bw_macos_input_bridge.c), [`bw_macos_mouse.c`](../src/bw_macos_mouse.c) |
| Sound-chip memory access | [`bw_posix_fault.c`](../src/bw_posix_fault.c) |
| Sound mixing and output | [`src/toolkit_patches/apu/`](../src/toolkit_patches/apu/), [`src/xemu_dsp/`](../src/xemu_dsp/) |
| NV2A command executor | [`nv2a_pb_exec.c`](../src/toolkit_patches/kernel/nv2a_pb_exec.c) |
| Metal renderer | [`bw_metal_backend.m`](../src/gpu/bw_metal_backend.m), [`bw_metal_shaders.metal`](../src/gpu/bw_metal_shaders.metal) |
| Remastered changes to the game | `src/bw_*_hooks.c`, [`bw_ocean_native.c`](../src/bw_ocean_native.c) |

`src/main.c`, `src/gpu/bw_d3d11.c`, `bw_vfx.c`, `bw_vfx_post.c`,
`bw_texrestore.c`, `bw_pscache.c` and the `*_hlsl.c` files belong to the
Windows build and are not compiled on macOS.

## How each part works

### Processes and restarts

Blood Wake restarts itself between parts of the game. The program runs as a
parent that starts the game in a child process. When the game asks to restart,
the parent checks the request and starts a new child. Only requests for the
game's own `default.xbe` are followed.

Once the game has started, its worker threads cannot all be stopped safely. The
child therefore keeps the game's memory and devices until it exits.

### Input

Guest USB is disabled on macOS, so the game's own controller code has nothing
to talk to. Instead, a set of game-specific functions is replaced with
versions that report one controller on port 0, driven by the keyboard and
mouse. CMake checks a fingerprint of the generated code before inserting them.

The bridge does not read SDL gamepads and reports rumble as unsupported. It is
off unless it is both compiled in and enabled at run time.

### Sound

The game talks to the Xbox sound chip by reading and writing special memory
addresses. On macOS each such access raises a fault. The handler checks the
instruction, then lets the same thread carry out the access in normal code, not
inside the signal handler, where taking a lock would be unsafe. Afterwards the
thread's exact state is restored.

SDL plays the result at 48 kHz stereo. If no suitable device opens, startup
fails instead of silently running without sound.

### Rendering

- **Resolution.** Colour and depth are drawn into private Metal textures that
  can be larger than the game's 640x480. The game still sees a normal-sized
  picture in its own memory when something needs to read it.
- **Presenting.** The picture goes straight to a `CAMetalLayer`. Scaling, black
  bars and the game's gamma curve run on the GPU.
- **Ordering.** At most three batches of GPU work are in progress. Each owns
  the buffers and textures it uses until the GPU finishes.
- **Shaders.** One general shader reproduces the NV2A's texture stages and
  register combiners. Metal builds faster variants for the combinations the
  game uses.
- **Lighting.** The game's lighting and vertex programs run on the CPU. Metal
  receives finished positions and colours, not lights or materials, which
  limits what modern lighting could do.
  [LIGHTING_RENDERING.md](LIGHTING_RENDERING.md) covers this.
- **Quincunx filter.** The Xbox's exact weights are not known. The
  approximation is therefore a switch, with a warning in the log.

## Rules to keep

- **Original stays as shipped.** Changes to what the game does go behind the
  Remastered edition with their own switch.
- **Stop with a message rather than guess.** Unsupported graphics states,
  invalid settings and failed devices are reported, not skipped.
- **Never touch the signal handler's limits.** Code that takes locks or calls
  into the sound model must not run inside it.
- **Keep GPU resources until their work completes.** Do not remove a wait
  without replacing the ownership it protected.
- **Do not turn on guest USB.** Its memory access and shutdown rules are not
  solved. [UPSTREAM_ISSUES.md](UPSTREAM_ISSUES.md#posix-device-irq-shutdown)
  explains why.
- **Do not set `RECOMP_AC97_READY`.** The toolkit checks only whether it
  exists, so even `0` turns it on. The host manages it.
- **Identify water and other special draws by markers from the game's code.**
  Never by how their shaders look.
- **Keep [`bw_fixes.def`](../src/bw_fixes.def) identical to upstream.** Run
  `python3 tools/check_upstream_parity.py` after touching editions or settings.
- **Keep everything made from the game private.** That includes generated C,
  logs, captures, saves and pipeline traces.

`RECOMP_PB_EXEC` and `RECOMP_VBLANK` also react to being set at all, whatever
the value. The host sets them when they are missing.

## Making a change

1. Read [CURRENT_STATUS.md](CURRENT_STATUS.md) and the document for the area
   you are changing. The [README](../README.md#documentation) lists them.
2. Build as in [BUILDING.md](BUILDING.md), into a new build folder. Don't
   replace a prepared game folder just to rebuild.
3. Add a synthetic test, then run the smallest suite that covers the change.
   Commands are in [VALIDATION.md](VALIDATION.md#running-the-regression-suites).
4. For changes the player would notice, do a
   [sandboxed run](DIAGNOSTICS.md) and then play it.
5. Record measured results in [VALIDATION.md](VALIDATION.md), and update
   [CURRENT_STATUS.md](CURRENT_STATUS.md) if what works has changed.
