# Reference engine A/B — "is it my app or my way of running it?"

**Question (user, 2026-12-10):** BloodborneXbox (static recomp + hand-rolled D3D12) freezes the
whole console mid-load; the user's other port of the same game
([`youdedend/Test-project`](https://github.com/youdedend/Test-project), native `sysv_abi` ELF
execution + shadPS4 Vulkan renderer + Mesa Dozen) reaches live gameplay on the same Series S.
Goal: make *this* app use *that* technique, as a controlled test of whether the freeze belongs to
this app's engine/approach ("my way of running it") or to the app around it ("my app").

**Control already observed:** reference technique on this console = playable
(`handoff.md` §2: Central Yharnam 25.8 FPS, `presents=1885`, `corrupt=0`; 10 hardware tests;
latest signed release `xbox-alpha-1.0.26315.0020`).

## What is pinned here

| Item | Value |
|---|---|
| Submodule | `vendor/bbport` → `youdedend/Test-project` @ `e2b1f07` = tag `xbox-alpha-1.0.26315.0020` (2026-11-11, **+103 commits past `main`** — their hardware-tested release line; re-pinned from `36e388d` after M3) |
| Technique | native `clang-cl` `sysv_abi` execution of the PS4 ELF (`src/`, 25 files: `probe.c` + `runtime*.c` HLE) + shadPS4 Liverpool Vulkan renderer (`gpu/shadps4`, 396 files / 5.3 MB) translated to D3D12 by packaged Mesa Dozen (`vulkan_dzn.dll`) + native D3D12 CoreWindow flip present (`xbox/graphics`) |
| Their shell | `xbox/` (62 files) — AppxManifest, launcher, `prepare_game.cpp` (in-app dump prepare → `LocalState\Prepared\boot-linked.bin`), guest memory/swap `.inc`, audio/input |
| Shared ancestry | both shells descend from one Xbox-port skeleton: `guest_memory.inc`, `guest_swap.inc`, `sfo_version.h`, `overlay_index.h`, `dump_panel.h`, `ini_file.h` exist in both (content has diverged) |
| Their own deps | `git submodule update --init --recursive` inside `vendor/bbport` (imgui, fsr-vulkan, LibAtrac9, magic_enum, miniz, xbyak); build-time deps via `vendor/bbport/xbox/scripts/fetch-deps.py` + `build-deps.ps1`; Dozen/DXC recipes in `vendor/bbport/.github/workflows/xbox.yml` |
| License | see `vendor/bbport/LICENSE` (upstream `Supermedo/bloodborne_pc` lineage) |

## Experiment design (each milestone isolates one variable)

- **M1 — pinned technique (done 2026-12-10):** `vendor/bbport` submodule. The code is in-tree
  and buildable; nothing about `bbxbox` changed.
- **M2 — reference build from this repo:** adapt their `xbox.yml` into
  `.github/workflows/reference-engine.yml` (paths prefixed `vendor/bbport/`, Dozen + DXC + package
  jobs, **artifact upload only — no releases**). Output: the reference technique's `.appx` built
  from *this* repository's CI.
- **M3 — on-console A/B (the user's test):** deploy the M2 appx next to `bbxbox` on the same
  console, same dump, same deployment method.
  - Reference runs, `bbxbox` freezes → the **engine/approach** (static recomp + our D3D12 path)
    is implicated; console, dump and deployment are exonerated.
  - Reference also freezes → look at what the two share (console state, dump layout, Dev Mode
    configuration) — "my way of running it" in the deployment sense.
- **M4 — hybrid (the full answer):** our shell (heartbeat `log.cpp`, `/health`, launcher,
  instrumentation) on their engine. Hybrid runs → **our engine** was the problem. Hybrid freezes →
  **our shell/platform layer** is implicated. This is the milestone that literally makes "my app
  use their technique".

## Building the reference technique (local, from this repo)

```bash
git submodule update --init --recursive vendor/bbport   # their third-party submodules
```
Windows host (their exact flow, see `vendor/bbport/xbox/README.md` and
`vendor/bbport/.github/workflows/xbox.yml`):
```powershell
# 1. Dozen: meson build of vulkan_dzn.dll (their pinned Mesa fork + MSVC 14.44 recipe)
# 2. DXC: dxil.dll v1.9.2609 (their pinned URL + SHA-256 in xbox.yml)
cd vendor/bbport
.\xbox\scripts\build-deps.ps1      # SDL3, boost headers, etc. into build-deps\prefix
# write xbox\.local\settings.json (python, dozen_dll, dxc_root — see their workflow)
.\xbox\scripts\build.ps1           # bloodborne.exe (WindowsStore, x64, clang-cl, Ninja)
# package: check-imports.ps1 + MakeAppx + SignTool → BloodborneLauncher_<v>_x64.appx
```
Deploy: their `xbox/README.md` §2-4 (Device Portal Add appx + VCLibs, **App type = Game**,
dump on `E:\dumps\Bloodborne` or `D:\DevelopmentFiles\Bloodborne`, Prepare & Launch,
Precompile shaders, Start game).

## Status log

- 2026-12-10 — M1 done: `vendor/bbport` @ `36e388d`; this document written; PORT_STATE §7.4
  updated. M2 (Windows reference workflow) is next and is deliberately not attempted in the same
  change as M1.
- 2026-12-10 — **M2 done, green on first run**: `.github/workflows/reference-engine.yml`
  (adapted from their `xbox.yml`: `working-directory: vendor/bbport` on cwd-relative steps,
  prefixed cache/`hashFiles`/artifact paths, `submodules: recursive`, artifact-only, no release
  permissions). Run `48566653404`: Reference Dozen 3m48s + Reference UWP package 16m38s →
  artifacts **`ref-BloodborneLauncher-1.0.26344.1441`** (10,200,375 B — the signed
  `BloodborneLauncher_1.0.26344.1441_x64.appx` + `Dependencies\Microsoft.VCLibs.x64.14.00.appx`
  bundle), `ref-dozen-uwp`, `ref-bloodborne-map-<sha>`. Next: **M3** — deploy that artifact next
  to `bbxbox` on the same console/dump and run the A/B.
- 2026-12-10 — **M3 done (result: technique is the decisive variable)**: logs
  `loader.log-3.txt` / `errors.log-3.txt` / `dozen.log.txt` from the console show the M2
  artifact (provenance `D:\a\BloodborneXbox\BloodborneXbox\vendor\bbport\...`) rendering the
  game — `18.7 FPS`, **`presents=2055`**, `3806/5120 MiB`, save `SPRJ0005` mounted — and
  ending **app-level** (`SlotVector invalid or freed slot index=59` → `STOP: GPU library
  assertion failed`, breadcrumbs intact, Dozen clean), not with the whole-console freeze
  `bbxbox` shows on the same console/dump (44-74 s, ≤1638 presents, console dead). Console,
  dump and deployment exonerated; the freeze travels with our engine/shell pair. Open: did the
  console stay responsive after STOP? M4 = hybrid (our shell on their engine) to split engine
  from shell. Full analysis in `templates/PORT_STATE.md` §5.1 (M3 result).
- 2026-12-10 — **Re-pin `36e388d` → `e2b1f07`** (tag `xbox-alpha-1.0.26315.0020`, +103/−0 vs
  `main`): their hardware-tested release line contains the fix for the exact M3 crash
  (`slot_vector.h:225 … capacity=2978` diagnosed upstream as a texture-eviction use-after-free →
  `TextureCache::IsImageAlive()` + `GuestBuffer::IsValid()` de-assert). Same turn: repaired
  `vendor/bbport/.git` and restored `origin` after the sandbox re-cloned `.git` for the third
  time (a `git -C` walk-up had briefly pointed `origin` at the wrong repository — restored to
  `youdedend/BloodborneXbox` before any push; verified).
- 2026-12-10 — **Why `BBCPrince/XStation-UWP` boots Bloodborne without crashing** (user's new
  plan; repo at `/tmp/XStation-UWP`, engine `engines/CUSA00900` = Bloodborne; same
  Supermedo/bbport + shadPS4 + Dozen lineage): at the exact crash site their
  `slot_vector.h ValidateIndex` calls **`DEBUG_ASSERT`** — which `assert.h:51-61` compiles to
  `do {} while(0)` in every non-`_DEBUG` release build — where the reference pin calls
  **`ASSERT_MSG`** → fatal `STOP: GPU library assertion failed` (the M3 death). Supporting
  stack (why the condition is rarer there): lite texture pack drops the two largest mips
  (0.1.4.86, ~2.2 GB, less texture pressure at load); D3D12 heap-count wall fixed after
  measuring "the Xbox refused new D3D12 heaps at about 1,260 of them" (`texture_cache.cpp`
  2026-11-21, GC by object count); layered compressed images keep own heaps (`image.cpp`
  build 18); 0.1.4.80 loading fixes = layered compressed-texture allocation + concurrent
  memory writes + cached paging read-ahead + shader-cache preparation (`docs/RUNTIMES.md:70`);
  GC thresholds 70/85/95 % of budget. **Fix shipped:** `vendor/patches/
  0001-xstation-validateindex-nonfatal.patch` (XStation's exact `ValidateIndex`), applied by
  the reference workflow after checkout — pin stays pristine, step fails loudly on pin bumps.
  Caveat from their README: Series-S/full-game stability "not established"; their verified
  claim is exactly the user's ask — start without crash (saved character, Hunter's Dream,
  Series X).
