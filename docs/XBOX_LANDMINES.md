# Xbox Series X|S Dev Mode (UWP) — Mandatory Pre-Flight Gates & 15 Verified Hardware Landmines

> **MANDATORY FOR ALL CONTRIBUTORS & AI AGENTS:** Read this entire checklist before writing or shipping any Xbox UWP code. Every rule below was verified on real **Xbox Series S / Series X Developer Mode** hardware.

---

## Zero-Crash v1 & First-Launch Pre-Flight Gates

### Gate A — App Startup Survival (Zero Crash Before Frame 1)
1. **Line-1 write-through boot log:** Open append-only `LocalState\<app>_boot.log` (`CreateFile2FromAppW` + `WriteFile` + `FlushFileBuffers`) on line 1 of `WinMain`/`wWinMain`, wrapped in SEH + `winrt::hresult_error`/`Platform::Exception^` + `std::exception` handlers, BEFORE SDL/D3D12/window init.
2. **Safe WinRT entry + heap allocation:** Always `winrt::make<T>()` (never stack-allocated `winrt::implements`) or `[Platform::MTAThread]` in C++/CX; heap-allocate large `App`/emulator structs (`std::make_unique`) to avoid overflowing the 1 MiB UWP main-thread stack.
3. **Present Frame 1 first:** Activate `CoreWindow` and present Frame 1 **before** any USB scan, asset loading, or shader warming (beats Xbox's ~250 ms PLM activation watchdog).
4. **Compile-time D3D12 wiring `#error`:** Add `#if defined(<UWP_MACRO>) && !defined(<D3D12_MACRO>) #error ... #endif` so D3D12 factories can never silently compile out.
5. **Startup D3D12 self-test:** Verify FL 11.0 / SM 6.4, non-null `pAdapter` passed to `D3D12MA::CreateAllocator` (with `ALLOCATOR_FLAG_NONE` fallback), and a 1-dispatch compute + fence round-trip before touching guest code.
6. **Automated CI binary/import audit:** Fail CI if any packaged `.exe`/`.dll` imports desktop `VCRUNTIME140.dll` (must be `VCRUNTIME140_APP.dll` / `/MD`), forbidden desktop DLLs, or misses required packaged DLLs (`dxil.dll`, `SDL3.dll`, VCLibs).
7. **In-place upgrade signing from Build #1:** Commit ONE stable Dev Mode test `.pfx` (preferring GitHub Secrets if set) + auto-increment `Package.appxmanifest` `Version` via `0.1.${{ github.run_number }}.0`.

### Gate B — First-Game-Launch Survival (Zero Crash Entering Guest Code)
1. **Leaf-first `CreateDirectories`:** Create leaf first; recurse to parent ONLY on `ERROR_PATH_NOT_FOUND` (never walk from drive root `Q:\Users\...`).
2. **Unit-tested central W^X helper:** Every post-seal hook, detour, relocation, or patcher goes through `VirtualProtectFromApp(PAGE_READWRITE)` → write → `FlushInstructionCache` → `VirtualProtectFromApp(PAGE_EXECUTE_READ)`. Zero `PAGE_EXECUTE_READWRITE` anywhere; verify with a host unit test + CI grep gate.
3. **Unit-tested 5,120 MiB memory clamp:** Clamp guest memory cleanly to Xbox's 5,120 MiB pool AND test BOTH `new_size < old_size` and `new_size == old_size` (equal-ceiling no-shrink) in host unit tests.
4. **Hardwired Xbox D3D12 (`SraKmd_arden`) guards:** Zero `CreateReservedResource`/`UpdateTileMappings` on buffers (use 32 MiB slabs), zero `GetCachedBlob()`, zero `CreatePipelineLibrary()`, `bSupportsLogicOp = false`, no 96-bit RGB32 textures, no constant-alpha blend factors, swapchain ≤ `3840×2160`, compute LDS ≤ 32 KiB, bounded 1.5–2s GPU fence waits.
5. **Zero I/O under mutexes & zero cross-thread GPU/copy deadlocks:** Snapshot under mutex, write/rename unlocked; present thread never runs guest copies; copy threads never wait on GPU thread.
6. **Auto-scan `D:\DevelopmentFiles` + USB** and validate folder writability before saving caches.

### Gate C — First-Try-Green GitHub Actions UWP CI Gate (Zero Wasted Runs)
*(Full 15-item catalog in `references/ci-uwp-failure-playbook.md`)*
1. Stage manifest strictly as **`AppxManifest.xml`** (strict XML order: `Identity`→`Properties`→`Dependencies`→`Resources`→`Applications`→`Capabilities`, `<rescap:Capability>` last).
2. Explicitly select **`...\x64\{makeappx,signtool}.exe`** (never blind `-Recurse`), find `dumpbin` via `vswhere`, never pass `signtool /td` without `/tr`, and never let PowerShell pipes swallow `$LASTEXITCODE`.
3. Compile `/ZW` files as **C++17** (never C++20), define **`NOMINMAX`** + **`_CRT_SECURE_NO_WARNINGS`**, build Lua 5.1 with **`-DLUA_ANSI`**, guard ImGui `ShowWindow` + SDL3 HIDAPI `LoadLibraryA`, and use HLSL **`mad()`** (not `fma()`).
4. Run Ninja with **`-k 0`** in CI (shows all compile errors in 1 run) + run local syntax/`dxc`/unit-test precheck BEFORE pushing.

---

## 15 Verified Live Xbox Series S/X Hardware Landmines

1. **C++/WinRT `CoreApplication::Run` stack fastfail:** Never pass a stack-allocated `winrt::implements` (`GameViewSource{}`) — always `winrt::make<T>()`. In C++/CX (`/ZW`), always annotate `WinMain` with `[Platform::MTAThread]`.
2. **D3D12MA v3 `pAdapter` & `SetResource(nullptr)` bugs:** `D3D12MA::CreateAllocator` requires non-null `pAdapter` (`IDXGIAdapter*`) or returns `E_INVALIDARG`. Never call `allocation->SetResource(nullptr)` when `ppvResource == nullptr`; use the two-reference pattern (`IID_PPV_ARGS(&raw)`). Fall back from `ALLOCATOR_FLAG_DEFAULT_POOLS_NOT_ZEROED` to `ALLOCATOR_FLAG_NONE`.
3. **Post-seal strict W^X write fault:** Once guest `.text` is sealed to `PAGE_EXECUTE_READ`, every post-load hook/relocation/patcher must unseal (`RW`) → write → `FlushInstructionCache` → reseal (`RX`).
4. **Xbox D3D12 driver (`umd12ddi_arden` / `SraKmd_arden`) traps:**
   - Never use `CreateReservedResource` + `UpdateTileMappings` on D3D12 buffers (use compact 32 MiB committed slabs + fence-deferred retirement; free replaced arenas).
   - Never call `ID3D12PipelineState::GetCachedBlob()` OR `CreatePipelineLibrary()` (both cause device removed).
   - Never create 96-bit RGB32 textures (widen to 128-bit), constant-alpha blend factors (`E_INVALIDARG`), swapchains > `3840×2160`, `bSupportsLogicOp = true`, or compute LDS > 32 KiB.
   - CPU-write small BC texture array layers (GPU copy bug); avoid D3D12 predication.
   - 64-lane waves & SM 6.4 helper lanes: mask 32-lane programs to their half-wave; exclude helper lanes from `S_WQM` `EXEC` words or waterfall loops hang the GPU.
   - Never wait `INFINITE` on GPU fences (1.5–2s timeout, check `GetDeviceRemovedReason()`, halt guest GPU on hang). Never treat `UINT64_MAX` as completed retirement.
   - `DXGI_ERROR_WAS_STILL_DRAWING` from `Present(1, DXGI_PRESENT_DO_NOT_WAIT)` is normal vsync pacing — never log as `gpu hung` or spam logs.
5. **No disk I/O under mutexes & no cross-thread GPU/copy deadlocks:** Snapshot under mutex, release, then write/rename. Present thread never runs guest copies; copy threads never wait on GPU thread.
6. **AppContainer `CreateDirectories` ancestor-walk trap:** Create leaf first; recurse to parent only on `ERROR_PATH_NOT_FOUND`.
7. **1 MiB UWP main-thread stack & zero-log silent boot death:** Heap-allocate large structs; open flushed `LocalState\<app>_boot.log` on line 1 with SEH + WinRT + C++ exception capture.
8. **`clang-cl` + Store CMake traps:** Never put UWP compile definitions only inside `elseif(MSVC)` (`clang-cl` enters `if(Clang)` first). Never pass `/experimental:c11atomics` to `clang-cl`. UCRT lacks POSIX 2-arg `mkdir` and `ftruncate`. Verify `VCRUNTIME140_APP.dll`.
9. **In-place MSIX/APPX upgrades (never wipe `LocalState`):** Auto-increment `Package.appxmanifest` `Version` (`0.1.${{ github.run_number }}.0`). Never regenerate a random `New-SelfSignedCertificate` per CI run; prefer GitHub Secrets, falling back to ONE committed Dev Mode test `.pfx` (OpenSSL PKCS#12 `-certpbe PBE-SHA1-3DES -keypbe PBE-SHA1-3DES -macalg sha1`, Code Signing EKU `1.3.6.1.5.5.7.3.3`).
10. **Branch hygiene:** Always fast-forward from the latest verified `arena/*` branch — never branch from stale `main`.
11. **Pre-clamped memory maps:** Guard shrink logic with `if (new_size < old_size)` and `it != map.end()` so equal-size console ceilings never assert.
12. **Compile-time D3D12 factory wiring guard:** `#if defined(<UWP_MACRO>) && !defined(<D3D12_MACRO>) #error ... #endif`.
13. **Xbox threading & audio timing:** Pin GPU thread to its own core (SMT sibling idle), guest threads at normal priority, GPU/interrupt threads above normal. For guest sleeps ≥ 2 OS ticks, sleep 1 tick early then yield. Queue Windows APC signals to a dispatcher thread instead of spawning threads in APC.
14. **Precompile ordering & ubershader caps:** Build largest pipelines first (and on idle GPU core) before gameplay; cap ubershader texgen/dual-src/early-depth permutations on Xbox.
15. **ATRAC9 & storage hygiene:** Pad split ATRAC9 decode buffers with 16 spare bytes; retry transient USB save writes for up to 2s; auto-discover `D:\DevelopmentFiles` in addition to USB.
16. **NEVER enable `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` / `DXGI_PRESENT_ALLOW_TEARING` on Xbox UWP `CoreWindow` swapchains (`P.T.Xbox` live Series S):** Toggling VSync OFF with tearing triggers instant `0x887A0005` → `0x887A0007` (`DXGI_ERROR_DEVICE_RESET`) on `SraKmd_arden`. Always return `false` from `TearingSupported()` on UWP and toggle VSync solely via `Present(sync_interval, 0)` (`1` vs `0`) without destroying/recreating the swapchain.
17. **SDL3 WASAPI deadlocks indefinitely on Xbox UWP — use native XAudio2 2.9 (`P.T.Xbox` live Series S):** `WASAPI_ProxyToManagementThread` waits unbounded on `task_complete_sem` even if inner activation waits are bounded. Always route Xbox UWP audio through native **XAudio2 2.9** (`xaudio2.lib`, opens in ~43 ms).
18. **Whole-console Xbox Series S lockup from uncapped guest threads, `cp-backlog`, & self-blocking watchdogs (`BloodborneXbox` live Series S):** Never expose 100% of logical cores to guest thread pools (`sched_getaffinity` / `SetThreadAffinityMask`). Reserve **2 OS/UI/Watchdog cores** (`Core 0` for `TIME_CRITICAL` lock-free watchdog + separate dead-man switch, `Core 1` for UI/Present), clamp guest threads to `<= 4` cores on Series S, cap `cp-backlog <= 2`, and NEVER call blocking USB `FlushFileBuffers` inside the watchdog thread itself (skip USB mirror during emergency exit).
19. **WinRT `FolderPicker` is unreliable on Xbox Dev Mode — use a built-in 10-foot USB Folder Browser:** Enumerate `E:\`, `D:\`, and `LocalState` directly with `FindFirstFileExFromAppW` / `CreateFile2FromAppW`, accept **ANY custom folder** chosen by the user (never enforce a rigid hardcoded directory name), and persist the selected path atomically in `LocalState`.
20. **Device Portal 0-byte / locked log downloads (`DemonSoulsXbox` live Series S):** Always open boot/runtime logs with `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE` and flush per line so Device Portal can download them cleanly while the app is still running.
21. **`boost::icl::interval_set::size()` is byte cardinality, NOT interval count (`GR2TOXBOX` live Series S):** Calling `.size()` on a 2 GiB guest region returns `2,147,483,648` and triggers a 14 TB `std::bad_alloc`! Always use `.iterative_size()` or `separate_interval_set` / fixed arrays.
22. **DRED returns EMPTY (`0 command lists`) on `SraKmd_arden` AND adds 2–5% overhead (`jadyx` live Series X|S):** Keep DRED **OFF** by default (`dred=0`, opt-in only) and maintain your own lightweight 128-entry CPU submit ring (fence, PSO/shader hashes, ops) to diagnose `0x887A0006` (`DXGI_ERROR_DEVICE_HUNG`).
23. **Destroying D3D12 `Scheduler`/`Renderer` after `0x887A0006` crashes inside `umd12ddi_arden.dll+0x30363` (`jadyx` live Series X|S):** After a GPU hang or `DEVICE_REMOVED`, NEVER run normal D3D12 allocator/command-list destructors — flush logs and `TerminateProcess` cleanly! Also NEVER treat `GetCompletedValue() == UINT64_MAX` as completed retirement.
24. **`CreateCommittedResource` hitches (`438.7 ms` → `12.4 ms`, 35× faster with Placed Texture Pools) (`jadyx`):** Every `CreateCommittedResource` creates an implicit heap + residency. Use `CreatePlacedResource` inside 64 MiB DEFAULT pools (separating Normal vs RT/DS for Resource Heap Tier 1), collect retired ranges BEFORE growing new heaps, and allocate compact aligned heaps under `>4,600 MiB` memory pressure.
25. **Lazy RTV/DSV & special SRV creation (`-96.2%` CPU view hitch) (`jadyx`):** Only create RTV/DSV for attachment views (not shader-only views), and lazily materialize 3D-as-2D-array SRVs on first shader use (`68.3 ms` → `2.6 ms` for 724 views).
26. **Xbox D3D12 Sampler, InputLayout, & Command-List Reset traps (`jadyx` live Series X|S):**
    - Samplers MUST enforce `MaxLOD >= MinLOD` on Xbox Series.
    - Unaligned `RGBA8_UNORM` vertex attributes (e.g. offset 14) fail `CreateInputLayout` — split into two `RG8_UNORM` elements (offsets 14 & 16) without repacking buffers.
    - Graphics & Compute share `SetPipelineState` on a command list; centralize PSO tracking and clear BOTH PSO cache and `SetDescriptorHeaps` after every `CommandList->Reset()`.
27. **Mesa `spirv_to_dxil` NULL-deref (`spirv_to_dxil+0x403d`) & OOM NULL-deref (`util/ralloc.c`) (`jadyx`):** Mesa unconditionally dereferences `debug_options` and `logger` (always pass zero-initialized structs, NEVER `nullptr`), and under `<100 MiB` RAM headroom (`5045/5120 MiB`) `ralloc` returns `NULL` inside `CompilePipeline` — reclaim retired heaps BEFORE shader compilation!
28. **Pressing `B` on Xbox controller closes the entire UWP app unless `BackRequested` is handled (`TTT2-UWP`):** On Xbox UWP, `B` fires `SystemNavigationManager::BackRequested` and terminates the app if unhandled. Always register `SystemNavigationManager::GetForCurrentView().BackRequested([](auto&&, auto&& a){ a.Handled(true); })` on startup!
29. **`GetFinalPathNameByHandle()` returns empty string on Xbox UWP & AppContainer cannot inspect junctions above `LocalState` (`TTT2-UWP`):** Skip reparse-point/attribute checks on ancestor directories above `LOCALAPPDATA` (`Q:\Users\...`), and never rely on `GetFinalPathNameByHandle()` on Xbox.
30. **4 background shader warm-up workers starve gameplay on Xbox Dev Mode (`TTT2-UWP`):** Dev Mode exposes 4 physical cores / 8 threads; 4 warm-up workers drop games to 30 FPS even when frames are ready. During active gameplay, cap background shader/asset warm-up to **1 thread at `THREAD_PRIORITY_IDLE`**.
31. **`LocalState` (`Q:`) has limited free space — store large multi-hundred-MB caches on USB (`E:`) (`rpcs3-xbox`):** Put heavy shader/recompiled-code caches on the drive with the most free space (typically the user's USB drive `E:\`) with graceful fallback to `LocalState`.
32. **5 GB Memory-Pressure Survival Pattern (`Cemu-UWP`):** Under memory pressure: (a) evict cold textures, (b) split large uploads & submit early, (c) retry failed texture allocations after evicting cold textures, (d) throttle concurrent pipeline compiles near the limit, and (e) call `HeapCompact()` on the process heap.
33. **Reinstalls can reset App Mode (1 GB) vs Game Mode (5 GB) — enable global Dev Home toggle (`Tiramisu` / `rpcs3-xbox`):** Instruct users to turn ON `Settings → Dev Home → "Treat UWP apps as games by default"` once so reinstalled packages never silently revert to the 1 GB App Mode cap!
34. **Zero-VCLibs Static CRT Option (`TTT2-UWP`) & Native Xbox On-Screen Keyboard (`CoreTextEditContext` + `InputPane`):** Linking with static CRT (`/MT` + `/NODEFAULTLIB` + `WindowsApp.lib`) eliminates the `Microsoft.VCLibs.x64.14.00.appx` activation dependency completely; for text entry, use `CoreTextEditContext` + `InputPane` with an in-app controller keyboard fallback.
35. **`CoreWindow` ALWAYS lies `1920×1080` at 4K & 200% default UWP scaling breaks input (`PPSSPP`, `microsoft-ui-xaml#9231`):** Call `ApplicationViewScaling::TrySetDisableLayoutScaling(true)` on Xbox (`Windows.Xbox`) and query `HdmiDisplayInformation::GetCurrentDisplayMode()` for true 4K output resolution.
36. **`WebView2` on Xbox UWP NEVER receives Gamepad API input (`WebView2Feedback#4366`, `Cartridge`):** Any WebView2-based UWP shell must poll `Windows.Gaming.Input.Gamepad` natively in C++ and forward state to JS at 60 Hz.
37. **Fastmem section aliasing double-counts against Xbox's 5,120 MiB commit limit (`jadyx` live Series X|S):** Full 4 GiB section-aliased fastmem hits `ERROR_NOT_ENOUGH_MEMORY` above ~0.5 GiB DRAM on Series; prefer private demand-commit or clean page-table JIT on Xbox UWP.
38. **Every tiny `CreateCommittedResource` wastes at least 64 KiB (`jadyx`):** Never allocate thousands of 256 B – 4 KiB buffers/textures as committed resources on Xbox D3D12 — sub-allocate from shared pools/rings or `CreatePlacedResource`.
39. **Crash-handler re-entrancy & RSP stack-bounds guard (`Cemu-UWP` / `Eden-UWP`):** Guard SEH/VEH crash loggers with an atomic re-entrancy flag and ONLY scan the stack when `RSP` lies within the thread's TEB stack bounds (prevents recursive crash-in-crash that wipes the log).
40. **Clamp shader precompiler threads to `<= 2` on Xbox (`Dolphin` `XboxUberShaderWorkarounds.cpp`):** Never spawn `hardware_concurrency()` shader compiler threads on Xbox UWP — clamping `MAX_COMPILER_THREADS = 2` prevents overwhelming `SraKmd_arden`.
41. **Call `IDXGIDevice3::Trim()` AND `IXAudio2::StopEngine()` on `Suspending` (`Resuming` -> `StartEngine()`):** Failing to `Trim()` before completing the PLM `Suspending` deferral causes Xbox OS to terminate the app instead of suspending cleanly; stopping/restarting XAudio2 prevents post-Guide audio glitches/hangs.
42. **`R11G11B10_FLOAT` HDR target `NaN`/`Inf` bloom corruption (`jadyx`):** Unsanitized `NaN`/`Inf` outputs written to `R11G11B10_FLOAT` HDR targets spread black/white boxes across the entire screen during post-processing — clamp/sanitize shader outputs (`isfinite`).
43. **D3D12 has zero native `ASTC` support — decode on GPU compute to `BC3` (`jadyx`):** CPU-decoding ASTC to `RGBA8` causes huge frame hitches and 4× VRAM bloat under Xbox's 5,120 MiB ceiling; transcode ASTC on GPU compute straight to `BC3`.
44. **Never bundle >4 GB inside MSIX (`osslsigncode` limit) & NEVER auto-rescan USB on a 30s timer (`Tiramisu`):** `osslsigncode` fails above 4 GB (keep game dumps on USB/`LocalState`), and background 30s USB rescans freeze the launcher — rescan ONLY on startup or explicit `[X] Rescan`.
45. **Use `LoadPackagedLibrary(L"...", 0)` for bundled DLLs (`dxil.dll`, `spirv_to_dxil.dll`, `vulkan_dzn.dll`):** Standard desktop `LoadLibraryEx` search paths fail inside Xbox AppContainer; `LoadPackagedLibrary` loads package-root DLLs reliably and passes UWP import audits.
46. **In-App Canary Heap Guard (`rpcs3-xbox` `uwp_heap_guard.cpp`):** Since Xbox Dev Mode has no Page Heap or reliable debugger, test builds can wrap `operator new/delete` with a 48-byte magic header + 16-byte `0xA5` tail canary to catch heap corruption at the exact culprit's `delete` and write exe-relative stack offsets to `LocalState/heap_guard.log`.
47. **Live D3D12 Object & UMA Memory Accountant (`rpcs3-xbox` `uwp_d3d12_watch.cpp`):** Because Xbox D3D12 allocations share the 5 GB UMA pool and appear only as anonymous private memory in `VirtualQuery`, instrumenting D3D12 resource/heap/PSO/descriptor/command-allocator creation gives instant leak & VRAM visibility inside the Debug Menu without PIX.
48. **`GetModuleHandle` is forbidden in UWP — walk `PEB->Ldr->InMemoryOrderModuleList` (`rpcs3-xbox` `uwp_lazyresolve.c`):** For optional runtime lookups of already-loaded DLLs (with `kernelbase.dll` fallback), walking the PEB loader list avoids forbidden desktop imports.
49. **Zero-PC On-Console GitHub Updater + Phone QR LAN Handoff (`Tiramisu`):** Apps can check GitHub Releases directly on Xbox, download the new `.msix` + `.cer` to `LocalState\update\`, and display a QR code to `http://<xbox-ip>:<port>/update` so phone-only users grab and sideload via Device Portal in seconds.
50. **sRGB RTV View on `R8G8B8A8_UNORM` `CoreWindow` Backbuffers + `ResizeTarget(0, 0)` Guard (`Tiramisu`):** Flip-model `CoreWindow` swapchains require `UNORM` buffer format, so create a `DXGI_FORMAT_R8G8B8A8_UNORM_SRGB` RTV view when blitting linear-to-sRGB to prevent washed-out gamma; also ignore `ResizeTarget(0, 0)` so zero-sized calls never collapse the viewport.
51. **Mesa 26.2.5 Dozen (`vulkan_dzn.dll`) Xbox GPU Patch Checklist (`nirally/Vitox`):** Porting Vulkan engines via Mesa Dozen onto `SraKmd_arden` requires explicit handling for four Xbox GPU quirks: 16-bit shader precision, aligned vertex inputs (repack unaligned vertex streams before D3D12 IA), depth-surface handling, and PSO compatibility.
52. **Offline Stateful D3D12 COM Mock + Automated Log-Signature Triage (`xanstomper/Tiramisu`):** Running a lightweight stateful COM mock on Linux catches D3D12 recording/state bugs in seconds without console access, and matching known crash/stall signatures automatically speeds up phone-to-Xbox log triage.
53. **Edge-Triggered Controller Debounce on Screen Transitions (`skitzellez/xemu-uwp` `ea117ae`):** Pressing `A` to open a dialog/browser will immediately confirm/close the newly opened screen on Frame 1 unless UI navigation uses strict rising-edge detection (`now && !prev`) and clears latched buttons on every screen transition.
54. **Non-Overlapping HUD Zones (`nirally/Vitox`):** Pin save/trophy/status notifications to top-left while keeping FPS/RAM/CPU telemetry in top-right so notifications never cover performance stats.
55. **Explicit HLE Import / NID Gating (`nirally/Vitox`):** Never silently ignore unimplemented guest console imports (PS3/PS4/Vita NIDs) — route through an explicit dispatch table that logs the exact missing symbol and fails cleanly instead of causing silent downstream memory corruption.







