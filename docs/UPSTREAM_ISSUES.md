# Upstream and portability notes

These are local findings, not submitted issues or claims of game compatibility.
Reproduce any upstream report with synthetic inputs; do not attach game files,
generated C, private logs, captures or screenshots.

The Blood Wake gameplay-fix and branch-sync baseline is tracked separately in
[UPSTREAM_BASELINE.md](UPSTREAM_BASELINE.md).

## xboxrecomp

Baseline: v0.17.0, commit
`343b6d8901723b37ce568b2418c5df4e1fe1d223`, macOS 27.0.1 ARM64,
Apple Clang 21. Validation uses the installed macOS 26.5 SDK, Homebrew OpenSSL
and SDL2. These checks do not establish game compatibility.

### MMX multiply-add signed overflow

**Resolved upstream in v0.17.0 by
[#284](https://github.com/sp00nznet/xboxrecomp/pull/284).**
[`MMX_PMADDWD`](https://github.com/sp00nznet/xboxrecomp/blob/343b6d8901723b37ce568b2418c5df4e1fe1d223/templates/runtime/recomp_types.h)
now sums through an unsigned 32-bit conversion, defining the instruction's
wrapping result without signed C overflow. Upstream's regression exercises
both result lanes, including the all-minimum edge case. No downstream patch is
carried for this finding.

### MMX integer test cannot build on ARM64

**Resolved upstream in v0.17.0 by
[#283](https://github.com/sp00nznet/xboxrecomp/pull/283).** The toolkit's
[`tests/mmx_integer/CMakeLists.txt`](https://github.com/sp00nznet/xboxrecomp/blob/343b6d8901723b37ce568b2418c5df4e1fe1d223/tests/mmx_integer/CMakeLists.txt)
now adds the x86 intrinsic flags only on x86 hosts and reports the non-x86
fallback as a CTest skip rather than a pass. No downstream patch is carried.

### Metal integration: optional bundled D3D8 layer

**Resolved upstream in v0.17.0 by
[#304](https://github.com/sp00nznet/xboxrecomp/pull/304).**
`XBOXRECOMP_BUILD_D3D8=OFF` now lets an embedding non-Windows project omit the
bundled OpenGL D3D8 layer. The Apple build uses the normal top-level toolkit
integration with that option disabled; its former dummy `xbox_d3d8` target has
been removed.

### Render backend callbacks cannot return failure

**Confirmed interface constraint; candidate for an upstream API proposal.**
The pinned toolkit's
[`Nv2aBackend`](https://github.com/sp00nznet/xboxrecomp/blob/343b6d8901723b37ce568b2418c5df4e1fe1d223/src/kernel/nv2a_backend.h)
clear, draw and flip callbacks return `void`. After calling draw, the
[`pushbuffer executor`](https://github.com/sp00nznet/xboxrecomp/blob/343b6d8901723b37ce568b2418c5df4e1fe1d223/src/kernel/nv2a_pb_exec.c)
counts and clears the batch without receiving a success or failure result.
An unsupported operation or GPU error therefore cannot be propagated through
this interface. The local Metal backend records a sticky error; its synthetic
tests check it, and the experimental native host monitors it and terminates on
failure. In-game rendering has since been confirmed by hands-on play.

A versioned error-reporting interface could let a host stop or report a
failed frame. A per-draw CPU fallback would additionally need a defined
surface ownership and synchronization contract; merely returning failure
would not make such a fallback correct.

### Framebuffer synchronization before snapshots

**The ordering defect is resolved upstream in v0.17.0 by
[#285](https://github.com/sp00nznet/xboxrecomp/pull/285); a downstream API
extension remains.** The executor now offers an opt-in synchronization
callback and invokes it before the framebuffer window or dump reads guest
memory. The carried executor uses that upstream callback and also retains the
Metal path's failure-returning prepare/publish hooks, frozen snapshot metadata,
and indexed-capture diagnostics. Those error and ownership contracts are not
provided by #285, so they are not duplicate patching.

### macOS video decoding

**Known feature gap, not a newly reported defect.** The toolkit documents that
the non-Windows framebuffer window exists but the shared FMV player has no
decoder on those platforms. Determine the title's actual needs with private
local testing before proposing a platform-independent or macOS solution.

### Replay placeholder warning

**Candidate only; runtime impact not established.** Apple Clang warned that
the default one-element `menu_pushbuffer_data` placeholder is indexed at
7455 in
[`nv2a_pb_replay.c`](https://github.com/sp00nznet/xboxrecomp/blob/343b6d8901723b37ce568b2418c5df4e1fe1d223/src/nv2a/nv2a_pb_replay.c).
The replay branch is guarded by a separate menu buffer's length, and the
default menu buffers are empty. Before reporting this as a bug, reproduce
the reachable case using synthetic buffers and check the intended replay API.

### Existing Blood Wake patches

The upstream Blood Wake project already carries numerous toolkit fixes in
[`src/toolkit_patches/`](../src/toolkit_patches/) and
[`tools/xbr_patches.py`](../tools/xbr_patches.py). Assess each against the
toolkit's current revision and prepare a minimal game-independent regression
before proposing a separate PR.

The v0.17.0 rebase assessed the Tzeentchnet changes explicitly:

| Upstream change | v0.17.0 assessment and downstream action |
|---|---|
| [#283](https://github.com/sp00nznet/xboxrecomp/pull/283), ARM64 MMX test | Fully covers the test-portability finding; no duplicate retained. |
| [#284](https://github.com/sp00nznet/xboxrecomp/pull/284), PMADDWD wraparound | Fully covers the scalar-helper finding; no duplicate retained. |
| [#285](https://github.com/sp00nznet/xboxrecomp/pull/285), pre-snapshot backend sync | Retained and used. The downstream failure-returning Metal prepare/publish and frozen-snapshot contract remain. |
| [#297](https://github.com/sp00nznet/xboxrecomp/pull/297), thunk ordinal validation | Accepted as upstream behavior; the kernel-bridge rebase carries no duplicate ordinal check. |
| [#298](https://github.com/sp00nznet/xboxrecomp/pull/298), mono HRTF stereo preservation | Retained. Blood Wake's measured left/right bin routing and room-filter path remain because generic two-channel preservation does not select the title's bin mapping. |
| [#299](https://github.com/sp00nznet/xboxrecomp/pull/299), unimplemented-call reporting | Accepted as upstream behavior; no duplicate reporter was present downstream. |
| [#300](https://github.com/sp00nznet/xboxrecomp/pull/300), framebuffer snapshot locking | Retained and combined with downstream gamma, quincunx resolve, parent-window and backend-owned/no-copy behavior. |
| [#304](https://github.com/sp00nznet/xboxrecomp/pull/304), optional D3D8 target | Fully covers the integration constraint; the Apple dummy target was removed. |
| [#305](https://github.com/sp00nznet/xboxrecomp/pull/305), SDL controller hotplug | Retained and narrowed. Upstream now owns controller cleanup, slot refresh, joystick locking, and polling synchronization. On macOS, guest polling must still avoid enumerating SDL2-compat's device-list cache concurrently with virtual/host hotplug: the carried input patch defers discovery to the main-thread SDL event pump. The focused concurrent-hotplug test reproduced an invalid free without that downstream remainder and passes with it. |

## Blood Wake Recomp

### Mixed constant-color and constant-alpha blend factors

**Code-inspection candidate; Windows reproduction is still needed.** The
D3D11 renderer maps both NV2A constant-color and constant-alpha factors to
D3D11's blend constant. If either factor requests constant alpha, the
renderer replaces the constant's RGB components with its alpha component.
When the other factor simultaneously requests constant color and those
components differ, it consequently uses alpha where the NV2A CPU blend
equation uses RGB. It is not known whether Blood Wake uses this combination.

A synthetic regression can use source factor `0x8001` (constant color),
destination factor `0x8004` (one minus constant alpha), and a blend constant
such as `0x604080C0`, then compare the D3D11 output with the executor's CPU
blend equation. The local Metal test covers this combination; it does not
establish Windows behavior or a game-visible defect.

### Generated fingerprints depend on Windows line endings

**Reproduced on macOS; candidate for an upstream PR.** The pipeline completed
with the pinned toolkit and Python 3.13, but the upstream verifier rejected
all 37 generated files. Their hashes all matched the published values when LF
was converted to CRLF for comparison; the generated files themselves were not
changed. This fork keeps exact-byte verification on Windows and retries the
comparison with Windows line endings on POSIX. Tests also check that changed
content, missing or extra files, and Windows byte mismatches remain failures.

The fingerprint's recorded input hashes for five unchanged C sources also
did not match the clean upstream checkout in either LF or CRLF form. Those
hashes are diagnostic hints rather than a condition for accepting generated
output; investigate whether the public fingerprint metadata should be
refreshed before reporting that separately.

### Preparation without Visual Studio

**Feature proposal.** The existing script supports checking a disc but requires
Visual Studio before it will unpack and translate it. This fork adds
`--prepare-only` to run and verify the portable steps without claiming an
executable was built. It also works as a diagnostic step on Windows.

### Commit guard executable bit

At upstream commit `0bee18112cf0fd28373b3addd9bc83cc137acd0f`,
`tools/git-hooks/pre-commit` is tracked with mode `100644`. On macOS Git skips
a non-executable hook even after `core.hooksPath` is configured, so the intended
guard does not run. This fork changes the mode to `100755`; a temporary-repo
test checks that Git invokes it and refuses a synthetic `.iso` file. The fork
also protects ignored build-output directories, because toolkit analysis
created there can contain game-derived data even when it is not generated C.
Candidate for a small upstream PR; no game data is needed.

### Missing DSP trace shim

The DSP interpreter calls `trace_dsp56k_execute_instruction_disasm`, but the
project's no-op trace shim did not define it. Apple Clang rejects the undeclared
function even though tracing is disabled. This fork adds the missing no-op,
matching the other disabled trace events, and builds the DSP library with Apple
Clang. Candidate for an upstream PR; Windows toolchain validation is still
needed.

### Host and renderer

The original game entry point, window host and D3D11 renderer use Windows
APIs. This fork builds a native macOS host, Metal backend and portable APU/DSP
integration. Synthetic tests exercise their components, and hands-on play has
confirmed the menus and gameplay.
The native host now dispatches APU MMIO on the original guest thread outside
the signal handler and uses the existing SDL output backend. Guest USB remains
disabled. A bounded retail boot exercised CoreAudio, title-driven APU/DSP
setup, and APU interrupts, but audible output has not yet been verified. These
are porting tasks in this fork, not defects proven in the Windows build.

On POSIX, the carried OHCI model now rejects invalid or non-linear transfer
buffers with an error instead of reporting an uncopied transfer as successful.
Its descriptor and DMA paths still need a complete safety audit; this check
does not make trapped USB dispatch safe to enable. A ThreadSanitizer probe
also reproduced a race between physical-page ownership updates and device
reads. On POSIX, the carried allocator, APU, and OHCI now use atomic byte
accesses to the ownership and translation maps, and focused concurrent tests
pass under ThreadSanitizer. These atomic accesses do not pin a DMA span's
mapping, so mapping lifetime still requires a separate solution.
The POSIX allocator also initializes its presence-based heap-reclaim setting
with `pthread_once`; a concurrent first-use test reproduced the previous race
and verifies enabled, `0`, empty, and unset settings under ThreadSanitizer.

#### POSIX device IRQ shutdown

**Confirmed lifecycle blocker; no safe in-process retirement is implemented
after guest entry.**
Joining a device's producer does not retire an IRQ already posted to the
dispatch-gate holder, an executing callback, or guest DPCs queued by that
callback. Pending IRQ bits can also be coalesced or taken into a dispatcher
local before invocation, so clearing or inspecting those bits is not a drain.
Waiting for the gate is not generally safe either: a gate-holding DirectSound
DPC can wait for the APU frame worker. Safe retirement needs a broader,
fallible admission and quiescence contract covering guest workers, DPCs, IRQs,
device access and guest-memory lifetime while keeping required workers alive.
The native host consequently retains guest resources until process exit after
guest entry. This permits the APU to remain live for the boot without unsafe
in-process destruction; startup-failure cleanup disables APU dispatch before
shutdown. USB remains disabled because its DMA and OHCI lifetime contracts
are not solved.

The manual synthetic OHCI and APU callback probes in
`tests/mmio_host/test_irq_shutdown_*` reproduce queued, executing, coalesced
and concurrent shutdown counterexamples. The OHCI probe uses a synthetic
callback and producer with the real gate and stop; it intercepts concurrent
joins instead of performing an undefined double join. The APU probe uses
synthetic guest memory, dummy audio, and the real APU ISR and shutdown; its
expected post-shutdown memory fault is contained in a child. Neither probe
enables a device MMIO trap or uses game data.
Queued and coalesced APU callbacks fault after shutdown clears its guest-RAM
pointer; an executing callback can outlive that shutdown. The concurrent
cases show an APU shutdown returning before another finishes and two OHCI
calls attempting the same worker join. The OHCI queued and executing
callbacks also outlive stop. These observations do not establish game-specific
behavior.

Three bounded CTest cases add a DPC counterexample using the real carried DPC
queue and drain, IRQ gate, APU ISR and APU shutdown. The interrupt is posted
explicitly; its guest ISR and DPC bodies and guest RAM are synthetic. In the
queued case, the ISR queues one DPC which remains unentered and inserted when
shutdown returns; it then runs with the APU RAM pointer cleared. In the executing
case, the DPC begins while that pointer is live and is held inside its callback
after the queue and inserted bit have cleared. Shutdown returns before the
callback finishes, and the callback resumes with the pointer cleared. The
checks include IRQ delivery, guest arguments, queue state and one completed
drain; a separate oracle self-test rejects incorrectly ordered or missing
observations. The probe retains its synthetic guest RAM and does not dereference
freed APU state, enable MMIO or exercise an actual title.

To reproduce with the pinned toolkit and a usable macOS SDK:

```sh
mkdir -p build/irq-probe-scratch
export TMPDIR="$PWD/build/irq-probe-scratch"
cmake -S tests/mmio_host -B build/irq-shutdown-probes \
  -DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
cmake --build build/irq-shutdown-probes --target \
  bw_ohci_irq_shutdown_probe bw_apu_irq_shutdown_probe bw_irq_shutdown_dpc_probe
(
  ulimit -c 0
  ctest --test-dir build/irq-shutdown-probes --output-on-failure \
    --no-tests=error -R '^irq_shutdown_dpc_' &&
  env -i TMPDIR="$TMPDIR" build/irq-shutdown-probes/bw_ohci_irq_shutdown_probe &&
  env -i TMPDIR="$TMPDIR" build/irq-shutdown-probes/bw_apu_irq_shutdown_probe
)
```

Select a locally installed SDK if the example path differs. The OHCI and APU
callback probes remain manual and excluded from CTest. The DPC counterexamples
are in the default build and labeled `counterexample`, `irq` and `dpc`; each
has a 30-second CTest timeout. Their passing result means the known unsafe
behavior was reproduced, **not** that shutdown is safe. If a counterexample
stops reproducing, review and replace it with a genuine retirement regression;
disappearance of one failure is not proof of safety.

The former manually linked DPC ThreadSanitizer probe hung before `main` on this
host. A bounded process sample showed SDL2-compat's error dialog running
modally; a dyld trace showed its SDL3 search resolving `@loader_path` relative
to the TSan runtime and failing to find SDL3. Adding `/opt/homebrew/lib` to
`DYLD_LIBRARY_PATH` allowed both original cases to finish. The CMake DPC target
now adds a discoverable SDL3 library directory to its build rpath, and CTest's
timeout also bounds failures before the probe's own alarm is installed. If
SDL2-compat needs SDL3 in a non-discoverable location, configure with an
appropriate `CMAKE_BUILD_RPATH`. This identified a loader/test-harness issue,
not a demonstrated production shutdown deadlock.

For example, use a separate TSan build with the same SDK and scratch directory:

```sh
cmake -S tests/mmio_host -B build/irq-shutdown-tsan \
  -DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer"
cmake --build build/irq-shutdown-tsan --target bw_irq_shutdown_dpc_probe
TSAN_OPTIONS=halt_on_error=1:exitcode=66 \
  ctest --test-dir build/irq-shutdown-tsan --output-on-failure \
    --no-tests=error -R '^irq_shutdown_dpc_'
```

The three DPC checks passed in normal, optimized, TSan and combined
ASan/UBSan builds, including repeated runs. Sanitizer coverage of these
controlled synthetic cases is not evidence that the broader device, DPC and
guest-memory lifetime contract is safe.

A separate `retirement_reference_model` CTest exercises a bounded synthetic
global admission and quiescence protocol, including IRQs claimed into a
dispatcher local, DPC requeue/cancel while executing, late continuations,
concurrent closure and a callback requiring a still-live service worker.
It is **not wired to the runtime** and does not replace the real-bridge
counterexamples. Its assumptions, failure handling and unresolved integration
requirements are detailed in
[`tests/mmio_host/RETIREMENT_MODEL.md`](../tests/mmio_host/RETIREMENT_MODEL.md).

#### MMIO dispatch experiment and production APU path

The macOS MMIO test suite also has a test-only same-thread trampoline
experiment. It defers a trapped access outside the signal handler and uses a
second signal return to restore the interrupted state. Synthetic tests include
real APU and OHCI register callbacks. A bounded counterexample also shows that
masking fault signals inside a callback can make nested device DMA hang. In a
separate crossing-access probe, the fault address did not match the first word
of the ARM64 pair instruction; the handler rejected it.

The APU-only form is now connected to the native host. It preallocates guarded
stacks and slots, validates each instruction's complete effective span before
dispatch, runs the lock-taking callback on the original guest thread, and
restores the captured machine state through a second genuine signal return.
Each stack remains assigned to one APU-touching thread until uninstall, while
a separate active flag tracks callbacks; this prevents another thread from
reusing a still-live signal-return frame. Nested or unrelated faults fail
closed, slot exhaustion fails explicitly, cancellation is suppressed during
the callback, and dispatch is enabled only while the constructed APU is live.
OHCI remains test-only because its DMA and lifecycle requirements are not
satisfied. A bounded retail run exercised the path, but broader instruction
coverage and audible output remain to be validated.

## Local toolchain note

The machine's default macOS 27 SDK failed even a CMake compiler link test:
the installed linker rejected an `arm64e.x1` architecture in its SDK stub.
Selecting its already-installed macOS 26.5 SDK allowed the baseline toolkit
build and tests to run. This is a local SDK/toolchain mismatch, not an
xboxrecomp issue.
