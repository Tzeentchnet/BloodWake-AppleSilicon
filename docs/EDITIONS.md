# Editions on Apple Silicon

One program, two editions. Original is the default. Choose Remastered with
`BW_EDITION=remastered`, with F1 (Edition tab, then restart), or in the
[settings file](SETTINGS.md#save-your-switches).

Each edition keeps its own saves. The first time you start Remastered, it
begins with a copy of your Original saves. See
[where your files are](BUILDING.md#where-your-files-are).

## Original

The game as it shipped in 2001, including its bugs: a 4:3 picture at 30 frames
a second. The only things corrected are problems the port itself would cause.

Original draws at the Xbox's 640x480. `BW_METAL_RENDER_SCALE=auto` draws it at
your window's resolution without changing anything else.

Original is the reference. Any change to what the game does belongs in
Remastered, behind its own switch.

## Remastered

The same game with the original art and sound, made smoother and sharper, with
its bugs fixed. Nothing is replaced with new art. Each change has its own
switch in [SETTINGS.md](SETTINGS.md).

### Works on Metal

- **Native resolution**: drawn at your window's own resolution, including
  Retina, or at a fixed 720p to 4K.
- **Higher frame rate**: up to your display's refresh rate, or a fixed cap. The
  game still runs its own 30 steps a second, so its speed is unchanged; the
  extra frames are drawn in between.
- **Texture filtering** up to 16x, which keeps the water and distant cliffs
  sharp.
- **Longer detail distance** for boats and buildings, up to 8x.
- **Sound**: higher-quality resampling, louder output and lower latency.
- **Bug fixes**: missions that could not be finished, AI rules that never
  matched, and sounds that never played, among others. The
  [full list](SETTINGS.md#fixes) says what each one changes.
- **Realistic water**: a macOS-only experiment, off by default. It adds finer
  ripples, stronger sky reflections, sun and moon glints and better foam, and
  needs more GPU time.

**Split-screen detail** is included but has not been tested on a Mac.

### Not available on Metal

These exist in the Windows version only:

- Widescreen, and moving the HUD to the screen corners
- Anti-aliasing (MSAA and FXAA). A higher resolution is the alternative.
- Texture restoration
- Smooth gradients, sharp text and smooth HUD edges
- Ambient occlusion, bloom and sharpening
- HDR and OLED care
- 5.1 surround sound
- Presets

F1 greys these out and says why. See
[SETTINGS.md](SETTINGS.md#settings-that-do-nothing-on-a-mac).

## Expanded

The upstream project plans a third edition, Expanded, with the developers' cut
and half-finished content completed. It is not in this repository. <!-- audit:allow expanded -->
