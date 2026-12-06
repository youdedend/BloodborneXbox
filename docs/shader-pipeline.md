# Shader pipeline: GCN → lifted IR → DXIL SM 6.4

Updated 2026-12-06. Earlier versions of this document proposed SM 6.6 direct
heap indexing, native 16-bit arithmetic and an automatic SPIRV-Cross fallback.
Those are **not** the Xbox implementation or its acceptance criteria.

## Sources and translation

The host bake (`tools/bbx_bake_cache.cpp`) and first-boot console bake
(`xbox/platform/shader_baker.cpp`) enumerate `.shaderbnd.dcx` containers and the
shaders embedded in the user's own `eboot.bin`. `bbx_self` unwraps supported
fSELF input before shader scanning. No game files belong in this repository.

The translator and lifter come from the pinned `droogie/bbhost` source
(`UPSTREAM.md`, `upstream/bbhost/src/gcn/`). The Xbox HLSL printer mode is
`dxil_sm64` in `gcn/hlsl.cpp`. It lowers the lifted representation to explicit
D3D register/space bindings and the console memory walk. Vulkan-only attributes
are not passed unchanged to a DXIL compile. `bbx_shader_cache.*` and
`bbx_guest_root.*` define the binding contract consumed by compute/graphics.

* Supported guest bake profiles are `vs_6_4`, `ps_6_4`, `cs_6_4`.
* `StageParams` uses `b0, space1`; stage resources use space 1, with separate
  sampler tables and stage visibility. Guest pointer accesses use the page table
  and slab UAVs in space 3 (`bbx_guest_mem.h`).
* No `ResourceDescriptorHeap`, SM 6.6 target, native 16-bit ALU, or unsupported
  shader stage is silently enabled. Feature gates reject unsuitable output.
* Preserve the printer's precise arithmetic and integer/bit-operation semantics.
  The printer, interface and feature-gate tests are not a pixel-equivalence proof.
* Translation refusals and unsupported stages are explicit failures/reports, not
  evidence that every shader has a working fallback. Visual coverage is still
  an acceptance item.

## DXC and signing

There are three compilation environments; do not conflate them:

| Environment | Entry point | Compiler lifetime |
|---|---|---|
| Fixed replay shaders | `xbox/CMakeLists.txt`, `xbox/scripts/dxc-run.ps1` | Build-time compiler; DXIL embedded in the app |
| PC/offline guest bake | `tools/bbx_bake_cache.cpp` | Host compiler + signer; CI pins DXC 1.10 in `tools/ci_fetch_dxc110.py` |
| First-boot console guest bake | `PackagedDxcCompiler` in `xbox/platform/shader_baker.cpp` | Packaged `dxil.dll` then `dxcompiler.dll` loaded with `LoadPackagedLibrary`, unloaded before guest boot |

`xbox/scripts/package.ps1` stages the compiler DLLs for the first-boot bake.
They are not loaded from an arbitrary path or via desktop `LoadLibrary`.
Loading/working on the Xbox must be distinguished from passing import checks.

Console compilation serializes the DXC/DXIL calls with `dxc_mu_`; GCN analysis
and compression can still use bounded workers. It uses `-HV 2021` and
`ChooseDxcOptimizationLevel` to select **-O1 or -Od**, not the old -O3 setting
that hung on complex shaders. Separate compiler instances alone are not a
substitute for this serialization. Preserve off-UI-thread baking/launching so
CoreWindow activates without waiting for shader work.

### Stalled console bake recovery

* Cloth/Velo_Skin shader names (case-insensitive), HLSL >=24 KiB, >=600 lines,
  >=6 loops or >=80 selections use `-Od`; remaining shaders use at most `-O1`.
  Interrupted-pass recovery uses one translation worker and `-Od` throughout.
* The HLSL printer already emits `[loop]`; console selections now also carry
  `[branch]`. Vulkan branch spelling remains unchanged. These are optimization
  controls, not proof that a mandatory compiler pass cannot stall.
* DXC/signing remain serialized, with a fresh compiler COM instance per call.
  Mutex waiters check cancellation every 20 ms and are excluded from durable
  crash breadcrumbs, so they are not mistaken for the native-call owner.
* A separate coordinator wakes every 250 ms (also with one worker), publishes
  current stage/age and saves completed output every 100 processed/signed
  shaders or 10 seconds when dirty. B requests an immediate coordinator save;
  it does not join a compiler on the UI thread. File I/O remains off the UI.
* Every 10 seconds in a stage, logs report worker, stage, bundle/entry, key,
  GCN word count and HLSL bytes. At 120 seconds in native DXC/signing, the
  watchdog persists the owner's quarantine, requests pause, saves completed
  output and shows a restart-required status. Waiting workers are not blamed.
* **A permanently stuck in-process DXC call cannot safely be aborted.** Do not
  detach it, terminate its thread, unload its DLLs, or start another compiler
  over potentially corrupted global state. The title must be stopped/restarted
  if that call never returns; next launch skips the quarantined key and resumes
  the checkpoint. B preserves completed work but cannot promise native-call
  termination. Checkpoint/quarantine write failures are logged, not reported as
  successful saves. Partial/quarantined coverage is not rendering acceptance.

The console reports packaged DXC 1.9; Linux signed CI uses pinned DXC 1.10.
The Windows CI job also compiles the emitted synthetic HLSL using the same
DXC 1.9 distribution staged into the UWP package (`vs_6_4 -Od -WX`), with a
120-second process timeout, nonzero digest and SFI0=0 checks. This tests the
Windows DLLs on a runner, **not** execution inside Xbox AppContainer.
The synthetic `vs_cloth_cfg.vpo` covers runtime branches, a loop and accumulated
position arithmetic through container decode/translate/lift/HLSL/signing, with
an external CI timeout. It is **not** the user's exact Bloodborne shader and
cannot substitute for repeating the affected Series S bake on hardware.

The compiler output must be signed DXIL. The console bake checks the container
and uses the packaged signer's validator when necessary, then applies the
console feature gate before admitting a blob. The host `--check-compiler` and
`--self-test` exercise the host compiler/signing path in CI. They do not test
the packaged DLLs executing inside an Xbox AppContainer.

## Caches and prewarming

`bbx_shader_cache.*`, `bbx_shader_bake.*`, `bbx_cache.*`, `bbx_precompile.*` and
`bbx_quarantine.*` implement cache identity, blob integrity, checkpoints and
failure tracking. Cache reuse must honor the translator/backend/compiler
identity and binding layout, not just the guest shader hash. Do not retain
both the graphics and compute copies of the same large shader cache.

Keep `precompile_inflight.txt` and quarantine handling (`docs/precompile-cache.md`)
intact. Runtime PSOs are rebuilt from DXIL; **never request a PSO cached blob or
pipeline library** on Xbox. Prewarming must remain bounded, cancelable, and
separate from UI activation. A warm cache reduces compilation work; it is not
proof of smooth frame pacing under streaming pressure.

## Verification and outstanding acceptance

* `tests/shaders_test.cpp` and `tests/shader_bake_test.cpp` cover printer lowering,
  shader-feature gates, cache/bake policy and integrity.
* The host CI job builds the real bake and checks signed vertex/pixel/compute
  output. The Windows job compiles fixed replay shaders and the UWP executors.
* Matched Xbox/PC GX and YEBIS captures, texture format/untiling checks and
  gameplay frame-time traces remain required. Unsupported shaders, rendering
  errors or device removals must be diagnosed by program hash and exact upstream
  source; neither compilation nor a signed blob proves visual parity.

## Compact-buffer ABI revision (2026-12-06)

The console printer preserves the upstream translation/lift's buffer, stride,
format and EXEC decisions. It lowers bound space1 buffer accesses through a
16-byte SRV header (two-dword guest base and dword bound), then the existing
SM 6.4 space3 walk into 249 UAV slots (one guard and 248 possible 32 MiB data
resources). This applies to loads, stores and atomic adds, in both lifted and
reference modules; it does not enable 64-bit shader integers or direct heap
indexing. Null/OOB header accesses read zero and drop stores/atomics. Vulkan
printer output is unchanged. No contiguous space1 view is required for a V#
spanning compact resources. Runtime index/indirect staging uses slab run lists.

`kConsoleHlslEmitter` and `kConsoleRootSignature` changed together, so old
256 MiB caches/path tables cannot be reused with this ABI. Signed CI now adds
bound-buffer compute and pixel containers to the original four self-tests.
The portable printer regression covers load/store/atomic lowering and the
`tools/test_compact_memory.sh --sanitize` subset runs the same printer under
ASan/UBSan. Signed compilation is still build evidence, not Xbox visual parity.
