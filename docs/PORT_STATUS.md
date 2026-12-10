# Port status

Honest state of the port, milestone by milestone, with what is verified where. The exit criteria are
`docs/porting-plan.md` §6; this file says whether they have been met, and what has actually run on a
console versus only on the build machine.

Last updated with the Xbox hardware rules folded in (`docs/ARCHITECTURE_XBOX_D3D12.md`).

## 2026-12-06 playbook hardening: scorecard 14/14

`scripts/xbox_preflight_audit.py` (the playbook's guardrail, now run by
`tools/local_precheck.sh` on every push) reports **100% (14/14)** and **0 issues**.
What that number is made of, and what was fixed to get it:

* **The audit is clean.** Its 26 original hits were 24 vendored desktop arms of
  `upstream/bbhost` (behind `#if defined(_WIN32)`/`#else`, which cannot compile
  under `BBX_UWP`) and two of ours. Each desktop arm now carries
  `xbox-audit-ignore: <reason>`, and `tools/check_console_memory.py` fails a bare
  marker, so the escape hatch explains itself. The two real hits: the syntax-check
  stub declared `CreateReservedResource`/`UpdateTileMappings` (deleted — a
  reintroduced call is now a compile error), and a self-test status string.
* **Crash-loop safe mode** (was MISS): `xbox/platform/boot_guard.{h,cpp}`,
  `boot_guard.flag` in LocalState, two consecutive dead launches put the next one in
  safe mode. `docs/console-ux.md` §6.
* **10-foot theme** (was MISS): `xbox/platform/theme_tokens.h` + `docs/DESIGN.md`,
  with a contrast table that found two real failures (tertiary grey at 3.75:1, blue
  text at 3.9:1 on an elevated surface) and fixed both. Safe area, body size and the
  hint bar are asserted at 720p/1080p/4K.
* **Zero-PC diagnostics**: the log tail on the LAN at `http://<xbox-ip>:8080/logs`,
  read-only, opt-out in the ini, `privateNetworkClientServer` in the manifest.
* **CI**: ninja `-k 0`, and the playbook's audit runs against the *packed* manifest.
* **479 host tests** (was 469): adds `resource_caps_test` (8 tests for Xbox CPU core partitioning across 1/4/6/7/8/16-core & sparse masks, `ClampGuestAffinityMask` fallback, heavy guest worker pool classification, and `PresentLatencyTripwire` 500 ms cooldown / 2x>1000 ms / single `max_present_ms_abort` abort), `[xbox]` default INI key test (`tests/ini_test.cpp`), and `queue_mutex_wait_ms` + raw `dxgi_call_ms` diagnostic formatting test (`tests/gpu_watch_test.cpp`).

Still not verified: anything that needs a TV. `docs/NEXT_CONSOLE_TEST.md` is the
fifteen-minute checklist for the next physical run.

## 2026-12-06 compact backing and retirement follow-up

**Priorities 1–2 still require physical console acceptance; Priority 3 is deferred.**
The earlier audit below is historical. Its remaining 256 MiB slab replacement
is now implemented: 32 MiB committed DEFAULT resources, 248 data slots plus a
64 KiB guard, unchanged 7.75 GiB mapping coverage and shared aliases. Sparse
4 GiB allocation-request tests demonstrate 512 MiB versus 4,096 MiB for sixteen
scattered old-slab touches, without increasing the guest or process budget.

Space1 buffer pointer headers preserve cross-slab V# loads/stores/atomics;
index/indirect staging uses run lists too. No 16 MiB SRV data snapshot ring is
allocated. Eight copy-on-write space3 descriptor tables pin both recorded lists
and actual submission fences. Page-table/slab/descriptor/staging lifetimes and
budget charges survive in a device-owned retirement queue until confirmed
completion. Discard is explicit contents discard, not lossless eviction.
A failed wait/device-removal sentinel never frees or recycles those objects;
unconfirmed terminal teardown is quarantined, not reported as completion.
See `memory-budget.md` §10 for the precise scope and failure policy.

Local verification: **390 host cases, zero failures**, **81 ASan/UBSan cases,
zero failures** (leak detection enabled), **20 Windows syntax units** and the
four console API-guard self-tests pass. The local real GCN/bake self-test passes
all six containers through HLSL generation; signed DXC and the real Windows
SDK/UWP/package/import gates are delegated to branch CI.
[CI 47621067582](https://github.com/youdedend/BloodborneXbox/actions/runs/47621067582)
on `7c84e89` passed **both jobs**, including the new sanitizer step and six
signed shader containers. In particular, `cs_bound` produced 4,208 bytes of
signed DXIL (digest `0c5009e5a644fca018bbb95db33b1df5`) and `ps_bound` 4,412
bytes (digest `54b6f9df41dd3909bb829a791deabe34`). The UWP executable,
package/import gate, guest-link/map evidence and symbol artifacts passed.
The final follow-up retains every device descriptor heap during terminal
quarantine and refuses guest-memory initialization below binding tier 3.
The package artifact also includes `bbxbox.msix`, a hash-checked copy of the
same signed UWP container as the existing `bbxbox.appx`; existing install
instructions and certificate/dependency artifacts are unchanged. Final HEAD
must additionally pass the same CI gates after this evidence update.
No physical Xbox results are claimed: process AppMemoryUsage, Yharnam streaming,
GPU timing/visual parity and device-loss behavior still need Series S/X captures.

## 2026-12-06 stability audit

**Priorities 1 and 2 are not complete. Priority 3 remains deferred.** Historical
milestone claims below describe their original build evidence, not console
acceptance of the current branch. The baseline `ci` run 46379281724 was green
on main. Branch CI evidence for this audit is recorded below.

Implemented in this slice:

* Removed dormant reserved-buffer tile commitment and its `Device` wrapper.
  The committed slab path remains; no buffer tile mappings are supported.
* Added per-instance `BudgetAccount` ownership so guest GPU slab charges are
  returned on teardown/recreate without freeing another subsystem's balance.
  GuestMemory now charges the device-reported allocation footprint for its
  page table, guard, boot staging, upload/readback and copy scratch as well.
  Readiness is published only after the entire creation/upload sequence succeeds;
  a partially allocated page table after OOM cannot enable guest dispatches.
* Rejected overflowing virtual/physical/page-index mappings and addresses
  outside page-table coverage before mutation. Added boundary and no-mutation
  regression tests, including the last representable page.
* Added a self-tested source gate against reserved-resource/tile-mapping and
  PSO cached-blob APIs, which the Win32 import audit alone cannot detect.
* Hardened ring/descriptor/target retirement: compute and graphics propagate
  failed waits before reusing params, indirect arguments, index staging/upload,
  SRV snapshots or RTV/DSV slots. The D3D12 fence's device-removal sentinel is
  not treated as successful retirement. `bbx_fence.h` supplies the shared policy;
  six deterministic tests cover wait failure, false success and device removal.
  Device waits verify the completed value after the event and fail closed if a
  wait event cannot be allocated. This is not a proof that every replay/untile
  race or teardown/device-loss lifetime is fixed.
* Replaced obsolete desktop-oriented backend/shader guidance (FL12_0,
  SM6.6, enhanced barriers, -O3 console compilation and an assumed universal
  fallback) with the actual console implementation and its remaining gates.

Upstream review used GitHub's actual pinned source and recent commit history:
`droogie/bbhost` at `a317321c7fea9f34cb002a4796d492f461ff52dd`,
`src/core/memory.cpp:19–40` (desktop allocation, not an AppContainer replacement),
`src/host/gpu.cpp:210–227` (on-demand host imports) and `:826–865`
(retirement/deferred table publication). The latest upstream commit checked,
`daea6d09479b`, changes NP signaling/Matching2 identity and session code; it is
not a GX/lifter/slab fix and was not blindly merged. Recent GCN/render history
was checked as well; the pin already contains those reviewed rendering fixes.

Local baseline: **366 host cases, zero failures**. After this slice:
**380 host cases, zero failures**, all **20 Windows-only translation units**
syntax-checked, and the console API guard's **4 self-tests** pass through
`tools/local_precheck.sh`. The sandbox has no Windows SDK or DXC installed;
the pinned DXC release download redirects to a host blocked by sandbox egress.
Signed shader compilation and actual UWP/import/map/package checks are delegated
to the branch CI, not claimed from the local syntax check.
The first memory/accounting slice (`1e40c44`) passed both jobs of
[branch CI 47617265530](https://github.com/youdedend/BloodborneXbox/actions/runs/47617265530):
374 host cases, signed shader self-test, Windows/UWP build, guest-link/map checks
and packaging/import gate. The fence-retirement revision (`d703bd1`) passed both jobs, including the
380-case host suite and signed shader gate, in
[run 47617664838](https://github.com/youdedend/BloodborneXbox/actions/runs/47617664838).
The latest branch run must additionally cover the readiness guard and this
verification record. The 51-case budget/descriptor/page-table subset also passed
AddressSanitizer + UndefinedBehaviorSanitizer locally with leak detection enabled;
this covers the portable model, not the D3D12 driver. A synthetic-map symbolication
smoke check passed; real executable/map evidence comes from Windows CI.
The existing audit emits notices for CRT and payload DLL desktop imports; this
slice did not weaken that audit or claim those DLLs are hardware-validated.
No physical Xbox is attached to this environment. No fresh crash log, memory
trace or capture was supplied for this revision. Compilation cannot establish
boot completion, Yharnam playability, GX/YEBIS parity, audio stability, or safe
operation under the 5,120 MiB hardware ceiling on either console.

At the end of that earlier slice the compact replacement was still open; the
follow-up above supersedes that status. Whole-process memory telemetry and
physical hardware acceptance remain open. Required hardware evidence:
Series S and Series X cold boot and Central Yharnam/travel logs, AppMemoryUsage
and limit, slab/budget counters, frame times, and any `ui_phase`/`gpu_mutex`
watchdog or device-removal report (symbolicated against the matching build).

## Milestones

| Phase | Work | State |
|---|---|---|
| P0 | UWP shell, launcher, memory contract, packaging, CI, import audit | **Implemented; not yet run on console.** `.appx` layout, manifest (`codeGeneration` + `removableStorage` only), SDL3-uwp/libuwp cached dependency build, memory self-test, `check-imports.ps1`, `local_precheck.sh`, CI. |
| P1 | Guest boot + HLE + audio/input, no rendering | **Linked; not booted.** The portable core (`elf`, `imports`, `thunk`, `tls_rewrite`, `sha256`, `paced_file`, `memory`, `bbx_self`) is compiled by the host test build and unit-tested (191 cases). The UWP arena adapter (`guest_memory_bbhost.h`) is what bbhost's `core/memory.h` resolves to under `BBX_UWP`. **The boot input is solved:** `src/host/core/bbx_self.{h,cpp}` decodes the fSELF wrapper (`4f 15 3d 1d`) into a flat ELF and is shared by `load_orbis_elf` and `gpu::eboot_shaders`, so a real `eboot.bin` from a retail disc dump is read instead of the encrypted bytes. Run against the user's own 93,825,704-byte `eboot.bin` it produces a 93,667,640-byte ELF whose `e_entry` lands on the x86-64 prologue in `ph0`, whose `PT_DYNAMIC` carries the Orbis tags, and that still holds all 5,493 `OrbShdr` containers the bake step needs; plain ELF input passes through untouched, and a retail-encrypted SELF is refused with a diagnostic instead of a garbage image. Segments are placed from the wrapper's own entry table (the file's offsets are not the image's), and `PT_LOAD`/`PT_DYNAMIC`/`PT_SCE_DYNLIB_DATA` that cannot be placed is a hard error, not a hole. **The guest's file system is routed off the CRT.** `hle/fs.cpp`, `hle/fios.cpp` and `hle/save_commit.cpp` no longer call `_open`/`_read`/`_stat64`/`FindFirstFileA`/`std::filesystem`/`CreateFileW`: they call `xbox/platform/host_fs.h`, one table of operations with two implementations — the CRT and POSIX for a desktop build (`upstream/bbhost/src/core/host_fs_desktop.cpp`, which the host tests exercise) and `CreateFile2FromApp`/`GetFileAttributesExFromApp`/`FindFirstFileExFromApp`/`MoveFileFromApp`/`RemoveDirectoryFromApp`/`ReplaceFileFromApp` in the AppContainer (`xbox/platform/host_fs_uwp.cpp`). The path policy — `/app0`, the update folder ahead of the base dump, the mods and plugin overlays, `/data`, mount points, the case-insensitive fallback — is unchanged and now runs unchanged on both; the save commit's moves, flushes and recoveries go through the same seam, and its protocol has a test of its own. The app runs the seam's self test once at boot and logs one line, so an AppContainer that refuses a call says so at launch instead of at the game's first save. **The console's memory layer is the AppContainer's.** Direct memory is a
`CreateFileMappingFromApp(..., PAGE_READWRITE | SEC_RESERVE, ...)` section, not a
6 GiB RWX one: RWX is refused outright by the container, and without
`SEC_RESERVE` the whole size is charged at creation and Game Mode's 5,120 MiB
ceiling answers `ERROR_COMMITMENT_LIMIT`. The guest's two fixed windows
(4 GiB direct memory, `0xff00000000` GPU alias) are reserved at the first
statement of `main.cpp` (`xbox/platform/guest_windows.cpp`, through the same
`win_vm` layer), because a UWP title cannot relaunch itself when ASLR wins the
race the way a desktop build does. `core/win_vm.cpp` binds the container's
`VirtualAlloc2FromApp` and asks kernelbase for the view entry points by name —
the SDK's app-partition import library otherwise pulls in `MapViewOfFile2`,
which the audit refuses. The page protections in `write_watch.cpp`,
`win_watch.cpp` and `kernel.cpp` are `VirtualProtectFromApp`, and
`core/host_clock_shim.h` supplies `clock_gettime` over the Win32 clocks (the
Store SDK has no `<pthread_time.h>`). **The guest runtime compiles for the console — all 23 files of `src/hle` — and is linked into the app.** The
`bbhost_guest` library is forty-four translation units: all twenty of `src/core` that
a console build uses (every one except the Linux VM layer and the desktop host-fs
backend), the winpthreads shim, and all twenty-three in `src/hle` —
the file system, `fios`, save commits, the kernel, pthreads, the
synchronisation primitives, the variadic shims (asm and all), libc, gnm's
resource tracking, the audio stack (`audio`, `ajm`, `avplayer`), `dialog`, the
network modules (`net`, `http`, `np_matching2`, `np_signaling`), `runtime`, the
guest console, and the last four (`video`, `system`, `gnm_exec`, `gx_trace`) —
compiled against the Store SDK and the AppContainer on every Windows run, and
linked into `bbxbox` with `bbhost_gcn`/`bbhost_host`/`bbhost_engine`
(§"What the packaged app contains"). **Compiled and linked is not booted:** no
guest ELF has been loaded at run time and no HLE entry point has executed, so
this row is "the runtime is in the app", not "the game starts". Getting there needed three things upstream's MinGW build had for
free:

  * `xbox/winpthreads_shim/` — `<pthread.h>`, `<sched.h>` and `<sys/time.h>`
    over `SRWLOCK`, `CONDITION_VARIABLE`, `CreateThread` with an explicit stack
    *reservation*, and the Win32 clocks. A mutex is one pointer, allocated on
    first use, so a zero-initialised `pthread_mutex_t` is valid without an
    initialiser macro; `pthread_self()` makes a record for threads the shim did
    not create, so `main`, SDL's threads and the D3D12 worker are not special
    cases;
  * `thunk.cpp`'s module-level asm and `SYSV_VA_ENTRY` open with
    `.att_syntax prefix`, because clang-cl hands a module-level `asm("...")` to
    the assembler in Intel syntax — which is what `unknown token in expression`
    at `push %rbp` was. The GCC-style extended asm inside functions was always
    AT&T. `/arch:AVX2` for the vector save area, as the console's Zen 2 is;
  * strict W^X: `host_page_alloc(size, true)` comes back *writable* on the
    console (`VirtualAllocFromApp` refuses `PAGE_EXECUTE_READWRITE` even with
    the `codeGeneration` capability), and `host_page_make_writable` /
    `host_page_make_executable` are the pair every writer of generated code
    uses — the thunk stub page flips its pages, stores the bytes, flips to
    `PAGE_EXECUTE_READ` and flushes the instruction cache.

**All of `src/hle` compiles for the console: 23 of 23.** The last four
(`video`, `system`, `gnm_exec`, `gx_trace`) needed three small local changes and
no host-header surgery: `host/ingame_menu.h` now declares opaque handles under
`BBX_UWP` (it was the only one of the six "Vulkan headers" that carried a single
`#include <vulkan/vulkan.h>`; the `gxvk*`/`cb_capture`/`list_resolve` headers
only ever had the name), `hle/gnm_exec.cpp` needed `<array>`, and
`hle/system.cpp`'s save-directory `::stat`/`S_ISDIR`/`fopen` became the host-fs
seam — the save folder on a granted USB stick is not the CRT's to open.
`host/window.h`'s `host_pad_rumble(std::uint8_t small, ...)` lost a parameter
name to `<rpcndr.h>`'s `#define small char`. Forty-four translation units total:
`20/20` console `src/core`, `23/23` `src/hle`, and the winpthreads shim.

**The `<dump>\mods` overlay is a launcher switch.** The Arabic localisation for
CUSA03173 v1.09 is loose files under `msg/`, `font/` and `menu/` plus a patched
`eboot.bin`. `LauncherModel` now carries `mods_present` (asked of the dump root
through the dump's own file seam), `mods_enabled` (`[dump] mods`, on by default
when the folder exists) and `modded_eboot_ok` (`[dump] modded_eboot`, off by
default, offered *only* with the overlay on, and marked dangerous because it
loads a v1.09 eboot whose SHA-256 is not the pinned one — `BBHOST_ANY_EBOOT`'s
meaning, and the digest is logged either way). Four new tests cover the four
states, and the whole suite is green (the count lives in "Verified here", where the
precheck compares it with what the build printed).
**The host layer and the guest's own code compile too, as two more libraries.**
`bbhost_host` is thirty-one translation units of `src/host` (upstream's own
`host/gpu_stub.cpp` covers the entire `host_gpu_*` surface with no Vulkan at
build time; then the audio device and its ATRAC9 path, the bindings, the frame
stats, the list plumbing, `gxvk_*`'s bookkeeping, the shader override and
bundle tables) plus `replay/json.cpp`. `bbhost_engine` is fifty-eight: the whole
of `src/decomp`, all of `src/engine` except the six that reach the frame
generator, the two upscalers or the ImGui menu, and `src/net`. That is **133
translation units compiled for the console**, and the last two libraries also
needed the `.att_syntax prefix` fix (the engine's `frame_ret` and friends are
module-level asm too).

The three libraries are **on `bbxbox`'s link line**. `xbox/CMakeLists.txt`
links `bbhost_gcn bbhost_guest bbhost_host bbhost_engine` (plus `bbx_atrac9` and
`bbx_monocypher`) whenever `BBX_GUEST_LINK` is on — which is the default, and the
configuration CI builds, because neither `xbox/scripts/build.ps1` nor the
workflow passes `-DBBX_GUEST_LINK` — and defines `BBX_GUEST_BOOT`, so
`platform/bbhost_bridge.cpp` compiles its real `StartGuest` instead of the arm
that logs `BBX_GUEST_LINK=OFF` and returns. "What the packaged app contains"
below is the three facts that say the packaged binary carries the guest, and the
check that keeps them true. Linked is not booted: no guest ELF has been loaded
at run time and nothing has run on a console.

The census machinery that got the link there is still worth keeping, because the
same channel serves whatever gap comes next: the app links with `/ERRORLIMIT:0`,
and `xbox/scripts/build.ps1` turns a link failure into one deduplicated
`undefined symbols` annotation (each symbol with the object that wanted it, up
to 50 KB) instead of the first eighty lines. The sandbox cannot read job logs —
`results-receiver.actions.githubusercontent.com` is not reachable and the API's
log endpoint is 404 — so the annotation *is* the channel. It is also, in
hindsight, the same evidence from the other side: a symbol that is not on the
link line can neither collide nor go missing, so the two diagnostic runs before
the fix (`duplicate symbol host_gpu_*`, `undefined symbols
PipelineSet::CreateGuestRootSignature / host_render_worker_jobs`) could only
speak about objects that were linked.

`src/hle` is **not** linked into `bbxbox` yet: `runtime.cpp` pulls `thunk_wrap`, the guest-thread entry points, the fs HLE and the audio stack, so the HLE/VM hook routing (`win_vm.cpp`, `hle/fs.cpp`, `hle/fios.cpp`, `hle/audio.cpp`) is the next milestone step. Nothing has booted a game. |
| P2 | D3D12 device, swapchain, replay of clears/copies/barriers/markers | **Written and compile-verified; not yet run on a console.** `bbx_d3d12.cpp`, `device.cpp` (11_0 device, WARP refused, caps validated, one queue + fence + three frame allocators, bounded heaps, device-loss capture), `swapchain.cpp` (CoreWindow flip-discard ×3, plan-sized, inverse-scaled, RTVs, resize, present), `pipeline.cpp` (one root signature per pass: 32-bit constants in `b0`, Tier-3 typed tables in space 0, `t0`/`u0` for the compute passes; PSOs created on first use from the build-time DXIL and accounted through `bbx_psocache`; **no `CreatePipelineLibrary`**) and `replay.cpp` (WalkStream before emitting, clears, copies, barriers, markers as PIX events, the untile dispatch from `bbx_untile`'s plan, present + overlay passes, and the boot GPU self-test through a READBACK heap) are compiled by the Windows job against the real SDK and type-checked locally by `tools/syntax_check.sh`. `xbox/platform/hud.cpp` lays the boot report out as solid quads (a 3x5 font, so no atlas is needed for P2) and `xbox/platform/d3d12_session.cpp` owns device + swapchain + pipelines + replay behind an `IUnknown*`, which is what `main.cpp` calls — the app therefore **links and packages** with the
whole P2 path in it (run `43734984657`). Six shader entry points are embedded as SM 6.4 DXIL; no compiler ships. **What P2 does not do:** image copies (`kCopyImage`, `kCopyBufferToImage`, `kCopyImageToBuffer`) are counted and deferred to P3's resource table, per-draw state from the stream is not replayed, and the launcher's own UI is still SDL's — the GPU path currently shows the boot report and the self-test row. No console has run any of it. |
| P3 | GX draw path: pipelines, bindless descriptors, vertex fetch, buffer shadow | Design + `bbx_psocache`/`bbx_caps` landed. |
| P4 | YEBIS, Scaleform, compute tessellation, FSR | Policy landed (`bbx_tess`), kernels pending. |
| P5 | DXIL precompile + PSO cache + quarantine + USB sync | Cache and quarantine landed and tested; DXIL compile and USB sync pending. |
| P6 | 60 FPS pass | Pending. |

**The guest's GPU is the port's device, not the stub (Slice 5B-1).** `host/gpu.h` is the
surface `hle/gnm_exec.cpp` and `hle/video.cpp` call; upstream answers it from
`host/gpu_stub.cpp` when Vulkan is not at build time, which means a boot never
waits on a fence and never draws. The console now answers it from
`src/host/d3d12/host_gpu_d3d12.cpp`, which is a seam over the port's own
`D3d12Session` rather than a second device: the session installs a
`GuestGpuBinding` (`src/host/d3d12/host_gpu_d3d12.h`) at `Create` and clears it
before it destroys the device. What that makes real now:

* **the timeline fence** — `host_gpu_submit`/`host_gpu_flush` signal the device's
  fence and `host_gpu_submissions_completed`/`host_gpu_work_needs`/
  `host_gpu_wait_completed` read it, so an EOP or label wait is a wait on work
  that was actually submitted, and `g_flip_after_gpu` tracks submissions;
* **the guest's memory** — `bbx_guest_mem` (`GuestPlan`, `GuestMemory`) builds the
  two-level page table and the 256 MiB slabs `space3 t0`/`u0..u31` name, slab `0`
  being the 64 KiB guard page every unmapped table entry points at; slabs are
  resident only where the plan puts a window, so the console pays for what the
  guest maps and not for 32 * 256 MiB out of Game Mode's 5,120 MiB. Every
  unmapped L1/L2 entry points at slab 0 offset 0, so a stray lane reads the guard
  page instead of faulting (or of corrupting a live one);
* **the guest root signature** — `pipeline.cpp` creates a console 1.0 signature of
  4 DWORDs (`bbx_guest_root.h`: the `StageParams` CBV at `b0, space1`, the
  space-1 SRV/UAV/sampler table the emitted shaders declare, and the space-3
  table for the page table and the 32 slabs), with no static samplers and no
  `ID3D12PipelineLibrary`.

**And the compute pipeline on top of it (Slice 5B-2a).** `platform/guest_compute.cpp` now
runs a dispatch rather than refusing it:

* the program at `COMPUTE_PGM_LO/HI` is read out of the guest's own memory (the
  `OrbShdr` footer gives its length, a program without one is decoded to its
  `s_endpgm`) and patched exactly as the bake patches it;
* its key is built the way the bake builds it — the same words, the same
  `gcn::translate`, the same `predict_image_dims`, the same `ConsoleStageKeyOf`
  — so a look-up hits the blob the bake wrote instead of a shader this build
  invented;
* the blob is inflated from `<dump>/bbx_shaders.cache` (validated once against
  its stamp: `dxil-6.4`, `rs-1.0`, `tables`, `11_0`), and the compute PSO is
  created on first use against the guest compute root signature, with `PsoCache`
  owning the budget and the eviction;
* the dispatch is recorded with one shader-visible CBV/SRV/UAV heap and one
  sampler heap, the 512-byte `StageParams` block as the root CBV at `b0, space1`
  (its `user_sgpr` from the dispatch's own user data — with `kCbSsbo = false`,
  `kBindless = false` and the space-3 lowering, that is the whole contract a
  console compute shader has, not a placeholder), the space-1 tables, the space-3
  page table and slabs, then `Dispatch` or `ExecuteIndirect` (the arguments are
  the guest's own three dwords, in the slab the page table puts them in — no
  copy) and a UAV barrier.

The four D3D12 rules that decide the signatures are stated in
`docs/ARCHITECTURE_XBOX_D3D12.md` §3.4 and enforced by `bbx_guest_root.h`: a
sampler never shares a table with a CBV/SRV/UAV range, `b1..b63`/`t0..t63`/
`u0..u63`/`s0..s63` are covered, vertex and pixel get their own tables (compute is
5 DWORDs, graphics 9, ceiling 64), and the guest arena is an index space over the
device's *one* shader-visible heap with a `FLAG_NONE` source heap, because
`CopyDescriptorsSimple` refuses a shader-visible source.

What is still counted and refused, rather than guessed (Slice 5B-2b): resolving a
space-1 descriptor from the dispatch's user data (which V#/T# a baked binding
names is the translator's `ResourcePath`, and binding the wrong buffer is worse
than binding none — the slots are null descriptors today), the whole graphics
half (`host_gpu_draw`, render-target views, the blits), and sampled resources.

**The first half of that is in and tested (5B-2b step 1).**
`src/host/d3d12/bbx_guest_vsharp.{h,cpp}` decodes a V# the way the translator
does (base in words 0/1[15:0], stride in word 1[29:16], `num_records` in word 2)
and answers the only three questions that can be settled without a device: is
this a null slot (GCN reads zeroes — the null descriptor already says so), is the
range inside one 4 GiB region of the guest's window (the page table's `va_hi` has
no carry, so a range that crosses one cannot be walked and is refused rather than
mapped halfway), and is it aligned and non-empty. `tests/guest_vsharp_test.cpp`
pins twenty cases — the boundary ones included: a range ending exactly on the 4
GiB line binds, one byte past it does not, and `base + bytes` saturates rather
than wrapping into something that would look bindable. **Where the table lives is now the program's answer, not the port's.**
`src/host/d3d12/bbx_guest_path.{h,cpp}` restates bbhost's `resolve_resource_impl`
walk (a user SGPR, a chain of dereferences, an offset in the last block, with the
same two refusals: a pair past user SGPR 15, and a read the caller cannot supply),
and then decodes the *instructions*: a compute program loads its resource table's
address with `s_load_dwordx2 s[d:d+1], s[u:u+1], off` out of a user pair and then
reads a V# through what it loaded, so `DecodeTableSlot` answers with the slot the
program used and the two instructions it read it from. `tests/guest_path_test.cpp`
builds those instructions as dwords (gcn/decode.cpp's SMRD layout: `0b11000` in
bits 31:27, op 26:22, sdst 21:15, sbase 14:9 as a pair index, immediate flag bit
8, byte offset 7:0) and asserts the slot: user data 0 when the program says
`s[0:1]`, user data 8 when it says `s[8:9]`, and no slot when the loaded value is
never dereferenced, when only a V# is loaded, when the load is a single dword, or
when the instructions are past `s_endpgm`. `platform/guest_compute.cpp` runs that
decode once per program and logs the slot, the evidence pair and the table offsets
the program reads, so the next step is checked against a dump rather than a guess.

The base a V# names is 40 bits (eight bits of word 1), which is the rule bbhost's
`interp_base` and gpu.cpp's V# print both use; the first version of `DecodeVSharp`
read sixteen, which would have lifted a buffer's stride into its address.

The plan crosses to the console as one line of text (`SerializePath` /
`ParsePath`, strict on the way in: an unknown key, a slot outside the sixteen user
SGPRs, or a load step without its flag is refused rather than half-understood),
because the bake has the translator's assignment and the console does not. The
round trip is tested by resolving the parsed plan and comparing the address and the
words with the original's.

**The bake's binding assignment is now an artefact, and the console binds from it
(5B-2b step 2).** `tools/bbx_bake_cache.cpp` writes `bbx_shaders.paths` beside the
cache: `# bbx_shaders.paths v1`, then the cache's own stamp, then one line per
binding (`bind <key> <stage> <t#/u#> <srv|uav> user=…;imm=…;fin=…;finv=…;loads=…` —
the committed `SerializePath` spelling) and a comment per key carrying the counts
the console cannot see (buffer bindings recorded, addresses left out because a
pointer has no length, images, samplers). `src/host/d3d12/bbx_path_table.{h,cpp}`
is the reader, and it is the trust boundary: a table whose stamp is not the
cache's is refused whole, and so is a line this format did not write, an unknown
record kind, a binding outside `t0..t63`, a bad path, or the same binding twice —
eight `tests/path_table_test.cpp` cases, because one accepted wrong plan binds
another buffer's bytes and no frame explains it. `bbx_guest_binding.{h,cpp}` turns
a plan into a descriptor in three steps that each refuse by name — the path
resolved against *this dispatch's* user data, the V# decided (`DecideSlot`), the
range inside one slab (`ContiguousSlab`, because one D3D12 buffer view names one
resource) — and `tests/guest_binding_test.cpp` pins all nine verdicts including
the two-slab range and the unaligned V#. `platform/guest_compute.cpp` loads the
table with the cache, and per key change (waiting for the device first: the region
is one per stage, so the previous key's writes go back to null) writes a UAV view
per planned binding into the compute stage's slots, logging one line per key with
what was written and what was refused; a slot with no plan stays a null
descriptor, never a default view.

**The graphics half's first step is the draw's identity (5B-2b step 3a).**
`src/host/d3d12/bbx_guest_draw.{h,cpp}` decodes what a draw *is* from the guest's
own registers at the offsets `host/render.cpp`'s `draw_inputs_from_registers`
reads: the two stage programs (address from PGM_LO/HI with the 40-bit form the
compute stage uses, RSRC1/RSRC2, the sixteen user SGPRs), the render targets
(CB_TARGET_MASK × CB_COLORn_BASE, with the format from CB_COLORn_INFO decoded by
the port's own table — its NUMBER_TYPE field differs from a T#'s nfmt in exactly
one value, sRGB 6 vs 9, which is written out rather than passed through), the
target extent from PITCH and SLICE, the depth format from DB_Z_INFO's two bits and
the stencil plane, and the scissor rectangle `draw_scissor` builds. It refuses
four ways, each with the register values in the line: no vertex program, no pixel
program, no enabled target, an unmapped target format, a slice shorter than one
row, and a draw whose `VGT_SHADER_STAGES_EN` enables a stage other than VS/PS (the
session passes that word; the decoder does not re-derive the stage list). `tests/guest_draw_test.cpp` pins fifteen cases and the fingerprint
`host_gpu_draw` logs "once per unique draw" with. `host_gpu_draw` now decodes,
logs, and refuses by name; it still returns false, because the pipeline that would
make the draw real is the next step, and a draw reported as drawn while nothing
was submitted is the one stub this port does not keep.

Two honest limits of that step, both logged rather than hidden: the console's
fixed choices keep constant buffers constant (`ConsoleStageOptions::kCbSsbo`), so
the translator declares no storage-buffer binding today and the file records zero
buffer bindings per key — the counts in its comments say so — and a read-only
(`t#`) view over guest memory is refused by name, because the slabs would need a
read state and a transition this pass does not record yet. Both are what the
graphics half (vertex fetch, tbuffer loads) and the sampled-resource half will
turn into real bindings.
Every dispatch that cannot run says so once by key, with the reason in the log
(`host_gpu_d3d12.cpp`'s `GuestDispatchReport()` and `guest_compute.Report()`).

## The first console run's fault storm (fixed)

The first Series X run at 954a97c logged 3.2 MB of `code=0x40010006` and died in
`0xC00000FD`. 0x40010006 is `DBG_PRINTEXCEPTION_C`, which is what
`OutputDebugString` raises: the first-chance handler logged it, logging raised
another, and the recursion ended in a stack overflow. `src/host/core/bbx_fault_filter.{h,cpp}`
now owns the rule and `xbox/platform/log.cpp`'s handler is written to it: the
debug-print, breakpoint, single-step and C++-throw codes are passed on untouched;
a fault that arrives while the handler is running is passed on and never logged; at
most 32 faults are written, then one suppression line; and a caught fault always
ends in `EXCEPTION_CONTINUE_SEARCH`, never in a process that stops. Five host
tests hold the three rules and the counter.

## Downloads

Every push to the active branch publishes one rolling prerelease:
`Xbox-Pre-release-<yyyyMMdd>-<shorthash>`, with a single asset
`bbxbox-XboxSeriesXS-UWP.zip` (the appx, its certificate, and the `Dependencies/`
folder). The Microsoft.VCLibs UWPDesktop framework package in that folder must be
installed first or the app will not launch; the previous build's tag is deleted
when a new one is made, so there is one link and not a museum. It is a prerelease:
it packages the port and claims no boot.

## Verified on hardware (inherited, and what it changes here)

| Hardware fact | Source | Enforced in this tree |
|---|---|---|
| FL 11_0, SM 6.4 max, binding tier 3, 64-lane waves | KytyPS5 `docs/d3d12-backend.md` | `src/host/d3d12/bbx_caps.h`, `tests/caps_test.cpp` |
| No native 16-bit ALU; no heap indexing; no mesh shaders; no barycentrics | same | `FlagsFor()`, `ShaderTarget()`; `-enable-16bit-types` never emitted |
| `CreatePipelineLibrary` removes the device | `XBOX_CHANGES.md` | no pipeline library anywhere; `Caps::pipeline_library=false`, asserted in `Validate()` |
| Thousands of live PSOs exhaust 5,120 MiB | same | `bbx_psocache` (LRU + object cap + byte budget), `tests/psocache_test.cpp` |
| Constant-alpha blend factors fail the PSO (G4) | `d3d12-backend.md` guards | blend builder refuses, logs once |
| 32 KiB group shared limit (G15) | same | `GroupSharedFits()`, tessellation skip reason |
| Depth sampled + written needs a read-only DSV (G12) | same | replay/pipeline rule |
| Tessellator emits zero domain points | `988ceea` | `bbx_tess`: compute path or explicit skip, counters in the exit report |
| CoreWindow is 1080p; TV mode needs `HdmiDisplayInformation` + inverse matrix; clamp 3840×2160 (G8) | KytyPS5 `src/uwp/src/app.cpp` | `xbox/platform/display.{h,cpp}`, `tests/display_test.cpp` |
| Empty `WaveActiveBallot` (helper lanes) hangs pixel loops at 6.4 | `XBOX_CHANGES.md` | documented rule in `ARCHITECTURE_XBOX_D3D12.md` §6; HLSL emitter obligation |
| UWP FFmpeg with D3D12 hardware decode builds with clang-cl | `Cosmo/ext-ffmpeg-core-xbox` | `build-deps.ps1` stage (cached) |

## Verified by CI (the console job actually compiles and packages)

The `console` job on `windows-2025` is green end to end: cached dependencies
(`build-deps.ps1`), the app (`build.ps1`, Ninja + clang-cl + WindowsStore + the
Store CRT), the import audit and `makeappx`. That means, for the first time, the
following are compile-verified rather than hoped for:

* every `xbox/platform` translation unit: `main.cpp` (C++/WinRT view, activation
  factory), `storage.cpp` (WinRT picker + `*FromApp` file APIs), `dump.cpp`,
  `ux.cpp`, `launcher.cpp`, `log.cpp` (last-chance logger), `display*.cpp`,
  `guest_memory.cpp` (the arena over `VirtualAlloc2FromApp`), `memory_selftest.cpp`,
  `hud.cpp` (the overlay's quads), `d3d12_session.cpp` (device + swapchain +
  pipelines + replay behind an `IUnknown*`), `display.cpp`/`display_winrt.cpp`
  (the TV mode query and the output plan);
* the D3D12 backend translation units in `src/host/d3d12/` (`device.cpp`,
  `swapchain.cpp`, `pipeline.cpp`, `replay.cpp`, `bbx_d3d12.cpp`) and the one
  platform TU that avoids C++/WinRT (`d3d12_session.cpp`);
* the D3D12 policy translation units in `src/host/d3d12/` (`bbx_caps`,
  `bbx_budget`, `bbx_psocache`, `bbx_tess`, `bbx_stream`, `bbx_quarantine`,
  `bbx_untile`, `bbx_hud`'s model is in `xbox/platform/hud.cpp`, …);
* the vendored guest core's GCN library, LibAtrac9, monocypher and zlib;
* the package: `bbxbox.exe` + `SDL3.dll` + `libuwp.dll` (and no shader compiler at
  all: the six DXIL blobs are compiled on the runner and embedded in the exe), the
  manifest (`EntryPoint="bbxbox.App"`, activated through `bbxbox.def`, with the
  `Microsoft.VCLibs.140.00` dependency the console requires), the six generated
  logos, a `.map` and a `.pdb`.

The `.appx` is signed with the port's own committed key, `xbox/dev-signing.pfx`
(password `devmode`, subject `CN=bbxbox`, code-signing EKU, PKCS#12 in the
Windows-readable SHA1/3DES form). One key for every build is what makes an
in-place upgrade work: a different thumbprint is a different publisher to the
console, and the install then refuses the new package until the old one is
uninstalled — which deletes `LocalState`, the baked shader cache and the saves.
`XBOX_CERT_PFX_BASE64`/`XBOX_CERT_PFX_PASSWORD` override it if a fork wants its
own identity; `New-SelfSignedCertificate` survives only as a last resort for a
tree with the file deleted, and says so in the log. `bbxbox.cer`, exported from
the certificate that signed the build, and the
`Microsoft.VCLibs.x64.14.00.appx` framework package are produced next to it, so
the artifact is the three files a console wants.

The package version is the CI run number, `0.1.<run_number>.0`, written into the
packed manifest by `package.ps1 -Version` (the checked-in manifest stays at
`0.1.0.0` so a diff is never a version bump). Every run is therefore a higher
version than the last and `Add-AppxPackage` upgrades in place.

The import audit's own findings are recorded in the run's annotations: the
notices are `LoadLibraryExW` (C++/WinRT's activation fallback, never called by
the port), the desktop API imports and the `*_APP` CRT imports inside the shipped
third-party DLLs (SDL3-uwp, libuwp), which the port does not own and does not
allow in its own image, and the seven symbols listed in
`check-imports.ps1`'s `$KnownUncalledSymbols` with the owner named in each.

**The CRT is static (`/MT`), and that is a console lesson rather than a size
decision.** The first packaged build that reached a Series X was installed,
launched and left LocalState empty: the process died in the loader with
`0xC0000135` because `bbxbox.exe` imported `VCRUNTIME140_APP.dll` and
`MSVCP140_APP.dll` from the `Microsoft.VCLibs` framework package, and nothing of
the port's had run, so nothing of the port's could say so. With `/MT` the CRT is
in the image and the import table is the system's libraries plus `SDL3.dll` (and
`libuwp.dll`), both of which the package carries. `SDL3.dll` itself still needs
VCLibs - it is `/MD` + `/ZW` - so the dependency stays; but a console without
the framework now produces a *running* app that logs "SDL unavailable" instead
of an image the loader refuses.

The audit tests itself before it reads a binary: `check-imports.ps1` classifies
each module and symbol through `Resolve-Module` / `Resolve-Symbol` /
`Resolve-Provided`, and fifteen self-test cases assert what those rules must
answer — the app CRT refused for `bbxbox.exe`, allowed for a payload; `ole32`,
`user32` and `xaudio2_9` refused for the port's own image; `VirtualAlloc` and
`CreateFileMapping` still failures; the six whitelisted CRT symbols answered as
known and anything else in that list answered as a failure. A rule that quietly
stopped matching fails the run with the rule's name instead of looking like a
clean package.

The audit got stricter in the same commit, because it can now be believed:
`user32`, `gdi32`, `ole32`, `advapi32`, `xaudio2_9`, `vcruntime140(_app)` and
`msvcp140(_app)` are no longer allowed modules for `bbxbox.exe`, and a DLL-CRT
configure is refused outright. What the static CRT brings with it is its own
file layer, written against `CreateFileW` and friends; the port's own paths were
moved off it (`log.cpp` now writes `loader.log` through `hostfs`, i.e.
`CreateFile2FromApp`), and the one caller left is bbhost's `core/paced_file.cpp`
- see "known gaps" below.

### What the packaged app contains (and what keeps it so)

"Compiled" and "linked" and "booted" are three different claims, and only the
first two are evidenced. As of run `43856060763` (`7e2d757`), the app that CI
packages contains the guest runtime:

* **The cache said so.** That run's `build/xbox/CMakeCache.txt` had
  `BBX_GUEST_LINK:BOOL=ON` and `BBX_BBHOST:BOOL=ON` — the defaults of
  `xbox/CMakeLists.txt`, since nothing overrides them — so `bbxbox` was linked
  against the four archives and `BBX_GUEST_BOOT` was defined for the bridge.
* **The link said so, twice over.** A successful link is silent, but its
  failures are not: the two runs that failed while the bridge's first real
  dispatch landed reported `duplicate symbol` collisions among `host_gpu_*` and
  `undefined symbol` for `PipelineSet::CreateGuestRootSignature` and
  `host_render_worker_jobs`. Those are link-time statements about archive
  members, and they exist only if the archives are on the line.
* **The binary said so, in size.** `bbxbox.exe` is 5,218,304 B in that run
  (pdb 36,286,464 B, `.appx` 2,468,134 B), against 4,451,328–4,467,200 B in the
  four green runs from before the guest link landed: ~750 KB of guest, host
  layer and `hle`. The `.map`/`.pdb` from *that* run could not be downloaded here
  (the artifact blob URL answers `EOF`), so at that point the claim rested on the
  configure defaults, the build succeeding and the size.
* **The map says so now, per archive.** Run `43861803683` (`6797e7b`) produced
  `bbxbox.map` (4,510,484 B) and reported its own account of the link as an
  annotation: **11,948 symbols came out of `bbhost_guest`**, 2,225 out of
  `bbhost_host`, 4,951 out of `bbhost_engine`, with `load_orbis_elf` and
  `register_hle` among them and the loader's `eboot sha256` text in the exe. That
  is direct evidence, in the run, instead of an inference from a size delta — and
  it is the evidence a later artifact download cannot take away.

Two changes hold that in place, so the claim cannot quietly stop being true:

* `xbox/CMakeLists.txt` now passes `/MAP`, so the `bbxbox.map` that
  `xbox/scripts/package.ps1` already copied beside the `.appx` and the workflow
  already uploaded is actually generated. Before this, every green run warned
  `no bbxbox.map under build: a crash report from the console cannot be
  symbolised` — a real gap in first-console debugging, not a cosmetic one, and
  the warning is gone from the run now.
* The workflow's `guest link evidence` step fails the run unless the cache has
  `BBX_GUEST_LINK:BOOL=ON`, the Ninja link line names all four archives,
  `bbxbox.exe` contains the guest loader's own `eboot sha256` literal, the map
  carries `load_orbis_elf` and `register_hle` (free functions, reached from the
  bridge's `StartGuest`, so decoration cannot hide them and `/OPT:REF` cannot
  drop them), and the map attributes at least twenty symbols to `bbhost_guest`
  and one each to `bbhost_host`/`bbhost_engine` — which is the part a flag and a
  link line cannot say, since an archive nothing references sits on the line and
  contributes nothing. That last distinction is not academic: the first version
  of this check also named `hle_gnm_execute`, and the linker had legitimately
  dead-stripped it, because nothing on the boot path reaches the GCN command
  processor until the draw path exists. It emits the sizes and the per-archive
  counts as a notice so the evidence survives in the annotation even though a
  later artifact download may not. This matters because a guestless build passes
  every other check in this workflow — it compiles, it packages, it imports
  cleanly, its self-test runs — and boots nothing.
* At configure time, `-DBBX_GUEST_LINK=OFF` is now a `FATAL_ERROR` unless it is
  accompanied by `-DBBX_GUESTLESS=ON`: dropping the link is a deliberate act for
  renderer iteration, not a thing to reach by forgetting a flag.

None of this is a boot. It is the statement that the shipped binary has the
guest's code in it; §"First physical-console run" lists what the first console
run has to show before "boots" may be written down.

## Verified here (build machine)

* **500 host tests** — `./tools/build_host.sh`: format, budget, cache, quarantine, descriptors, present,
  stream, untile, precompile, barriers, dump layout, ini, launcher, chords/keyboard, overlay, spill,
  guest-memory ledger (W^X), caps, PSO cache, tessellation policy, display plan, the shader manifest,
  the GPU-progress watch (`tests/gpu_watch_test.cpp`: stall, hang, idle-is-not-silence, the present
  gate, the frame diagnostic's thresholds and its format), the phone log page's request parsing
  and escaping (`tests/wifi_log_page_test.cpp`: GET-only, traversal refused before the query is
  stripped, the routes that are served and the ones that are not, a tail that starts on a line
  boundary, markup that cannot be injected by a log line, and the `/health` liveness line
  carrying every field a freeze diagnosis reads), the 10-foot theme
  (`tests/theme_test.cpp`: every text/surface pair the UI draws is at least 4.5:1 over
  composited alpha, the launcher's body scale is a 27.5 px line box at 1080p, the safe area is
  5% per edge at 720p/1080p/4K, and the hint bar stays inside it and truncates),
  and the guest core's own invariants (SHA-256 against the NIST vectors, the NID table, the TEB slot
  arithmetic, the `fs:[0]` → `gs:[disp]` rewrite over a synthetic segment including the stack-cookie
  read it must not touch, and `HostPacedFile` committing by rename), the crash-loop guard
  (`tests/boot_guard_test.cpp`: the marker's parse/serialise round trip, garbage reading as no
  record, the two-consecutive-crashes threshold, the 20-second healthy clear, stage names that
  cannot forge a record line, and an unbound guard doing nothing), and the console's guest-memory
  map (`tests/guest_mem_test.cpp`: every window's pages walk to the slab and offset the shaders compute,
  the guard page catches the unmapped ones, the plan stays inside the slab table, and the root signature
  is 4 DWORDs with the registers the emitted shaders declare).
* **Current full precheck:** `./tools/local_precheck.sh` passes with 484 cases and zero failures,
  all 12 deterministic base/scale-200 package images, all 21 Windows-only translation units,
  Xbox readiness scorecard 14/14, and zero Xbox pre-flight audit issues.
* **Launcher/controller coverage** adds the seven-tab category/action model, active resource-cap
  persistence/reset and the existing Xbox FolderPicker flow, plus stick-camera sensitivity,
  inversion, center preservation, and range clamping on top of the 479-test sync base.
* **A stopped GPU is diagnosed, not frozen.** `src/host/d3d12/bbx_gpu_watch.{h,cpp}` decides the
  present from the fence timeline: ≤ 250 ms of silence is a normal frame, ≥ 250 ms is a stall that is
  logged and still presented, ≥ 1500 ms is a hang that latches the device lost once and refuses new
  work. `Present` is submitted with `DXGI_PRESENT_DO_NOT_WAIT`, so a full queue becomes a counted
  `DXGI_ERROR_WAS_STILL_DRAWING` skip instead of a kernel-driver wait; every fence wait is bounded at
  1.5 s and sliced at 50 ms; the frame that goes wrong writes a flushed, mirrored line naming the
  frame, its fence, its draws and PSO keys, the batch and present milliseconds, and
  `GetDeviceRemovedReason()`. See `docs/d3d12-backend.md` §5.
* **The stall line no longer prints garbage.** `host_gpu_pipeline_time_us`, `host_gpu_pipeline_work`
  and `host_gpu_texture_time_us` in `bbhost_bridge.cpp` had empty bodies over array out-parameters;
  upstream reads the arrays unconditionally, so `loader.log.txt` carried
  `texture ms: images 1609400428800000` — a stack address, not a duration. They zero the arrays now,
  and `tools/local_precheck.sh` refuses an empty body over an array out-parameter (5h).
* **The fSELF unwrapper is checked against the real dump, not only fixtures.** Eleven cases cover plain ELF,
  stored and zlib segments, blocked zlib segments, a corrupt stream, a truncated wrapper, a wrapper whose
  segments are already in place, no-inflate builds and a retail-signed SELF; each synthetic fixture zeroes the
  bytes at image coordinates, so a reading that trusts `p_offset` on the *file* fails instead of quietly copying
  zeros. `tools/local_precheck.sh` also refuses an untracked dump (`eboot.bin`, `Bb.zip`, `*.dcx`,
  `bbx_shaders.cache`) in the work tree, so the input cannot drift into git by accident.
* **The DXIL for the port's passes is compiled here, not on the console.** `dxc.exe -T vs_6_4/ps_6_4
  -O3 -WX` (no `-enable-16bit-types`, no `ResourceDescriptorHeap`) runs on the build machine via
  `xbox/scripts/dxc-run.ps1`; the blobs are embedded in `bbx_shaders_generated.h`. The package carries
  no `dxcompiler.dll`/`dxil.dll` at all, and `check-imports.ps1` no longer allows them as modules.
* **`./tools/syntax_check.sh`** — the Windows-only translation units
  (`bbx_d3d12.cpp`, `device.cpp`, `swapchain.cpp`, `pipeline.cpp`, `replay.cpp`,
  `host_gpu_d3d12.cpp`, `bbx_guest_mem.cpp`, `bbx_guest_root.cpp` and
  `xbox/platform/d3d12_session.cpp`) are type-checked on Linux against declaration-only stubs of
  `<windows.h>`, `<d3d12.h>`, `<dxgi1_6.h>` and `<wrl/client.h>` in
  `tools/stubs/win_d3d12/`. This is a type-and-signature check, not an emulator: it
  caught `DXGI_CREATE_FACTORY_FLAGS_NONE` (which does not exist), a wrong
  `GetDesc`/`GetDesc1` pair, an `int` where `D3D12_RTV_DIMENSION` was required and
  a `D3D12_ROOT_SIGNATURE_VERSION_1` the SDK does not have (its name is
  `D3D_ROOT_SIGNATURE_VERSION_1`) before CI did - and the Windows job still compiles
  the same files with clang-cl. The stub is included with `-isystem` so its own
  unused constants are not silenced, which is how an unused constant and an unused
  helper in `replay.cpp` were caught locally instead of on CI.
* `./tools/local_precheck.sh`: tests, AppContainer API rules (`*FromApp`, no
  `PAGE_EXECUTE_READWRITE`), `/STACK:8388608,65536`, no game files/build output/absolute paths tracked,
  docs/code number agreement.

## Not verified (no console, no device)

* Anything requiring a real console: package install (the `.appx` is signed with an ephemeral
  `CN=bbxbox` certificate and the VCLibs framework package is staged beside it, but neither has been
  installed on a console), Game-mode memory limit, the memory self-test's numbers, 4K/HDR output,
  rumble, the virtual keyboard, and D3D12 device creation. One package *was* installed and launched
  and died in the loader (`0xC0000135`); that is what the static CRT answers. Whether it answers it
  is a fact for the next console run, not for this file.
* `src/host/d3d12`'s replay half: `replay.cpp` and `pipeline.cpp` now exist and compile against the
  real SDK, but no `ID3D12Device` has been created on a console, no root signature has been
  serialised by a real driver, no PSO has been created by one, nothing has presented, and the GPU
  self-test has never actually dispatched — so "the replay is correct" is a compile-time claim and
  nothing more. In particular, the untile dispatch and the read-only-DSV rule (G12) are not
  exercised by anything that runs here.
* **Guest execution.** `load_orbis_elf` and the HLE are *in* the packaged app (see "What the
  packaged app contains"), and `main.cpp` calls `bbx::bridge::StartGuest`, but no guest ELF has been
  loaded at run time and no HLE entry point has executed: `CUSA03173` has never been opened by this
  port, and the ELF fixtures the tests use are synthetic. "Linked" is the claim; "boots" is the one
  the first console run has to make.

## Known gaps

Recorded, not hoped away. Each one is a call that compiles, packages and is
refused (or wrong) only on the console, and each one has an owner in the tree.

* **The static CRT's own file layer is still in the image**, and no longer has a
  caller: `log.cpp` writes `loader.log` through `hostfs`, the dump reads through
  `CreateFile2FromApp`, and `core/paced_file.cpp` — the last `std::fopen` in the
  tree — now stages a save through `hostfs` too (`Open`/`Write`/`Flush`/`Rename`
  on the console, stdio on a build machine). The six symbols that remain in
  `bbxbox.exe`'s import table are the CRT's own objects; `/OPT:REF` decides what
  of them survives, and `check-imports.ps1` names each one instead of failing the
  audit, because a *port* call to any of them is still a failure.
* **`src/host/d3d12`'s sampled-resource and graphics paths** are still the counted
  refusals described under "Not verified"; the compute dispatch is the only
  D3D12 path that runs.

## First physical-console run

The order is not negotiable, because each step's failure mode is different and
only the previous step's log tells you which one you are looking at.

1. **Install.** Sideload `bbxbox.cer` into *Trusted People* **once** (the key
   never changes, so this is not a per-build step), then
   `Microsoft.VCLibs.x64.14.00.appx`, then `bbxbox.appx` (Device Portal →
   Apps, or Dev Mode). Later builds install straight over the previous one and
   keep `LocalState`. Pass: the tile appears and the app activates — that is
   `bbxbox.App` through `bbxbox.def`, the manifest, and the framework
   dependency, nothing of the port yet.
2. **Launch with no dump.** Pass: the view and the HUD draw, the launcher says
   there is no dump, and `bbxbox_logs\loader.log` exists on a granted path
   without a `crash.log`. This is where a D3D12 device, the swapchain and the
   overlay are first exercised for real — `syntax_check.sh` type-checked them,
   no driver has created them.
3. **Point it at the dump and press start.** This is the first time guest code
   can run. Pass, in this order in `loader.log`:
   `ImageBase`/segment mapping for the unwrapped image, `relocs: N relative, …`,
   the `eboot sha256 …` line **matching the pinned digest** (`BBHOST_ANY_EBOOT`
   off, so a modded eboot is refused, not silently accepted), the thread
   creation, and the HLE's first output for the descriptor tables. The
   guest's own `main` running *and* the first frame presenting is the point at
   which "boot verified" may be written down — not before, and not for a
   partial sequence.
4. **Capture on failure, before retrying.** `bbxbox_logs\crash.log` from that
   boot, the `bbxbox.map`/`bbxbox.pdb` **from the same build**
   (`xbox/scripts/symbolicate.py` turns `module+0xRVA` into names), and the
   run's artifact, so the report is reproducible; a retry with a different
   build throws the addresses away.
5. **Deferred, and known to be deferred:** audio (LibAtrac9 is linked but no
   ATRAC9 stream has been decoded on a console), 4K/HDR output, rumble, the
   virtual keyboard, the memory self-test's numbers under the Game-mode limit,
   and every D3D12 claim past device creation.

## Rules that must not regress

1. `/STACK:8388608,65536` — never 16 MiB (1.28 GiB across 82 threads).
2. Guest addresses < 1 TiB; strict W^X; `*FromApp` APIs only.
3. No `ID3D12PipelineLibrary`; no mass PSO creation at startup.
4. Shader targets `*_6_4` on console; no 16-bit types; descriptor tables, not heap indexing.
5. Tessellated draws: compute emulation or a counted, logged skip — never a hardware HS/DS draw.
6. Swapchain ≤ 3840×2160; TV-mode size via `HdmiDisplayInformation` + inverse matrix transform.
7. `precompile_inflight.txt` before every compile; quarantine on next boot.
8. Zero game files in git; `local_precheck.sh` before every push; CI 2–4 minutes incremental.
9. No shader compiler in the package: every fixed pass is DXIL compiled at build time, and the guest's
   shaders go SPIR-V → DXIL in memory (P3). `gcn/hlsl.cpp` output is never fed to a `-T *_6_4` profile.
