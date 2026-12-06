# Native Direct3D 12 backend — implementation and constraints

Updated 2026-12-06. This describes the checked-in backend, not the earlier desktop-D3D12
design. Compilation, host-model tests, and Xbox gameplay acceptance are separate gates.
See `PORT_STATUS.md` for verification and remaining work.

## Device, queues and presentation

* `src/host/d3d12/device.cpp` creates the device at **D3D_FEATURE_LEVEL_11_0** and
  checks `XboxSeriesCaps()` (`bbx_caps.h`). The console shader target is **6_4**;
  do not increase it based on a desktop adapter's capabilities.
* One direct queue carries graphics, compute and copies. `ExecuteAndSignal` serializes
  submission and signaling; `WaitFor` uses bounded waits and dedicated waiter events.
  `Device::kFrameCount` is three. There is no separate high-priority compute queue.
* `bbx_fence.h` rejects device-removal sentinel values and requires actual
  completion after a successful wait. Compute/graphics ring wraps and target
  descriptor reuse propagate retirement failures instead of overwriting live
  data. A wait timeout is not successful resource retirement.
* `swapchain.cpp` uses `CreateSwapChainForCoreWindow`, flip-discard, and the inverse
  `SetMatrixTransform` for the CoreWindow scaling. CoreWindow size is not proof of
  the HDMI output mode; `xbox/platform/display.cpp` handles the display policy.
* `xbox/platform/d3d12_session.cpp` connects the guest hooks, replay, compute and
  graphics executors. Preserve its `gpu_mutex`, `gpu_mutex_owner` and `present_phase`
  diagnostics when changing submission or allocation.

## Memory and the 5,120 MiB ceiling

Xbox is UMA: CPU memory and D3D12 backing share the same application ceiling.
D3D12 has no Vulkan-style external host-pointer import in this port. A DEFAULT
buffer twin is additional memory, not a free view of the CPU guest arena.

`bbx_guest_mem.{h,cpp}` implements the space-3 memory walk:

* L1: 4,096 region entries; L2: one `(slab, offset)` pair per 64 KiB page.
* Slab 0 is a separate 64 KiB guard. Data slabs 1–248 each commit 32 MiB on demand. Uncreated descriptors initially name the guard.
* The CPU page-table builder rejects wrapped ranges, addresses beyond table
  coverage, overflowing physical offsets and invalid linear page indices before
  changing the table. Guest windows remain below 1 TiB; the table's larger
  representable range does not change the UWP VM contract.
* A touched data slab uses a **32 MiB committed buffer**, with unchanged 7.75 GiB
  maximum mapping coverage. The production allocation seam has deterministic
  sparse-touch, driver-OOM and budget-refusal tests. It is not a live-data pager.
* `CreateAccountedBuffer` charges D3D12's `GetResourceAllocationInfo` footprint
  before resource creation and rolls it back on failure. Data slabs retain the
  existing `kGuest` owner; page table, guard, upload/readback and copy scratch
  use `kHeaps`. These are allocator counters, not measured AppMemoryUsage.
* `BudgetAccount` tracks this instance's charges independently of other users.
  `FenceRetirement` retains resources and charges through actual completion.
  Eight immutable descriptor-table versions protect recorded and submitted lists;
  their publication and teardown contracts are detailed in `memory-budget.md` §10.
  Device removal/failed waits cannot reclaim resources or descriptor regions.

**Forbidden:** reserved buffers and buffer tile mapping. Xbox's
`umd12ddi_arden` asserts in that path; the dormant tile allocator and its queue
wrapper have been removed. `tools/check_console_memory.py` rejects reserved-resource,
tile-mapping and PSO cached-blob APIs in production sources. Compact placed-resource
pools must preserve contents, bounds and fence/descriptor lifetimes; replacing a
256 MiB committed buffer with a 256 MiB placed buffer alone saves no backing memory.

## Descriptors, shaders and pipelines

* Guest root signatures use version 1.0 with explicit register spaces and descriptor
  tables (`bbx_guest_root.*`, `pipeline.cpp`). Stage params are a root CBV at
  `b0, space1`; stage resources are in space 1; the memory table is in space 3.
  A params-ring slot is 768 bytes: unchanged 512-byte StageParams plus sixteen
  16-byte virtual-buffer headers. Buffer SRVs carry these headers, while all
  actual buffer loads/stores/atomics use the shared compact space3 mapping.
  The unused 16 MiB buffer snapshot allocation is no longer created.
* Vertex and pixel bindings have separate visibility/tables. Samplers have their own
  heap and tables. `ResourceDescriptorHeap` and directly-indexed root flags are not
  console paths.
* `guest_compute.cpp` and `guest_graphics.cpp` consume baked DXIL and create PSOs.
  Fixed replay shaders are compiled during the Windows build. See
  `shader-pipeline.md` for the guest bake and feature gates.
* **Never call `ID3D12PipelineState::GetCachedBlob()` or use a pipeline library.**
  Store validated DXIL, rebuild PSOs, and preserve precompile breadcrumb/quarantine
  safeguards instead of serializing driver PSO blobs.

## Barriers and untiling

Use legacy `ResourceBarrier` transitions and UAV barriers. Enhanced barriers and
Agility SDK interfaces are not console alternatives. `bbx_barriers.*` models the
state rules; `bbx_untile.*`, replay shaders, and `replay.cpp` implement the untiling
path. Host tests cover format/address calculations and barrier policy; they do
not prove Xbox texture output or absence of an untile/replay race.

## Verification gates

1. `tools/local_precheck.sh`: host tests, platform rules, console API guard and
   SDK-stub syntax checks of the Windows-only units.
2. `ci` host job: signed DXC prebake self-test.
3. `ci` console job: actual Windows SDK/clang-cl UWP build, guest-link/map evidence,
   symbol checks, import audit and package generation.
4. Physical Series S **and** Series X: boot, streaming/travel, memory and frame-time
   telemetry, audio/input checks, and matched visual captures. CI cannot supply
   this last gate or certify that Central Yharnam fits under the ceiling.
