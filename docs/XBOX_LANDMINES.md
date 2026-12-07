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
