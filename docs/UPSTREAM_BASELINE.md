# Upstream gameplay-fix baseline

The Apple Silicon branch records its Blood Wake upstream baseline in
`fingerprints/upstream_baseline.json`. The baseline is intentionally separate
from the pinned `xboxrecomp` toolkit revision documented in
`UPSTREAM_ISSUES.md`.

The recorded Blood Wake upstream commit is
`e631edddfe56d22344e9f696923aeb6d78a9e7ba`, whose `src/bw_fixes.def` registers
42 changes. This branch holds those 42 byte for byte, plus the changes ported
on their own from newer commits, listed under `ported_fixes` in the manifest:

| Change | From | Why alone |
| --- | --- | --- |
| `HIFPS_EYE` | `6292340705d9b863351a45ba160174a346a81688` (0.3.3) | It corrects the sea's highlights and reflections between game steps on every renderer. The other commits since the baseline have not been reviewed. |

That makes 43. Original keeps every registered change disabled. Remastered
initializes every applicable entry from the registry's explicit default and
then applies strict `BW_FIX` overrides.

Run the offline report from the repository root:

```sh
python3 tools/check_upstream_parity.py
```

The check needs no network access. It verifies each ported entry against its
own hash and sets it aside, then verifies the hash and count of the rest, every
settings-to-fix reference, and the native CMake source wiring. If the recorded
upstream commits are present in the local Git object database, it also compares
the upstream bytes and reports branch divergence:

```sh
python3 tools/check_upstream_parity.py --require-upstream
```

## Classified upstream-only commits

Two commits between the branch's merge base and the recorded commit are not
merged:

- `6a4f115efa32286b9b73b681939e60754185daf4` adds a one-time Windows/DX11
  shader warm-up during installation.
- `e631edddfe56d22344e9f696923aeb6d78a9e7ba` corrects that warm-up's
  fullscreen, advanced-setting, scene, cache-counting, and install-record
  behavior.

Neither commit adds a gameplay fix, edition registry entry, or Metal renderer
feature. The DX11 shader-cache workflow must not be run against the native
Metal build, which has its own optional warm-up; see
[METAL_PIPELINE_ARTIFACT.md](METAL_PIPELINE_ARTIFACT.md). The generic rule that an optional
cache/install-record rewrite must not invalidate a successful installation
applies to the macOS installer too. It has no such rewrite today.

Matching the registry does not mean every entry works on Metal. Renderer
entries need a Metal implementation of their own:

- **Implemented on Metal:** `VFX_NATIVE_RES`, `VFX_ANISO`,
  `VFX_DRAW_DISTANCE` and `OCEAN_REFLECT_SINGLE`. The last uses private depth;
  see [WATER_RENDERING.md](WATER_RENDERING.md).
- **No effect on macOS:** `WIDESCREEN`, `WS_HUD_EDGES`, `VFX_MSAA`,
  `VFX_PRECISION`, `VFX_TEXT`, `VFX_HUD_EDGES`, `VFX_TEX_RESTORE`, `VFX_AO`,
  `VFX_BLOOM`, `VFX_SHARPEN`, `VFX_FXAA`, `VFX_HDR`, `VFX_OLED_CARE` and
  `AUDIO_SURROUND`.

The remaining entries change the game's logic or the sound path and are shared
with the Windows build. [SETTINGS.md](SETTINGS.md) describes each one as the
player sees it.

To port one change alone, copy its registry entry and comment unchanged and add
it to `ported_fixes`; remove it from there when the baseline passes its commit.

When upstream changes, update the manifest only after reviewing the commit
range, matching every registry/settings/build-wiring change, running the
parity and support-port tests, and documenting any deliberately unported
platform-specific work.

## Notes cited in the source

Many source comments come from upstream and cite its working notes, which were
never published. They are not in this repository or in upstream's, so these
references cannot be followed:

| Reference | What it was |
| --- | --- |
| `TK-` and a number, `docs/TOOLKIT_ISSUES.md` | Upstream's list of toolkit bugs |
| `D-` and a number | Upstream's list of project decisions |
| `docs/day1/`, `docs/formats/`, `docs/remaster/`, `docs/agents/`, `REMASTER_LOG` | Research notes on the game and on Remastered |

`docs/technical/` files are part of the
[toolkit](https://github.com/sp00nznet/xboxrecomp/tree/343b6d8901723b37ce568b2418c5df4e1fe1d223/docs/technical).

The comments are left as they are, so that upstream changes still merge
cleanly and the entries of `src/bw_fixes.def` stay byte-identical. The reason
for each toolkit patch is recorded here: in the comment above its
`bw_carried_patch` line in [`CMakeLists.txt`](../CMakeLists.txt) and in the `.diff` beside the
patched file. Fixes to the translator are described in
[`tools/xbr_patches.py`](../tools/xbr_patches.py).

Messages and `--help` text must not cite these notes.
[`tests/test_message_references.py`](../tests/test_message_references.py)
checks that every document they name exists.
