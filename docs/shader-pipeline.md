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
`ChooseDxcOptimizationLevel` to select **-O1 or -O0**, not the old -O3 setting
that hung on complex shaders. Separate compiler instances alone are not a
substitute for this serialization. Preserve off-UI-thread baking/launching so
CoreWindow activates without waiting for shader work.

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
