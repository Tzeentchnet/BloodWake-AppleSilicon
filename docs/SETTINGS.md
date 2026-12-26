# Settings on Apple Silicon

This page lists every setting and says whether it does anything on a Mac.
Settings marked "Remastered" have no effect in Original, which always plays as
the game shipped.

## Changing settings

**In the game.** Press F1 to open the settings panel. The game keeps running
behind it. Each setting shows when a change takes effect:

| In F1 | Meaning |
| --- | --- |
| Live | Straight away |
| Frame-safe | On the next frame |
| Restart required | Saved, and used the next time you start the game |
| Unavailable | Not supported on Metal; the panel says why |

**In the settings file.** F1 saves to `~/.config/BloodWake/settings.ini`. You
can edit the file yourself while the game is closed. F1 rewrites it when you
change something, which removes any comments. Set `BW_SETTINGS=/path/to/file`
to use another file, or `BW_SETTINGS=none` to use none.

**With environment variables.** Every setting is a switch underneath, shown in
the tables below. A variable set in Terminal wins over the file. `BW_FIX` takes
a list, such as `BW_FIX=+HIFPS,-OCEAN_REFLECT_SINGLE`: `+` turns a change on
and `-` turns it off.

### Save your switches

The `[advanced]` section of the settings file takes any switch by name. This
file starts Remastered with keyboard and mouse, so you only need to run
`./build/bloodwake-macos/bloodwake`:

```ini
[edition]
edition = remastered

[controls]
mouse = on

[advanced]
BW_GAME_DIR = /full/path/to/game/prepare/game/disc
BW_MACOS_KEYBOARD_HOOK = 1
BW_METAL_QUINCUNX_APPROX = 1
```

Use a full path for `BW_GAME_DIR`; `~` and `$PWD` are not expanded.
`BW_EDITION`, `BW_FIX` and `BW_SETTINGS` are not accepted in `[advanced]`.

## Settings that do nothing on a Mac

F1 greys these out and says why. Setting them in the file has no effect
either.

Only the Windows DirectX 11 renderer has these:

- Anti-aliasing, FXAA, sharpening
- Ambient occlusion, bloom
- Smooth gradients, sharp text, smooth HUD edges
- HDR, OLED care

These work differently on a Mac:

| Setting | What happens instead |
| --- | --- |
| Preset | Only the Windows launcher applies presets. Change the settings themselves instead. |
| Picture shape | The picture is always 4:3. |
| HUD position | The HUD stays where the console had it, because there is no widescreen. |
| Vertical sync | Controlled by `RECOMP_PRESENT_VSYNC` instead, which is on by default. |
| Texture restoration | Textures are drawn as shipped. |
| Surround sound | Output is always stereo. |
| Keyboard as a controller | The keyboard stays on. "Off" is ignored. |

## Edition

| Setting | Choices | On a Mac |
| --- | --- | --- |
| Edition | **Original**; Remastered: `BW_EDITION=remastered` | Works. Restart required. See [EDITIONS.md](EDITIONS.md). |
| Preset | Best Quality, Balanced and Original, Best Performance, Custom | Unavailable |

Defaults are in bold throughout this page.

## Display

| Setting | Edition | Choices | On a Mac |
| --- | --- | --- | --- |
| Window | Both | **Window**; Fullscreen (borderless): `RECOMP_FULLSCREEN=1` | Works. Restart required; there is no shortcut to switch while playing. |
| Window size | Both | Small (480 lines): `RECOMP_WINDOW_SCALE=1`; **Large (960 lines)**; Huge (1440 lines): `RECOMP_WINDOW_SCALE=3` | Works. Restart required. You can also drag the window to any size. |
| Picture shape | Remastered | Match my display, 16:9, 21:9, 4:3 | Unavailable: always 4:3 |
| HUD position | Remastered | Screen corners, Middle | Unavailable |
| Rendering resolution | Remastered | See below | Works. Restart required. |
| Frame rate cap | Remastered | See below | Works. Restart required. |
| Vertical sync | Remastered | Off, On | Unavailable; use `RECOMP_PRESENT_VSYNC=0` or `1` |

**Rendering resolution** sets how sharply the game is drawn:

| Choice | Switches |
| --- | --- |
| **Native (match the screen)** | `BW_FIX=+VFX_NATIVE_RES` |
| 4K (2160p) | `BW_FIX=+VFX_NATIVE_RES`, `BW_VFX_SCALE=4.5` |
| 1440p | `BW_FIX=+VFX_NATIVE_RES`, `BW_VFX_SCALE=3` |
| 1080p | `BW_FIX=+VFX_NATIVE_RES`, `BW_VFX_SCALE=2.25` |
| 720p | `BW_FIX=+VFX_NATIVE_RES`, `BW_VFX_SCALE=1.5` |
| 480p (as the console) | `BW_FIX=-VFX_NATIVE_RES` |

Native fits the largest 4:3 picture inside the window, counts Retina pixels,
and follows the window when you resize it. The default window on a Retina
display gives 2560x1920.

**Frame rate cap** sets the most frames drawn each second. The game still runs
its own 30 steps a second, so its speed does not change:

| Choice | Switches |
| --- | --- |
| **Match my display** | `BW_FIX=+HIFPS` |
| 240, 144, 120 or 60 | `BW_FIX=+HIFPS`, `BW_HIFPS=240` (or `144`, `120`, `60`) |
| 30 (as the console) | `BW_FIX=-HIFPS` |

Match my display uses the main display's refresh rate, or 120 if macOS does
not report one.

The frames drawn between the game's steps also light the scene from the
camera's current position, so reflections and highlights on the water move as
smoothly as the camera. `BW_FIX=-HIFPS_EYE` turns that off.

## Graphics

All of these are Remastered settings.

| Setting | Choices | On a Mac |
| --- | --- | --- |
| Texture filtering | Off: `BW_FIX=-VFX_ANISO`; 4x, 8x or **16x**: `BW_FIX=+VFX_ANISO`, `BW_VFX_AF=4` (or `8`, `16`) | Works, on the next frame |
| Water rendering | **Retail**; Realistic: `BW_METAL_WATER=realistic` | Works, on the next frame. macOS only. |
| Detail distance | As the console: `BW_FIX=-VFX_DRAW_DISTANCE`; **2x** to 8x: `BW_FIX=+VFX_DRAW_DISTANCE`, `BW_VFX_LOD=2` (to `8`) | Works, straight away |
| Split-screen detail | As the console: `BW_FIX=-SPLIT_FULL_DETAIL`; Balanced or **Full**: `BW_FIX=+SPLIT_FULL_DETAIL`, `BW_SPLIT_WATER=balanced` (or `full`) | Included, but split screen is untested. Restart required. |
| Texture restoration | On, Off | Unavailable |
| Anti-aliasing, ambient occlusion, bloom, sharpening, FXAA, smooth gradients, sharp text, smooth HUD edges, HDR, OLED care | | Unavailable |

**Texture filtering** keeps textures sharp when seen at an angle. It applies to
textures with smaller copies for distance (mipmaps) and smooth filtering. Menus
and other plain textures are left alone.

**Water rendering: Realistic** is an experiment. It gives the sea finer
ripples, sky reflections that grow towards the horizon, glints from the sun or
moon, and foam that breaks up instead of fading. The waves, wakes and
everything they do to your boat stay the same. It used 15% and 27% more GPU
time (mean) than Retail in two runs of a night battle. If the game draws water
in a way it does not know, it goes back to Retail and logs the reason. See
[WATER_RENDERING.md](WATER_RENDERING.md).

**Detail distance** is how far away boats and buildings keep their full detail.

**Split-screen detail** restores what the console cut with several players: a
coarser sea, and with 3 or 4 players, frozen gunners, turrets and props.
Balanced restores the animations but gives 3 or 4 players the sea the game
draws for 2.

Anti-aliasing is unavailable because multisampling has not been shown to be
worth its memory and GPU cost on Metal; see
[METAL_QUALITY.md](METAL_QUALITY.md#metal-msaa-decision). Drawing at a higher
resolution is the alternative.

## Audio

| Setting | Edition | Choices | On a Mac |
| --- | --- | --- | --- |
| Sound processor | Both | **Accurate**; Simple: `BW_APU_DSP=fold` | Works. Restart required. |
| High-quality resampling | Remastered | **On** or Off: `BW_FIX=+AUDIO_SINC_RESAMPLE` or `-` | Works. Restart required. |
| Louder output | Remastered | **On** or Off: `BW_FIX=+AUDIO_MAKEUP_GAIN` or `-` | Works. Restart required. |
| Surround sound (5.1) | Remastered | On, Off | Unavailable: output is always stereo |
| Low latency | Remastered | **On** or Off: `BW_FIX=+AUDIO_LOW_LATENCY` or `-` | Works. Restart required. |

- **Accurate** runs the Xbox sound chip's own programs, which add echo and 3D
  sound. **Simple** skips them.
- **High-quality resampling** gives cleaner sound when the game changes a
  sound's pitch, as with engines.
- **Louder output** raises the whole mix by 4 dB, with a limiter so nothing
  clips.
- **Low latency** lets the sound buffer shrink from about 43 ms to about 21 ms
  once playback has been steady for 20 seconds.

`BW_MACOS_AUDIO=0` turns sound off completely.

## Fixes

These correct bugs in the original game. All are Remastered settings, on by
default, and need a restart. They change the game's own logic rather than the
renderer, so they are the same on macOS and Windows. Turn one off with
`BW_FIX=-NAME`.

| Setting | What it corrects | Name |
| --- | --- | --- |
| Mission 10 can always be won | If you sink the first strike force before it reaches Kerang, the second one waits off the map forever and the mission cannot end. | `M10_SECOND_STRIKE` |
| AI target rules | Seventeen of the AI's target rules could never match, so some enemies in missions 9, 10, 14, 24, 26 and 27 ignored their intended targets. Those fights play a little differently. | `AI_RULES_AND_AS_OR` |
| Autocannon hit sound | One hit in three was silent because its recording was never made. | `AUTOCANNON_HIT_SOUND` |
| Hull impact sounds | Smacks, splashes and plunges checked the wrong sound first, so some were dropped or restarted. | `BOAT_IMPACT_SOUND_SELF` |
| AI mood swing | The AI's slow 20-minute swing between cautious and aggressive was miscalculated into random noise. | `AI_MOOD_WAVE_PERIOD` |
| Dreadnought shield-hit sound | Never played because its name was misspelt. | `SOUND_SHIELDHITS_NAME` |
| Boat landing splash | Light landings never made their splash sound. | `BOAT_SPLASH_RANGE` and `BOAT_LANDING_WEIGHT` |
| Mission 17 health crate | The crate came back every second, forever. | `M17_CRATE_RESPAWN` |
| Mission 21 patrol boat | The patrol boat SeahawkE kept coming back forever after the destroyer sank. | `M21_PATROL_RESPAWN` |
| Missing voice lines | Some radio calls in missions 2, 7, 8, 10, 14 and 19 showed subtitles in silence. They now use the same recording as other missions. | `VOICE_PLACEHOLDER_BORROW` |
| Mission 20 map edge | You could sail off the map through a gap in the south-east corner. | `M20_EDGE_GAP` |
| Mission 23 missing textures | Two textures were never shipped, leaving black grates and flat white rods. The closest matches from the game are used. `BW_M23_GRATE` and `BW_M23_BRASS` choose others by name. | `M23_MISSING_TEXTURES` |
| Battle Mode boat water sounds | Splash, slap and spray sounds were missing in Battle Mode. | `BATTLE_WATER_SOUNDS` |
| Mission 14 shield cutscene | If you took the shield before destroying the ammo depots, its cutscene played much later. | `M14_SHIELD_CUTSCENE` |
| Mission 27 "You hit the Dragon!" | The radio call was recorded but never played. | `M27_SHIELD_HIT_LINE` |
| Distant wake foam | Distant foam used a scrambled pattern. **Fixed** (`BW_OCEAN_MIPALPHA_FIX=1`) reads it as intended; Smooth (`BW_OCEAN_MIPALPHA_FIX=2`) averages it. The difference is small. | `OCEAN_MIPALPHA_FIX` |
| Distant-water line | Where distant waves overlap, the sky's reflection was drawn twice, leaving a thin dark line at night. | `OCEAN_REFLECT_SINGLE` |

The distant-water line is the one fix that needs the renderer, and Metal has
its own version. If it cannot be set up, the game logs the reason and draws the
reflection as shipped.

## Controls

Keyboard and mouse need a build with the keyboard hook and
`BW_MACOS_KEYBOARD_HOOK=1`; see [BUILDING.md](BUILDING.md#4-build-the-program).
The keys are listed in the [README](../README.md#controls) and cannot be
changed yet. Gamepads do not work on macOS yet.

The mouse settings apply to both editions and take effect straight away.

| Setting | Choices |
| --- | --- |
| Keyboard as a controller | Unavailable: the keyboard is always on |
| Gameplay mouse | **Off**; On: `BW_MOUSE=1` |
| Mouse sensitivity | 0.5, **1**, 1.5 or 2: `BW_MOUSE_SENSITIVITY`, which takes any value from `0.25` to `4` |
| Invert mouse Y | **Off**; On: `BW_MOUSE_INVERT_Y=1` |
| Mouse response | **Linear**; Accelerated: `BW_MOUSE_RESPONSE=accelerated` |
| Mouse controls | **Steering (left stick)**; Aim / camera (right stick): `BW_MOUSE_STICK=aim` |
| Mouse capture | **Hold right button**; Toggle with right button: `BW_MOUSE_CAPTURE=toggle` |

Escape, F1, hiding or minimizing the window, or switching to another app
releases the pointer.

## Switches that are not in F1

| Switch | Default | What it does |
| --- | --- | --- |
| `BW_GAME_DIR` | `game/disc` | The unpacked disc |
| `BW_MACOS_KEYBOARD_HOOK` | off | `1` connects keyboard and mouse input |
| `BW_METAL_QUINCUNX_APPROX` | off | `1` approximates one Xbox anti-aliasing filter. The game stops at that filter otherwise. It is an approximation and has not been compared with a real Xbox. |
| `BW_METAL_RENDER_SCALE` | unset | `auto`, or a number from `0.5` to `10`: overrides the drawing resolution in either edition, where `1` is 640x480. This is how to play Original at a higher resolution. |
| `BW_VFX_SSAA` | `1` | `1` to `4`: with Native resolution in Remastered, draws larger than the window and scales down |
| `BW_VFX_GUESTAA` | off | `1` keeps the game's own anti-aliasing sizes on top of the resolution setting |
| `RECOMP_PRESENT_VSYNC` | on | `0` presents frames without waiting for the display |
| `BW_METAL_DIRECT_PRESENT` | `1` | `0` uses the older, slower way of putting the picture on screen |
| `BW_MACOS_AUDIO` | `1` | `0` turns sound off |
| `BW_EDITION_SAVE_ROOT` | unset | Another base folder for Remastered's saves |
| `RECOMP_SAVE_DIR` | unset | Another save folder. Remastered uses `editions/remastered` inside it. |

A wrong value for a `BW_METAL_*`, `BW_MACOS_*` or mouse switch stops the game
at startup with a message.

Do not set `RECOMP_USB` or `RECOMP_AC97_READY`: the game refuses to start.
Diagnostic switches are covered in [DIAGNOSTICS.md](DIAGNOSTICS.md).

## For developers

The settings come from one table in
[`src/bw_settings.c`](../src/bw_settings.c). `bloodwake --settings-schema`
prints it as JSON, including what F1 shows about each setting on this platform.
When you change the table, update this page.
