# Third-party notices

This repository's own files are under the MIT licence (`LICENSE`). These parts are other people's work, kept with their notices and under their own licences. The full licence texts are in `LICENSES/`.

| Where | What | Licence | Copyright |
|---|---|---|---|
| `src/xemu_dsp/` (except our shims) | The MCPX DSP56300 interpreter from [xemu](https://github.com/xemu-project/xemu) v0.8.139 (`hw/xbox/mcpx/apu/dsp/`), **modified**: one-time decoder setup, a per-thread opcode cache, per-DSP DMA scratch memory and error reporting. See [its README](src/xemu_dsp/README.md). | GPL-2.0-or-later; `dsp_dma.*` LGPL-2.0-or-later | espes; Matt Borgerson; adapted from Hatari's DSP emulation (the ARAnyM developer team; Thomas Huth). See each file's header. |
| `src/xemu_dsp/shim/`, `bw_dsp.*`, `CMakeLists.txt` | Our stand-ins for the few QEMU pieces the DSP uses, and its wrapper | GPL-2.0-or-later (they exist only to host the DSP) | the bloodwake-recomp contributors |
| `src/toolkit_patches/apu/bw_apu_xdsp.c` | Runs the DSP interpreter; ported from xemu v0.8.139 `hw/xbox/mcpx/apu/dsp/gp_ep.c` | GPL-2.0-or-later | the xemu authors named above; changes by the bloodwake-recomp contributors |
| `src/toolkit_patches/apu/bw_apu_sync.h` | Helpers for the patched APU files | LGPL-2.0-or-later | the bloodwake-recomp contributors |
| `src/toolkit_patches/apu/apu_core.c`, `apu_dsp.c`, `apu_vp.c` | Patched copies of xboxrecomp's MCPX APU files, which xboxrecomp extracted from xemu | LGPL-2.1-or-later | espes; Jannik Vogel; Matt Borgerson; changes by the bloodwake-recomp contributors |
| `src/toolkit_patches/` (the other files that have a `.diff`) | Patched copies of xboxrecomp runtime files; the `.diff` shows exactly what changed | MIT (`LICENSES/MIT-xboxrecomp.txt`) | sp00nz; changes by the bloodwake-recomp contributors |

The remaining `bw_*` files in `src/toolkit_patches/` have no `.diff` because they are this project's own work, under the MIT licence (`LICENSE`).

Downloaded or installed for the build, not part of this repository:

| What | Licence |
|---|---|
| [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) at the pinned commit (the static recompiler and its runtime), which has its own third-party notices | MIT, with LGPL-2.1-or-later parts (its `NOTICE` and `LICENSES/`) |
| SDL2 (window, input and sound output) | zlib |
| CMake, and the [python-build-standalone](https://github.com/astral-sh/python-build-standalone) build of Python, when the macOS installer is used | BSD-3-Clause; PSF-2.0 and the licences of the libraries it includes |
| Python packages from `tools/requirements.txt` (capstone, pefile and others) | their own licences |

Apple's compiler, macOS SDK, Metal, AppKit and CoreAudio are used through the tools you install; nothing of theirs is copied here. The same goes for the Microsoft tools and libraries used by the inherited Windows sources.

## What the GPL means here
The game executable you build links the GPL-2.0-or-later DSP, so that executable as a whole falls under the GPL-2.0-or-later. You build it yourself on your own Mac. If you ever pass a build on, the GPL's terms apply to it; but a build also contains code translated from the game, which nobody may pass on. Please don't share builds.
