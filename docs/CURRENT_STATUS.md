# Current project status

Updated 2026-12-26. This page is the authority on what the Apple Silicon port
does today. Where another document disagrees with it, this page is right.

## Summary

The arm64 build boots a North American retail copy of Blood Wake. Hands-on play
has confirmed the menus and in-game play, using the keyboard. The game is drawn
by the project's own Metal renderer and presented directly through a
`CAMetalLayer`, with sound through CoreAudio.

It is a development build. Most missions have not been tested, no picture has
been formally compared with a real Xbox, and gamepads do not work.

## What works

| Area | State |
| --- | --- |
| Installer | [Blood Wake Setup](BUILDING.md#the-installer) builds the game from your disc copy and makes two apps. Installing, updating, repairing, stopping and uninstalling were tested on one Mac. |
| Boot, menus, gameplay | Confirmed by hands-on play in a keyboard-enabled build |
| Metal renderer | Covers the game's graphics states seen so far. An unsupported state stops the game with a message. |
| Resolution | Draws at window resolution, up to 2560x1920 in the runs measured |
| Remastered frame rate | Follows the display or a fixed cap |
| Texture filtering, detail distance | Work, and can be changed while playing |
| F1 settings panel | Works. Settings that do nothing on a Mac are [greyed out with a reason](SETTINGS.md#settings-that-do-nothing-on-a-mac). |
| Keyboard and mouse | Work in builds with the keyboard hook, which is off by default |
| Sound | Runs through CoreAudio, with both programs of the Xbox sound chip. No one has yet confirmed how it sounds. |
| Game bug fixes | All 43 upstream changes are registered and the game-side ones are built. Two depend on widescreen and others on DirectX 11; see [EDITIONS.md](EDITIONS.md). |
| Realistic water | Experimental and off by default. Redraws the sea's surface, reflections and foam. Seen in a night battle and one day mission; not yet judged in motion. |

In a build made by hand, three things need switching on: the keyboard hook, the
mouse, and the approximation of the Xbox's quincunx anti-aliasing filter. The
[README](../README.md#quick-start) shows how. The installer's apps switch on the
first and last.

## What does not work yet

- **Gamepads.** The macOS input bridge passes only keyboard and mouse to the
  game. The toolkit's SDL gamepad code is present but reaches the game through
  guest USB, which is disabled on macOS, so plugging in a controller has no
  effect.
- **Widescreen.** The picture is always 4:3.
- **Anti-aliasing (MSAA), HDR, bloom and the other DirectX 11 effects.**
- **Clicking on menus.** Use the keyboard.
- **Changing the keys.**

## Not yet verified

- How the sound sounds: quality, balance, delay and dropouts. A 20-second
  retail run logged one dropout.
- Saves across restarts, movies and split screen
- Most missions, in either edition
- Behaviour when the window loses focus or a device disconnects during play.
  Only simulated tests exist.
- The quincunx approximation against real Xbox output
- Any Mac other than an Apple M5, or any macOS older than 27
- The installer on a Mac that has never had developer tools, or as a download
  that macOS blocks until you allow it
- The Windows build since the Apple Silicon changes

## Known problems

None are open, apart from what [does not work yet](#what-does-not-work-yet) and
what is [not yet verified](#not-yet-verified).

Four were fixed on 2026-12-25:

- Sound failed within seconds.
- Remastered's first mission, "Fish in a Barrel", stopped the game during its
  opening. It has since been played through by hand. Original's opening minute
  also ran without problems.
- The HUD disappeared while the guns fired, which looked like flashing. Playing
  Remastered's Battle Mode and Original's first mission by hand confirmed the
  fix.
- `tools/guest_memory_inventory.py`, a development tool, rejected correct
  generated code.

The first three are described in
[VALIDATION.md](VALIDATION.md#generated-code-check-for-xboxrecomp-v0170).

## Tests

All of these passed between 2026-12-24 and 2026-12-26, on an Apple M5 in new
Release builds. The Metal, window and F1 panel, support, hook, host and Python
suites were repeated on 2026-12-26, after the water and vertex program changes,
and the GPU capture suite after the second. The window, input, host and Python
suites were repeated once more after the installer was added. The rest were
built with the macOS 26.5 SDK:

| Suite | Passed |
| --- | --- |
| Metal backend | 388 |
| macOS window and F1 panel | 62 |
| Sound-chip memory access (MMIO) | 35 |
| DMA ownership | 15 |
| Support and settings | 13 |
| Input | 11 |
| GPU capture | 11 |
| Hook portability | 11 |
| Vertex programs | 9 |
| macOS host | 8 |
| Sound output | 6 |
| Metal MSAA capability and smoke, Metal smoke | 2, 2 and 1 |
| **Native total** | **574** |
| Python, including 66 for the diagnostic runner and 15 for the installer | 166 |

Of the sanitizer checks recorded in [VALIDATION.md](VALIDATION.md), only the
sound one was repeated then. The 100-run sound stress test was not. These suites use
synthetic data, so they do not show that the game looks or sounds right.

## Performance

Remastered held 60 FPS at 2560x1920 in one Battle Mode scene on an Apple M5,
after its first seconds. Two runs with default quality settings measured:

| Measure | Result |
| --- | --- |
| Frame rate | 59.98-60.01 FPS |
| Median frame time | 16.66-16.68 ms |
| Median GPU time | 14.18-14.84 ms |
| 95th-percentile GPU time | 14.87-15.26 ms |

This has not been shown for other missions, other Macs or long sessions.

Busy fights ran slower, because one processor thread ran the game's vertex
programs one vertex at a time. It now runs 16 at a time with identical results.
In an automated night battle on the same Mac, the heaviest frames went from
47.9 to 59.7 FPS. The 54-57 FPS seen in the first 20 seconds of one played
mission is not explained. See [the evidence](performance/EVIDENCE.md#vertex-programs-in-batches).

- **Slow frames at the start.** The slowest early frame took 232.6-239.1 ms in
  the latest pair of runs, even with every graphics pipeline loaded in advance.
  The 296-330 ms stalls recorded earlier did not come back in repeated runs, so
  they are no longer tracked.
- **Uneven frames.** The slowest 5% of frames took 17.07 ms or more, which
  misses the project's own target. Waiting for the display was ruled out as the
  general cause, so switching to `CAMetalDisplayLink` was not justified.
- **Wider testing is blocked.** Five of the six planned test scenes have no
  saved starting point. Input delay, power use and other Macs have not been
  measured. The plan asks for a physical controller, but one will not help until
  the input bridge can read it.

Details are in the [performance task list](performance/ROADMAP.md) and
[measurements](performance/EVIDENCE.md).

## What comes next

1. Play through more missions, listening to the sound and checking saves,
   movies and split screen.
2. Add gamepad support to the input bridge.
3. Compare private frames with a trustworthy reference.
4. Prepare the missing performance scenes, and optimize only when a
   measurement shows what is slow.

Keep the current presentation method and quality defaults unless new evidence
says otherwise. Water effects that need the scene's colour or depth, such as
refraction and caustics, wait until the cost of the new surface is accepted.
