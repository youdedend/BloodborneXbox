# PORT_STATE — Living Ledger for This Xbox UWP Port

> Read first, update last, in the same commit as the work it describes
> (`xbox-uwp-playbook` `references/port-state-and-resume.md`). Evidence over
> assertions: every tick below names the command, log line or run that proved it.

## 1. Identity

- **Project / upstream:** BloodborneXbox — PS4 Bloodborne via `droogie/bbhost`
  (static recomp/HLE), vendored pinned at `upstream/bbhost/UPSTREAM-PIN`, wrapped
  (not forked) in a C++/WinRT UWP shell (`xbox/platform/`).
- **Port class:** emulator/recomp, native **D3D12** lane (full `SraKmd_arden`
  G-guard set), XAudio2-style host audio, custom 10-foot UI (no ImGui chrome).
- **Target consoles:** Xbox Series S (floor) and Series X, Developer Mode (UWP).
- **Branch:** `arena/d4169940-bloodbornexbox`. Session note: branched from
  `0f81732` (`arena/abb90640`), which was **27 commits behind** the shipped
  build. This session fast-forwarded the branch to `ba8fe82`
  (`origin/arena/81053dd7`) so the tree equals the code that actually ran on the
  console (landmine #10 — never work from a stale branch). All work in this
  session sits on top of `ba8fe82`.

## 2. Stack Decisions (decided once; change only with a note here)

- **Renderer lane:** native D3D12, FL 11_0 / SM 6.4, waitable 3-buffer
  CoreWindow swapchain, `DXGI_PRESENT_DO_NOT_WAIT` + `GpuProgressWatch` gate
  (`src/host/d3d12/bbx_gpu_watch.{h,cpp}`), 32 MiB committed guest slabs.
- **Audio:** (deferred — LibAtrac9 linked, no stream decoded on console yet).
- **UI:** custom `xbox/platform/ux.cpp` + theme tokens (DESIGN.md).
- **Entry point:** C++/WinRT `IFrameworkView` shell, `bbxbox.def`, heap-owned
  session state.
- **Signing:** ONE committed Dev Mode test key `xbox/dev-signing.pfx`
  (+ `.cer`); CI auto-versions `0.1.${{ github.run_number }}.0`
  (`.github/workflows/ci.yml:316`) — landmine #9.
- **Big storage:** game dump on USB `E:\` (or `D:\DevelopmentFiles`); logs and
  caches in `LocalState`; live log tail on the LAN at `http://<xbox>:8080/logs`.
- **Port base decision:** original source + pinned upstream bbhost (wrap-don't-
  fork recipe); base survey N/A (this repo is the port).
- **Build timings + caches:** CI incremental ~8–11 min (`gh run list`, runs
  47999701695–48146552254); local host tests ~2 min (`tools/build_host.sh`).

## 3. Gate Status (tick when implemented AND verified — not when "coded")

Evidence from this session unless noted: `./tools/local_precheck.sh` →
`precheck: PASS` (2026-12-10), `./tools/build_host.sh` → `496 case(s),
0 failure(s)`, `./tools/syntax_check.sh` → `PASS (21 Windows-only TUs)`,
scorecard **19/19**, and CI run
[48482508353](https://github.com/youdedend/BloodborneXbox/actions/runs/48482508353)
(push of this session's commit) → both jobs `success` (`portable core + tests`,
`UWP build + import audit`) — the UWP job is the compile authority for
`main.cpp`/`wifi_log_server.cpp` (job-log blobs answer `EOF`, so job
conclusions + annotations are the citable evidence).

| Gate | Status | Evidence (CI run / hardware test / commit) |
|---|---|---|
| A1 boot log line-1 + logging contract | ☑ | hardware: `loader.log` opens at t=0.031 s (`step 1: launcher view created`), ba8fe82 run |
| A2 safe WinRT entry / heap App | ☑ | hardware: ba8fe82 run reaches guest boot without fastfail; `winrt::make` in `main.cpp` |
| A3 Frame 1 before heavy init | ☑ | hardware: `step 3: first frame presented` at 0.812 s, before dump scan (0.859 s) |
| A4 compile-time D3D12 #error | ☐ | not re-verified this session |
| A5 startup D3D12 self-test | ☑ | hardware: `d3d12: SraKmd_arden, 1920x1080 @ 60 Hz x3 … self-test passed (64 elements, fence 5, seed 0x9E3779B9)` at 0.796 s |
| A6 CI import audit | ☑ | CI run 48146552254 (push of `ba8fe82`) `success` → published release `Xbox-Pre-release-20261208-ba8fe82` |
| A7 stable .pfx + auto-version | ☑ | `xbox/dev-signing.pfx` committed; `ci.yml:316` `0.1.${{ github.run_number }}.0` |
| B1 leaf-first CreateDirectories | ☐ | not re-verified this session |
| B2 W^X helper | ☑ | hardware: `boot: sealed 20698 executable page(s) to RX (strict UWP W^X, 0 keep-writable page(s))` + precheck API rules |
| B3 5,120 MiB clamp | ☑ | hardware: `telemetry: memory=1846/5120 MiB (level=0/Low…)` through the run |
| B4 renderer guard set (D3D12 list) | ☑ | precheck audit 0 issues; `Caps::pipeline_library=false` asserted; hardware run created device/swapchain/PSOs without device-removed |
| B5 zero I/O under mutexes | ☑ | commits `8279297` (gpu_mutex released around cache I/O/PSO), `8e86447` (async log ring) |
| B6 `D:\DevelopmentFiles` + USB scan | ☑ | hardware: `step 5: dump scan finished (found 1)` then dump read from `E:\XStation\…` |
| C1–C4 CI first-try-green items | ☑ | CI runs 48009924664 / 48019127256 / 48035379977 / 48146552254 all `success` |

## 4. Landmine Mitigations Applied

- **#18 (whole-console lockup: uncapped guest threads / cp-backlog / self-blocking
  watchdog)** — commit `c861284`: CPU partition (`xbox cpu partition:` line proves
  it applied at boot: `guest_core_mask=0x3c, cap=4, reserve_req=2`), cp-backlog cap 2
  (log: `xbox caps: max_cp_backlog=2`), present tripwire (500/1000/1800 ms),
  Core-0 TIME_CRITICAL dead-man + lock-free watchdog, helpers pinned
  (`timing: bb-vblank and helper threads pinned to guest_core_mask at
  below-normal priority`, loader.log t=16.890).
- **#57 / Q64 (gpu_mutex across I/O + watchdog ≤3.5 s)** — commits `8279297`,
  `9eba86f` (`kUiPresentWatchdogMs` hard ceiling in `ScopedWatchdogThread`).
  **Known deviation:** `StallWatchdog` present-stall detection is
  `threshold_samples=2 × kTelemetryPeriodSeconds=5 s` = 10 s
  (`boot_steps.h:336`, `main.cpp:647`) — above the ≤3.5 s policy. Not this
  freeze's cause (presents never stalled), but the next session should reconcile
  it with Q64.
- **#62 (WDDM storm)** — commit `8e86447` (coalesced 4/8-byte label writes).
- **#63 (sync USB flush / ASTA polling)** — commit `8e86447` (async 256 KiB log
  ring, cached WinRT input, worker affinity).
- **#4 / Q65 (GPU hang survival)** — `GpuProgressWatch` gate: never present while
  the fence is silent ≥250 ms without `DO_NOT_WAIT`, latch + exit at 1500 ms
  (`bbx_gpu_watch.h`, `swapchain.cpp` Present gate), bounded 1.5 s fence waits,
  device-removal sentinel never read as success (`bbx_fence.h`).
- **#16 (ALLOW_TEARING)** — shipped swapchain runs `tearing=0`
  (`CreateSwapChainForCoreWindow exit … tearing=0, flags=0x40`; log line
  `video: pacing configured (vsync=1, allow_tearing=0, fps_cap=30)`).
- **#9 (in-place upgrade)** — committed `.pfx` + run-number version; release
  installs over the previous build keeping `LocalState`.

## 5. Open Problems

### 5.1 NEWEST — Whole-console freeze on Series S, two runs 2026-12-10 (run 1 `ba8fe82` at t≈44.5 s; run 2 `6d8abe0` at t≈74 s — M1 demonstrated in run 2)

**Symptom:** the game freezes the entire console at launch — no error, no crash
screen, hard power-cycle required. Treated as the pre-freeze record (post-freeze
logs do not exist).

**Build identity of the logs:** strings `xbox cpu partition:`, `xbox caps:
max_present_ms_abort`, `d3d12: frame latency waitable object active` exist only
in branches ≥ `c861284` (`git grep` across all remote branches); the only
published package is tag `Xbox-Pre-release-20261208-ba8fe82` (the rolling
prerelease deletes older tags). Residual uncertainty: the logs could in principle
come from any build ≥ `c861284`; `ba8fe82` is the installable one.

**Evidence chain (last lines before the freeze):**

1. `errors.log` last line — `[ 40.578 I] telemetry: memory=1846/5120 MiB
   (level=0/Low, presents=905, visible=1)`. The 5 s telemetry grid
   (5.296, 10.406, … 40.578) puts the next line at ≈45.578 s — it never appears.
2. `loader.log` last line — `[ 44.468 I] [bbhost] video: a flip waited a vblank
   for the GPU to run its frame (1 vblanks so far; BBHOST_FLIP_AFTER_GPU=0
   completes it on recording)` (`upstream/bbhost/src/hle/video.cpp:615`). This is
   the **first** held flip of the run (`n+1 == 1`): `gpu_need > gpu_done` — the
   GPU had not retired the queued frame's submissions at a vblank.
3. Immediately before: `stall: flip #34…#38 came 130–726 ms after the previous
   one (cp-backlog 1|2)` with `cp-thread ms: … driver=0` and
   `graphics pipelines 0, draws 0, dispatches 0` — guest is loading the menu
   (Scaleform `.gfx` reads from `E:\…`), flips slow, **no guest draws yet**.
4. Absences that bound the freeze: no present-tripwire warn/abort line (so every
   `Present()` stayed <500 ms — the `243→626→919→1694 ms` signature of the
   previous lockup is absent); no `watchdog:` line of any kind; no
   `Present refused`/`gpu hung` line; no `crash.log`; no
   `presents stalled/crawling` exit; no OS-thrash line. Memory stayed
   1846/5120 Low. 48 guest `pthread_create`s — same count as the prior lockup —
   but clamped (`cp-backlog ≤ 2`, partition line, pinned helpers).
5. **The record's hole:** the launch's 100 ms `heartbeat: step=` lines stop at
   t=1.140 s because `Steps().StopHeartbeatThread()` runs at
   `main.cpp:3846` right after `DumpScanFinished` (`main.cpp:3842`). From
   1.156 s to the freeze, the finest periodic liveness line was the 5 s
   telemetry — so nothing in the log can say what any thread or the GPU was
   doing between 44.468 s and 45.578 s. This is a **demonstrated** observability
   defect (the log itself proves it), and it is why the mechanism below stays
   unknown.

**Mechanisms that can lock the WHOLE console — verdicts from this record:**

| # | Mechanism (citation) | Evidence for | Evidence against / missing | Verdict |
|---|---|---|---|---|
| M1 | **GPU queue wedge → `Present()` waits in-kernel behind the shell's compositor → frozen console** — the project's own verified mechanism (`src/host/d3d12/bbx_gpu_watch.h:5-16`: "a frozen console, not a dropped frame… presents 58473→58478→58479, then `ui_phase=EndFrame_Present` for five seconds"; `swapchain.cpp:330-335` gate comment; playbook landmine #4 GPU-hang class, FAQ Q65) | **run 2 chain, every link measured:** driver-side `ExecuteAndSignal` stall **565 ms on an empty present submit** (submit ring `cpu=565 ms t=69344`, draws=0); frame 1537 = **1541 ms with `dxgi call 976 ms` under `flags=0x8` DO_NOT_WAIT** (t=72.422); GPU `kStalled out=1 removed 0x00000000` at the last heartbeat t=74.125 with **ui-main (31 ms) and Core-0 beat alive**; **user confirms the whole console froze** (Guide dead, `/health` unreachable) — the console died before the app's 1500 ms kHung latch, next 1 s heartbeat, or 3.5 s watchdog could print | device never removed (`removed=0x0`, `lost=0`) and DRED is off on arden (Q65), so the **root trigger inside the GPU/driver is not observable from the app**; run 1 reached the same end-state with no slow presents at all (different app-side path to the same wedge) | **DEMONSTRATED (class)** — a kernel/driver graphics wedge froze the whole console while the app was alive and its guards were armed. Root trigger below the app layer: **unknown** (no app-side instrument can see it: no DRED, no device removal) |
| M2 | **CPU starvation of OS/UI/watchdog cores — landmine #18**, this project's *previous* whole-console lockup (commit `c861284`: "ed85114 (0.1.290.0) at t=48.55s … 48 uncapped guest pthreads saturating Core 0/1, cp-backlog 5..6, DXGI Present spiking 243→1694 ms") | 48 guest pthreads again (both runs) | every runtime signature of the old lockup is absent: partition applied, helpers pinned, `cp-backlog ≤ 2` (old: 5–6), no tripwire warns in run 1, guest threads sleeping; **run 2 at the death instant: `cp_backlog=0`, 42 active guest threads, `ui_hb=31 ms`, beat fresh** | **KILLED** (both runs) — residual unknown: no runtime line proves *every* thread's affinity mask, only the configuration |
| M3 | **Blocking `Present` / DO_NOT_WAIT ratchet** (AGENTS.md "never freeze the console"; landmine #4) | — | `do_not_wait=1` from the first Present; one bounded 16 ms waitable skip at 21.687; no `Present refused DXGI_PRESENT_DO_NOT_WAIT … presenting synchronously` ratchet line (`swapchain.cpp:308`) | **KILLED** |
| M4 | **OS memory/pagefile thrash** (`main.cpp` detector: 1 s tick delayed ≥6 s → exit) | — | memory 1846/5120 `level=0/Low` the whole run; no thrash line | **KILLED** |
| M5 | **Log-sink wedge (app CPU alive, logging stuck)** vs **whole-kernel wedge** | the missing 45.578 telemetry line fits both; run 2's mechanism: `LogMessage` degrades to `WriteRaw` when the 256 KiB ring fills, but `WriteRaw` takes `g_mutex`, which the writer holds across flushes — a storage/flush wedge can convoy every logger into silence while threads live | the console freeze itself is now independently established (user observation), so M5 no longer has to explain it — only why the log may have stopped *before* the console did | **SECONDARY** — `heartbeat.log` (own handle, no ring, no `g_mutex`) splits it next run: file keeps ticking ⇒ log-path wedge with threads alive |
| M6 | **Watchdog too slow to recover — FAQ Q64 / landmine #57** ("10 s lets Dev Mode freeze the console before recovery") | `StallWatchdog` needs 2×5 s = 10 s of zero presents — above the ≤3.5 s policy | presents never stalled before the freeze (climbing to 40.578), so it never had a chance to fire | Latent deviation (§4), **not this freeze's cause** |

**Status after run 2: M1's class is DEMONSTRATED; the root trigger below the
app layer is unknown and not app-observable; M2/M3/M4 killed; M5 secondary;
M6 latent. No app-side fix can repair a kernel wedge ⇒ the deliverable stays
instrumentation, plus one deferred mitigation experiment (below).**

Run-2 death-rattle timeline (all lines `loader.log (1)`):

| t (s) | Line | Meaning |
|---|---|---|
| 67.672 | `Present skipped; gpu_mutex busy >25 ms (owner=MemWrite, skips=8)` | guest 4 MiB mem-write slice held `gpu_mutex` across a flush (8th such skip; also at 40.8–43.3) — `Present()`'s 25 ms bail working as designed (Q64/#57) |
| 68.437 | `gpu frame 1536: present 241 ms … dxgi call 233 ms` | first kernel-side Present stretch |
| 69.344 | submit ring `cpu=565 ms` on a `type=present` submit, draws=0 | **driver-side `ExecuteCommandLists`/`Signal` stall #1 on an empty command list** |
| 70.9–72.4 | `gpu frame 1537: present 1541 ms (submit 564 + dxgi 976 [call 976])` | stall #2 + **976 ms inside DXGI `Present()` despite `DO_NOT_WAIT`** |
| 73.234 | `present tripwire: slow frame latency=1541 … consecutive_over_1000ms=1` | warn only; abort needs 2×>1000 or >1800 |
| 74.125 | `heartbeat: … ui_hb=31 ms present_hb=595 ms gpu=stalled out=1 lost=0 beat=726` | **threads alive, present thread mid-frame, GPU queue silent ≥250 ms, device never removed** |
| ≈74.2–75 | (silence; user: whole console frozen, `/health` unreachable) | console died **within ~1–2 s of GPU-silence onset — faster than the 1500 ms kHung latch, the 1 s heartbeat and the 3.5 s watchdog** (all three would have printed had the process outlived the console) |

**Run 3 (2026-12-10 ~09:34, video-only evidence — Device Portal performance
page recorded launch→freeze, `Screen_Recording_20261210_093423_Chrome.mp4`,
64.3 s, staged at `google_drive/` in the workspace):**

- This is a **different run** from run 2: video t=0 shows the launch-time
  file-I/O spike (97.08) and memory reconfiguration (579→274 MB), and the
  freeze lands at video t≈56–57 s ≠ run 2's 74.1 s. Freeze times across runs:
  **44.5 s, 74.1 s, ≈56.5 s — always during asset loading.**
- Timeline read from the portal charts (2 fps frame extraction, values are the
  rendered label text): t=0 I/O **97.08**, Engine 5 **100.00%**; t=15 I/O 0.02,
  mem 525 MB, Engine 5 98.30%; t=30 mem **868 MB**, Engine 5 98.40%; t=45 mem
  **1.85 GB**, I/O 0.01, Engine 5 **100.00%**; t=50 I/O **9.28 (Read 6.8 MB)**,
  mem 1.95 GB, Engine 5 97.50%; t=55 I/O **9.56 (Read 6.7 MB)**, mem
  **2,029,191,168** (final), Engine 5 98.60%; t=56.5 I/O **18.37 (Read 18.4 MB,
  Write 2.9 KB)**, Engine 5 drops to **80.49%**, app-CPU curve dives to 0;
  **t≥56.5 every counter frozen at those exact values through the recording's
  end at 64.3 s** (the page kept rendering, the samples stopped).
- **What it decides:** (1) an independent, kernel-side confirmation of the
  whole-console freeze — Device Portal's performance sampler itself stopped
  (if only the app had died, the counters would keep updating with app=0);
  (2) **app CPU was low the whole run** → M2's kill is reinforced from a
  second vantage; (3) memory plateaued at 2.03 GB of 5120 → M4 reinforced;
  (4) **GPU Engine 5 (rendered label) pegged 97.5–100.00% for the entire
  run**, dropping to 80.49% only at the death moment — engine-index→work-type
  mapping is **unknown** (the playbook has none; do not assume 3D vs copy vs
  compute); (5) death coincides with an **18.4 MB file-read burst** — the same
  "freeze during heavy asset loading" correlation as runs 1–2 (run 1 menu
  asset load, run 2 `sceKernelOpen`/MenuFont reads). Correlation only;
  mechanism unknown.

**Runs 3 & 4 (both on the `heartbeat.log` build — the file witness works, and
it caught two staggered-death phenomena):**

- **Run 3 = the video run** (`loader.prev`/`errors.prev`/`heartbeat.prev`;
  matches the recording: app dead at 63.344 s, recording ends 64.3 s). The
  heartbeat file ticks 1 Hz, healthy to its very last line — `t=63344
  presents=1527 ui_hb=16 ms present_hb=32 ms gpu=ok out=1 beat=622 ph=idle` —
  then both files die within 16 ms of each other. **But the video shows Device
  Portal's perf sampler frozen from ≈56.5 s** (identical values to the end of
  the recording) → **~7 s window where the kernel's perf service was dead while
  the app ran normally** (phone-page-polling artifact cannot be fully excluded
  from the recording alone).
- **Run 4** (`loader.log-2`/`errors.log-2`/`heartbeat.log`): heartbeat healthy
  to `t=68328 … gpu=ok ph=idle`, then **the heartbeat file stops 2.8 s before
  `loader.log`'s last line** (guest `np: POST` at 71.109); the 5 s telemetry
  misses its ≈70.9 tick while that guest line still lands → **the telemetry
  thread was specifically stuck in file I/O (its Write+Flush, or `WriteRaw`'s
  flush after a full ring) from ≈69.3 while other threads lived to 71.109**,
  then everything dies. M5's mechanism (staggered sink death) is now observed
  directly — and it still didn't save the console.
- **Both runs: no death rattle.** No tripwire line, no late `gpu frame` line,
  no `Present refused`, `gpu=ok`/`ph=idle` at every final sample, only mild
  flip stalls (106–551 ms) — healthy → dead within ≤1 s at 1 Hz resolution.
  Run 2 remains the only run whose prelude was visible (5 s of escalating
  frames); the wedge's *visible* prelude varies run to run.
- **Both deaths land in the same context as runs 1–2:** the guest's
  loading/service-init storm with heavy `E:\` (USB) reads — run 3: an
  18.4 MB read burst at the death moment (video); run 4: `sceHttp`/
  `NexusRevolution`/`sceUserService` init at 64.7 s, `sceSystemService` at
  67.9 s, last line an np poll at 71.1 s.
- **Synthesis after four runs:** whole-console death, app alive to the last
  line, first dying subsystem **varies** (run 2: GPU queue + measured kernel
  Present blocks; run 3: portal perf sampler ~7 s early; run 4: storage flush
  ~1.8 s early) while the shared context is the USB asset-loading storm. The
  upstream trigger is still **unknown**; two hypotheses remain live —
  (H-GPU) the graphics/compositor wedge of `bbx_gpu_watch.h:5-16` (run 2's
  measurements), and (H-Storage) the USB/storage stack wedging during the read
  storm (run 3's 18.4 MB burst, run 4's flush that never completed, all four
  runs freezing mid-load). Neither is demonstrated as the *origin*.

**Smallest experiment to split H-Storage vs H-GPU: run the same build with the
game dump on INTERNAL storage (`D:\DevelopmentFiles`) and the USB drive
detached.** Freeze persists identically → storage exonerated as origin (GPU/
loading remains); freeze stops or moves → the USB path is implicated. No code
change; next in the ladder: the phone `/health` probe (still never captured).

Two playbook-worthy facts fall out of that table (write back per Mode 3b step 4):
(1) `Present()` can block ~1 s **under `DXGI_PRESENT_DO_NOT_WAIT`** (measured,
contract-violating on its face — mechanism unknown, do not assume one);
(2) a whole-console freeze from a GPU/compositor wedge can complete in
**~1–2 s of queue silence**, so app-side latches at 1500–3500 ms (Q64/#57)
cannot be relied on to save the console — only *not reaching* the wedge can.

**Deferred mitigation experiment (not shipped — needs run 3 first):** abort/
cease-presenting on two consecutive **dxgi-call or submit** stalls ≥500 ms
(components already measured per frame) instead of waiting for end-to-end
latency — hypothesis: leaving the flip queue before it wedges the compositor
saves the console. Undemonstrated; run 3 with `heartbeat.log` must first
reproduce and timestamp the wedge, then this is the smallest test.

Smallest instrumentation added (all on top of `ba8fe82`, in this session's diff):

1. **1-second `heartbeat:` line** from the telemetry thread (lock-free reads
   only): `heartbeat: t=… presents=… ui_hb=… present_hb=… gpu=… out=… lost=…
   beat=… ph=…`. Closes the 5 s granularity gap; the last line before a future
   freeze names which subsystem had stopped (ui-main age, present age,
   GPU health/outstanding, device-lost, Core-0 beat, present-thread phase).
   Run 2 proved the line itself: ui_hb=31 ms / beat fresh at t=74.125 s.
2. **`g_deadman_beat`** — the Core-0 `TIME_CRITICAL` dead-man thread's 100 ms
   counter, zero I/O (`main.cpp` `ScopedDeadManThread`), so "Core 0 is alive"
   is observable without any log write.
3. **`/health` live status** — `WifiLogServer::SetStatusProvider` +
   `diag::BuildHealthLine` (`wifi_log_page.{h,cpp}`): one line built only from
   lock-free atomics, served even when `loader.log`'s writer, the async ring or
   `gpu_mutex` are wedged. Test: `DiagHealthLineCarriesEveryLivenessField`
   (496 host tests green).
4. **`heartbeat.log`** (added after run 2) — `LogHeartbeatDirect`
   (`log.{h,cpp}`): the same line through its own hostfs handle, write+flush,
   no `g_mutex` / ring / mirror, rotated at startup. Run 2 showed the ring
   heartbeat can be convoyed into silence with the threads alive (`LogMessage`
   degrades to `WriteRaw`, which takes `g_mutex` the writer holds across
   flushes); this file is the witness that does not share that path, and `ph=`
   names the present thread's exact spot.

**Smallest on-console experiment (run at the NEXT freeze, BEFORE power-cycling):**

1. Phone: `GET http://<xbox-ip>:8080/health` — record the whole line.
2. Press the Guide button — does the dashboard appear?
3. Is Device Portal (`:11443`) reachable from a browser?
4. **Then** power-cycle and send `loader.log` + `errors.log` + the three answers.

Interpretation matrix:

| /health `beat` | Guide/Portal | Conclusion → next fix |
|---|---|---|
| climbing | dead | app CPU alive, console shell dead → M1-class GPU/compositor wedge; dig into why the 1500 ms latch/gate never logged |
| frozen | dead | whole-kernel wedge or all-thread starvation → M2 affinity audit + M5 |
| climbing | alive | not a whole-console freeze — app/flip stall only (contradicts the report; re-check) |
| unreachable | dead | server thread dead too → M2/M5; the heartbeat tail's last line is then the primary evidence |

**Run 2 (2026-12-10, same console, build = this branch's instrumentation
`6d8abe0` on `ba8fe82`) — the heartbeat worked and named the death:**

- Boot healthy: Frame 1 at 2.094 s, partition/caps lines at 2.140 s, dump found
  at 4.812 s, `step 6: selection accepted` at 12.406 s, steady ~30 fps
  (presents 24 → 1536 by 66 s), guest shader cache loaded 40.344 s
  (8576 entries / 225.8 MiB), memory Low all run, `first Present enter
  (sync_interval=1, flags=0x8, do_not_wait=1)` at 2.078 s.
- **Death rattle (the escalation the old 5 s telemetry could never see):**
  frame 1536 at 68.437 s = 241 ms; frame 1537 at 72.422 s = **1541 ms —
  `submit 564 ms + dxgi 976 ms (qmu 0 + call 976)`**: a 976 ms block inside
  the DXGI `Present()` call *with* `DXGI_PRESENT_DO_NOT_WAIT` set; tripwire
  warn at 73.234 s (`consecutive_over_1000ms=1, cp_backlog=0,
  active_guest_threads=42`).
- **Last line, t=74.125 s:** `heartbeat: t=74125 ms presents=1538 ui_hb=31 ms
  present_hb=595 ms gpu=stalled out=1 lost=0 beat=726` — ui-main stamped 31 ms
  ago, Core-0 dead-man beat fresh, telemetry thread writing, present thread
  mid-frame (595 ms), GPU watch `kStalled` with 1 outstanding fence.
- **Then nothing:** the next 1 s heartbeat (≈75.1), the `kHung` latch's
  `Present refused` line (silent ≥1500 ms ≈ 75.4), any `present tripwire
  ABORT` line (that path logs + drains before exiting — its absence rules out
  a logged abort), the 3.5 s watchdog line, and the 78.031 telemetry never
  appear. `loader.log (1)` ends at 74.125 s; `errors.log (1)` at 73.234 s.

**What run 2 decides:** M2 (CPU starvation, #18) is **killed again**
(cp_backlog=0, 42 guest threads, ui_hb=31 ms, beat fresh at the last instant —
the first direct proof the app was not thread-starved when it died). M1 is
**strengthened to the leading hypothesis**: a measured kernel-side Present
block of 976 ms under DO_NOT_WAIT, escalating 241→1541 ms over 4 s, GPU
`kStalled` with work outstanding — exactly the `bbx_gpu_watch.h:5-16`
mechanism — **but the silence after 74.125 s is faster than every app-side
bound** (1 s heartbeat, 1500 ms hang latch, 3.5 s watchdog), so the record
still cannot split M1 (process/kernel death) from M5 (log-path wedge with
threads alive): the ring heartbeat shares the sink it would need to disprove,
and `LogMessage` degrades to `WriteRaw` when the ring is full — but `WriteRaw`
takes `g_mutex`, which the writer holds across flushes, so a storage/flush
wedge can convoy every logger into silence while the threads stay alive. M3/M4
stay killed; M6 stays latent (present_hb reached only 595 ms inside the log).

**Second instrument shipped with this change (after the run-2 analysis):**
`LocalState/heartbeat.log` — its own file and hostfs handle, rotated at
startup, written only by `LogHeartbeatDirect` (write + flush, no `g_mutex`, no
async ring, no mirror, 1 Hz on the telemetry thread — never the watchdog,
never USB), and the heartbeat line now carries `ph=` from
`D3d12Session::PresentPhase()` (`EndFrame_Submit` / `EndFrame_DxgiPresent` /
`WaitGpuMutex` / `idle` …) so the last line names the present thread's exact
spot. Split logic for the next freeze:

| loader.log | heartbeat.log | phone /health | Conclusion |
|---|---|---|---|
| stops | **keeps ticking** | beat climbing | M5 log-path wedge, threads alive; `ph` names where the present thread sits |
| stops | stops | beat climbing | storage write itself blocked while app CPU lives → kernel/storage wedge (M1-class) |
| stops | stops | beat frozen | whole process or kernel dead; last `ph` + Guide/Portal (console vs app) pick M1's flavor |
| any | any | unreachable + Guide dead | whole-console freeze confirmed → M1 |

### 5.2 Older open items (unchanged)

- Audio on console (ATRAC9 decode) — deferred.
- 4K/HDR, rumble, virtual keyboard, memory self-test under Game-mode — deferred
  (`docs/PORT_STATUS.md` "First physical-console run" §5).
- `StallWatchdog` 10 s vs Q64 ≤3.5 s (§4) — reconcile after 5.1 is decided.

## 6. Hardware Test Log

- **2026-12-10 ~09:34 · Series S · `heartbeat.log` build (video run = run 3)** ·
  Device Portal performance page recorded launch→freeze (64.3 s video, Google
  Drive `14U_ogmnN5-DYys7rlZUUR8ob55PocLt2`, staged at `google_drive/` in the
  workspace): portal sampler frozen from ≈56.5 s (18.4 MB read burst at the
  death moment; app CPU low; memory 2.03/5.12 GB; **GPU Engine 5 pegged
  97.5–100% whole run**, mapping unknown); app heartbeat healthy to **63.344 s**
  then dead (`loader.prev`/`heartbeat.prev` retrieved). Logs + video in hand;
  full timeline in §5.1 "Runs 3 & 4".
- **2026-12-10 later · Series S · `heartbeat.log` build (run 4)** ·
  `loader.log-2`/`errors.log-2`/`heartbeat.log`: healthy 1 Hz heartbeat to
  **68.328 s** (`gpu=ok ph=idle`), **heartbeat file stops 2.8 s before
  loader.log's last line** (np poll 71.109; 5 s telemetry misses its ≈70.9
  tick) → telemetry thread stuck in file I/O ≈69.3 while other threads lived;
  no rattle lines; abrupt end = freeze signature (console state not stated by
  user). Detail in §5.1 "Runs 3 & 4".
- **2026-12-10 · Series S · build `6d8abe0` (instrumentation live)** ·
  `loader.log (1)` / `errors.log (1)`: Frame 1 at 2.094 s, selection accepted
  12.406 s, steady ~30 fps to 66 s, guest shader cache 40.344 s — then
  present latency escalates 241 → 1541 ms (dxgi call 976 ms under DO_NOT_WAIT),
  tripwire warn 73.234 s, **last heartbeat t=74.125 s: `ui_hb=31 ms
  present_hb=595 ms gpu=stalled out=1 beat=726`** (ui-main + Core 0 alive,
  present thread mid-frame, GPU kStalled), then silence — no heartbeat, no
  `Present refused`, no abort, no watchdog line. **User observations (asked
  and answered): WHOLE CONSOLE froze (dashboard dead, hard power-cycle), and
  `http://<xbox>:8080/health` did not answer before the power-cycle.** M1
  confirmed at class level; see §5.1 "Run 2" for the full chain and timeline.
- **2026-12-10 report · Series S · `ba8fe82` (`Xbox-Pre-release-20261208`)** ·
  full launch: launcher → Frame 1 (0.812 s) → dump found → guest `_start`
  (13.4 s) → boot guard cleared (30.0 s, 588 presents) → menu asset load →
  **WHOLE-CONSOLE FREEZE at t≈44.5 s** (first GPU-held flip at 44.468 s, last
  log line); hard power-cycle. Pre-freeze logs: `loader.log` 678 lines ends
  44.468 s; `errors.log` ends 40.578 s. No `crash.log`.
- **Earlier · Series S · `ed85114` (0.1.290.0)** · whole-console lockup at
  t=48.55 s with 48 uncapped pthreads, cp-backlog 5–6, presents spiking to
  1694 ms — fixed by `c861284` (partition/cp-cap/tripwire/dead-man); this
  session's run proves those signatures absent (see §5.1 M2).
- **Earlier · Series S · pre-`bbx_gpu_watch` build** · first real guest draw →
  `Present` blocked in-kernel, `ui_phase=EndFrame_Present` 5 s, frozen console —
  fixed by the watch/gate (`bbx_gpu_watch.h` header narrative).
- **Earlier · Series X · `954a97c`** · launch fault storm
  (`DBG_PRINTEXCEPTION_C` recursion → `0xC00000FD`) — fixed by
  `bbx_fault_filter` (PORT_STATUS "fault storm (fixed)").

### Reference port (2026-12-10): `youdedend/Test-project` runs the game on this console

The user's other port of the same game — a fork of `Supermedo/bloodborne_pc` — reaches **live
gameplay on the same Series S**. Evidence (from that repo, cloned to `/tmp/Test-project`):

- `handoff.md` §2: 10 hardware-test iterations; menus **29.4–29.5 FPS**; **Central Yharnam
  (`map/m24`) live 3D gameplay at 25.8 FPS, `presents=1885`, swap `corrupt=0`**; all Test #9/#10
  issues fixed and shipped in `xbox-alpha-1.0.26299.1047`.
- `docs/hardware-test-11/`: full boot from USB `E:\dumps\Bloodborne` → `Prepared boot image
  cached` (LocalState) → shadPS4/Dozen runtime → `presents=1376` → fault at
  `bloodborne.exe+0x3003f0` = split 01.00 dump layout (not GPU); 8 Test #12 fixes are in the
  Nov-10/11 releases `xbox-alpha-1.0.26314.*` / `xbox-alpha-1.0.26315.0020` (diag-4..6 CI runs).
- **Recipe**: native `clang-cl` `sysv_abi` execution of the PS4 ELF (in-app C++ prepare →
  `LocalState\Prepared\boot-linked.bin`, 607 red-zone trampolines) + shadPS4 Liverpool **Vulkan**
  renderer → **Mesa Dozen** `vulkan_dzn.dll` (Vulkan→D3D12) → native D3D12 CoreWindow flip
  present; 5,120 MiB Game Mode, guest VA < 1 TiB, sparse swap to LocalState; dump discovery on
  USB `E:\dumps\Bloodborne` **or internal `D:\DevelopmentFiles\Bloodborne`**.
- Latest signed artifact: release `xbox-alpha-1.0.26315.0020` → `BloodborneXbox-1.0.26315.20.zip`
  (`BloodborneLauncher_1.0.26315.20_x64.appx` + `Dependencies\Microsoft.VCLibs.x64.14.00.appx`).
  Deploy (their `xbox/README.md` §2-4 / release notes): Device Portal → Add both appx → Dev Home
  → View on the app → **App type = Game** (5,120 MiB) → dump → **Prepare & Launch** (once,
  ~10-20 s) → **Precompile shaders** → **Start game**.
- Contrast with this repo: static recomp + hand-rolled D3D12 GX/PM4 replay (has never drawn a
  frame; freezes mid-load) vs native-exec + Dozen (plays). Different execution engine **and**
  different GPU path — the freeze candidates measured here (our Present/`gpu_mutex` chain, M1)
  structurally do not exist in their stack; their crash history is guest-address/dump-layout
  class, fixed per-test with numbered hardware tests.

**User requirement check (2026-12-10): "run fine + shaders decompiled to D3D12"** — already
satisfied by the shipping reference path, evidence from `vendor/bbport`: shadPS4 `EmitSPIRV`
→ Mesa Dozen *"Vulkan 1.2 on Direct3D 12"* (`xbox/CREDITS.md`) → DXC → **DXIL on the D3D12
device** (`present_bridge.cpp:39` DXIL-signing preload; `xbox/README.md:73` "first-run DXIL
compilation"; `package.ps1` ships `dxil.dll`; `main.cpp:800` `dzn_debug=d3d12` = D3D12 debug
layer; Xbox has no Vulkan driver per their XBOX_UWP.md — the `dzn is not conformant` warning
is the shim describing itself). The stronger reading — eliminate the SPIR-V/Vulkan shim for a
hand-written D3D12 backend (SPIRV-Cross → HLSL → DXIL) — is their **open Issue #2**
(`uwp/renderer/d3d12/*` `TODO(port)` incl. the whole PM4 draw replay); weeks of work that
replaces the working Dozen path; NOT started, user advised against it for now.

**M3 result (2026-12-10, logs `loader.log-3`/`errors.log-3`/`dozen.log.txt`):** the M2 artifact
(built by OUR CI — error paths `D:\a\BloodborneXbox\BloodborneXbox\vendor\bbport\...`, bundle
`1.0.26344.1441`) ran on the same Series S and **rendered the game**:
`Frame rate: 18.7 FPS, slowest frame 199.8 ms`, `Present 6.11 ms/frame`,
**`UWP memory telemetry: 3806/5120 MiB (level=1, presents=2055)`**, dense GPU arenas streaming
16-96 MiB releases, `save data 'SPRJ0005' mounted at /savedata0 (existing)` as the last line.
No whole-console freeze signature: the session ENDED app-level —
`GPU [Debug] slot_vector.h:225 ValidateIndex: Assertion Failed! SlotVector invalid or freed
slot index=59 capacity=2978` → `STOP: GPU library assertion failed` (their crash-breadcrumb
path; Dozen log clean apart from the standard non-conformant warning; vkcache absent =
first-run shader compile, `Precompile shaders` not run). Baseline for comparison: `bbxbox` on
the same console/dump froze at 44-74 s with ≤1638 presents and the whole console dead.
**Verdict:** flipping the engine+shell pair (native `sysv_abi` + shadPS4/Dozen) while keeping
OUR packaging/console/dump flips the behavior from "whole-console freeze before first frames"
to "game renders 2000+ presents, dies app-level with breadcrumbs" — console, dump and
deployment are exonerated; the freeze travels with **our technique** (static recomp + our
D3D12 path). Open question for the user: did the console stay responsive (Guide/portal) after
the STOP? M4 (our heartbeat/log/health shell on their engine) is the remaining split between
"our engine" and "our shell" if that distinction still matters.

## 7. Next Steps (ordered, small, verifiable)

1. ~~Push this branch and wait for CI~~ **DONE 2026-12-10** — pushed as
   `6d8abe0`; CI run 48482508353 green on both jobs (`portable core + tests`,
   `UWP build + import audit`). Local evidence: 496 host tests (incl.
   `DiagHealthLineCarriesEveryLivenessField`), `syntax_check` PASS (21 TUs),
   `local_precheck.sh` PASS.
2. ~~Ship the `heartbeat.log` change: verify CI~~ **DONE 2026-12-10** — pushed
   as `d3586f3`; CI run
   [48489905718](https://github.com/youdedend/BloodborneXbox/actions/runs/48489905718)
   green on both jobs (this is the compile authority for `log.cpp`/`main.cpp`).
   Local: 496 host tests, `syntax_check` PASS (21 TUs), `local_precheck.sh`
   PASS. **Remaining: deploy the release to the Series S** (in-place upgrade,
   keep `LocalState`).
3. ~~Retrieve the video-run's logs~~ **DONE** — runs 3 & 4 logs in hand
   (`loader.prev`/`heartbeat.prev` = video run; `loader.log-2`/`heartbeat.log`
   = run 4); evidence recorded in §5.1 "Runs 3 & 4".
4. **DECISION (resolved 2026-12-10): (B) — integrate the reference technique into this repo.**
   M1 done: `vendor/bbport` submodule — **re-pinned 2026-12-10 to `e2b1f07`**
   (tag `xbox-alpha-1.0.26315.0020`, +103 past main: hardware-tested release line incl. the
   fix for M3's `slot_vector.h:225` crash; was `36e388d`) (native `sysv_abi` runtime +
   shadPS4 + Dozen), experiment design and build flow in `docs/REFERENCE_ENGINE.md`.
   **M2 done 2026-12-10** (run `48566653404`, green first try) → artifact
   `ref-BloodborneLauncher-1.0.26344.1441` (signed appx + VCLibs). Next: **M3** = on-console A/B
   — deploy the reference artifact next to `bbxbox`, same dump/console;
   M4 = hybrid shell (our heartbeat/log/health on their engine) to split "engine" from "app".
   **DEAL (user, 2026-12-10): fix the reference app → user abandons this project (bbxbox
   line).** Acceptance = their own gate (handoff "Still blocking the merge" #1): Series S run,
   `presents > 10,000` in Yharnam, zero faults. Pin verified newest-anywhere (e2b1f07 ⊇
   pager branch 8ac58bdb by +23/−0); M3's `slot_vector` crash class is fixed in the pin
   (handoff §2h: "the .424 run: the slot_vector stop is gone"; `IsImageAlive` present in
   `vk_rasterizer.cpp`). Cycle = user tests artifact → attaches 3 logs on failure → diagnose
   against their defect ledger (§2g–2t, crash-after-character-creation) → fix in vendor/bbport
   → new artifact.
5. **THE internal-storage experiment (next, smallest, no code): move the game
   dump to `D:\DevelopmentFiles`, detach the USB drive, run the same build.**
   Split: freeze persists identically → H-Storage exonerated as origin;
   freeze stops/moves → USB path implicated (then instrument around it). For
   whichever run comes next, capture BEFORE power-cycling: phone `GET
   /health` (still never captured — the single most valuable missing
   observation), Guide button, Device Portal reachable?; after: `loader.log`,
   `errors.log`, `heartbeat.log` (file stopping before `loader.log` = storage
   flush wedge, as in run 4).
6. **New — read-throttle A/B (the "cap the hardware" idea, shipped
   default-off):** `[xbox] io_read_mb_per_s=32` (or 64) in `bbxbox.ini` paces
   every host file read through `bbx::hostfs::g_io_read_throttle`
   (`src/host/core/bbx_io_throttle.h`); `0`/absent = off = behaviour
   byte-identical to runs 1-4. Run on USB with the key set vs without:
   freeze gone only with the cap → storage pressure is causal and the cap is
   the mitigation; unchanged → cap killed as a fix, suspicion returns to
   H-GPU. Confirm activation from the startup line
   `xbox caps: ... io_read_mb_per_s=N` in `loader.log`. CPU cores, CP
   backlog, heavy-thread priority, present tripwire, fps/720p and the
   5,120 MiB memory ceiling were already capped — storage I/O was the one
   uncovered resource (grep: no throttle anywhere before this).
7. **Deferred mitigation (only if a run-2-style rattle reappears):** abort/
   cease-presenting on 2× ≥500 ms dxgi/submit stalls (§5.1) — runs 3 & 4
   froze *without* any rattle, so there is currently nothing for it to catch;
   do not ship it blind.
8. **Write back to the playbook** (Mode 3b step 4): a `Present()` blocking
   ~1 s under `DXGI_PRESENT_DO_NOT_WAIT` (measured, run 2); a whole-console
   freeze completing in ~1–2 s of GPU-queue silence (measured, run 2); Device
   Portal's perf sampler dying with the freeze as an independent
   whole-console witness + the Engine-5-saturation observation (run 3 video) —
   mechanisms not to be assumed.
9. **2026-12-10 — bbxbox wall diagnosed: deterministic GPU hang, not an
   unsolvable mystery.** Two user runs (uploaded logs) die at the same wall:
   t≈69.7–71.2 s, presents 1624–1631, memory Low (~1.9 GiB of 5,120, level 0),
   DXIL 6.4 cache loaded (8,576 entries), guest healthy to the wall. Run B ends
   `watchdog: D3D12 GPU hung/lost … terminating immediately (code 1) to protect
   Xbox console` at t=71.250 with `fence 1918/1922 (4 outstanding), silent
   1508 ms`; the wedge batch = 3 tiny uploads (8–16 B) + 1 untile dispatch
   (160×90, tag 0x2d0). CPU side exonerated (all four submits show
   `cpu=… ms`, not `IN_SUBMIT` — `ExecuteCommandLists`+`Signal` returned);
   device not removed (`removed 0x00000000`); no queue-level `Wait(` exists
   anywhere in `src/host/d3d12` → genuine GPU-side wedge. Run A = same wall,
   logs stop at 71.109 with no watchdog line → the console died ~140 ms before
   the flush (the whole-console freeze = this hang's consequence; run B proves
   the watchdog now wins the race and preserves the record). Shipped with this
   diagnosis: submit ring 8→64 and hang-dump buffers 3200→7400 (whole wedge
   window, all submit kinds incl. graphics/present/atlas) + the
   `[xbox] skip_gpu_untile=1` diagnostic (suppresses only the `Dispatch()` in
   `Replay::DispatchUntile`; barriers still run so states stay consistent;
   screen shows a stale frame; default 0 = behaviour unchanged). Protocol:
   run 1 gate=0 → widened dump names the full window; run 2 gate=1 → wall
   gone = untile dispatch convicted, wall persists = uploads/present path
   convicted → next split. NOTE: these logs are bbxbox (grep-proven strings in
   `xbox/platform/*`), not the reference — the reference-with-XStation-patch
   cycle (item 4) still awaits its own logs.
   Update (run with `bbabff7`, gate=0 = protocol run 1): build confirmed
   (`xbox caps: … skip_gpu_untile=0`), same wedge class — `gpu=stalled out=7,
   ph=WaitGpuMutex`, logs stop t=85.516 / presents=1652, watchdog **never
   fired** (0 hang lines): the console again died before the 1500 ms latch
   could flush, so the 64-entry dump was never captured. Counter-move
   shipped: **hang latch 1500→700 ms** (observed wedge→console-death windows
   are ≤~1.5 s; 700 sits under them and above every benign stall — stall stays
   250, present tripwire unchanged). Next run should end like run B: clean
   `code 1` exit with the full dump flushed even when the GPU wedges. The
   gate experiment (`skip_gpu_untile=1`) remains the split: freeze gone =
   untile dispatch convicted.
   Run B result (gate=1 confirmed: `skip_gpu_untile=1` + `Dispatch()
   suppressed` at t=72.9): wall MOVED — death at presents ≥1700 / t=96.4 s
   (previous max 1652 / 85.5 s) — but the freeze PERSISTED (same terminal
   pattern: flip stutter + cp zeros → silence, 0 latch lines, last heartbeat
   `gpu=ok out=5`). Verdict: the untile dispatch **contributed** (wall +48
   presents) but is **not the sole cause**; the upload/present neighborhood
   stands. Recorder still lost the race (console died <700 ms in) →
   **stall-time ring dump shipped**: one-shot 64-entry submit-window dump at
   the 250 ms stall transition in both SampleHealth samplers (shared
   `stall_dumped_`, reset on recovery) — the stall flag demonstrably reaches
   disk right up to death (log-5/6 heartbeats), so the next freeze names the
   wedge window even when the latch never fires.
   Run C result (log-7, gate still `skip_gpu_untile=1`, build with the
   stall-time dump): the dump **proved itself** — one dump, at a benign boot
   fence stall (fence 15/16, silent 253 ms, launcher nav), then reset
   (exactly 1 in the log). Wall moved AGAIN: **presents 2906 / t=128 s**
   (prior max 1700 / 96.4 s) — real game start (eboot t=90.035, menu steps
   1–30, memory 1835 MiB, untile Dispatch still suppressed = gate held).
   **Death signature is a different class:** `gpu=idle out=0`, fence
   3344/3344 complete, zero stall/hang/latch lines — the UI thread stuck
   ≥1.9 s at `ph=Present_OnFrame` (ui_hb=1876 ms at t=128.219), with
   `Present skipped; gpu_mutex busy >25 ms (owner=MemWrite, skips=8)` at
   t=126.188; last line = np poll t=129.891; logs mirror to USB
   (`E:\XStation\…/bbxbox_logs/loader.log`). Verdict: **not the GPU-wedge
   class** (the recorder correctly found no stall) — the terminal block is
   CPU-side inside Present's post-EndFrame window `[Present_OnFrame →
   LogFrameDiag]` with an idle GPU. Shipped: three breadcrumbs in that window
   (`Present_OnFrameDone` after the OnFrame/Collect reclaims, `Present_Unlocked`
   after the mutex release, `Present_Diag` before the frame-diag log write) +
   heartbeat `own=<gpu_mutex_owner>` — the next run's last heartbeat names
   the exact blocking step and the lock holder.
   Run D result (log-8, build `4f2c7a6`, gate still 1): breadcrumbs named the
   freeze in one shot — last heartbeat `ph=Present_Diag own=FenceSignal`,
   `ui_hb=2110 ms`, `gpu=idle out=0`, fence complete; watchdog kill line at
   t=68.688: `UI/present stalled >3000 ms (ui_silent=3610 ms,
   present_phase=Present_Diag, gpu_mutex=none); flushing logs and
   terminating (code 1)`. **Exact point: ui-main inside `LogFrameDiag` →
   `LogMirroredMessage` → `WriteRaw` → `WriteAndFlush(g_mirror)` = synchronous
   USB write to `<dump>\bbxbox_logs\` (E:\XStation).** The frame line
   (`present 950 ms`, dxgi call 946 ms) is `kWarn` → sync by design; its
   LocalState writes flushed (line on disk t=66.031) then the mirror step
   wedged ≥2.6 s behind a stalled USB drive (guest flip stalls cp-zeros
   64.2–64.9 s = the game itself reading E:), and the 3 s dead-man killed the
   run. The64-entry stall dump completed on the sampler thread (np poll
   spliced at t=67.781 — ring path alive throughout). Wall: presents 2554 /
   t=67.2 — this run died at the LOG WRITE, not a GPU event (GPU recovered:
   `gpu watch: ok fence 3007/3008` in the flush). Fix shipped: `LogEnqueue` /
   `LogEnqueueBlock` (force-async twins of the Mirrored pair — enqueue-only,
   drop on full ring, never disk/USB on the caller) and `LogFrameDiag`'s
   three UI-thread sites converted; hang survival stays with the sampler's
   stall-time dump (proven complete in this very log). Open: why the
   USB/WDDM system stall at 64.5–68.7 s (946 ms raw DXGI call + hb beats
   64.500→67.188) — §7.5 internal-storage run is now the decisive split and
   has still never been executed.
   Run E result (log-9, build `5e67b07`): `LogEnqueue` held (no watchdog
   kill, frame path clean) but the freeze moved earlier and went total:
   last lines = heartbeat `t=62313 ph=EndFrame_DxgiPresent own=Present` →
   `Present skipped; gpu_mutex busy (owner=MemWrite, skips=8)` t=62.641 →
   **stall dump header on disk, then silence on every thread** (hb direct
   writes, np, and the 3 s watchdog's kill line never appeared). Cause
   chain: fence silent from ~62.39 (`call_present_timed` holds QueueMutex
   across the raw DXGI Present) → MemWrite blocked in its flush holding
   gpu_mutex (the skips) → the UI's Present-skip path called the LOCKED
   `SampleHealth()` → **dump fired on the UI thread** → `WriteRaw` reached
   loader.log then died at the errors flush = the storage stack itself
   wedged (the watchdog thread can equally block in the NonBlocking dump —
   hence log-9 has no kill line at all). Fix shipped: (a) all stall/hang
   dump sites + device-lost lines → `LogEnqueueBlock`/`LogEnqueue` (the
   sync dump's durability is disproven — it died mid-write in log-9);
   (b) runtime USB mirror OFF by default (`xbox.log_mirror=1` re-enables;
   boot banners remain) so our writes stop sharing the game's USB device;
   (c) `QueueMutex` wait in `call_present_timed` bounded at 5 s → skips the
   flip as paced (never touches the queue unlocked) + ring log line;
   (d) the emergency kill line now also lands in heartbeat.log (own handle)
   before the halt flag is set. Still open: the 946 ms raw DXGI call under
   QueueMutex (blackout amplifier) and the storage-stack wedge origin —
   the mirror-off + dump-async changes remove OUR side; the never-run §7
   internal-storage experiment splits the rest.
   Run F result (log files, build `9730dfa`): mirror gate confirmed
   (`log mirror: runtime writes disabled` t=1.250) and the UI no longer
   wedges in log writes — but a total freeze still landed at t≈62.3 with a
   new, fully-mapped death: skips=2/3/4 at 62.078–62.234 (owner=MemWrite),
   then **nothing from any protective thread** — heartbeat beats end at
   61.594, the stall dump never fires, no watchdog kill line — while np
   (pure userspace) still logs at 66.312. Root: **every protective thread
   dies in the same driver call, `fence_->GetCompletedValue()`** — ui-main
   in `SampleHealth()` right after skip=4 (session:977), the telemetry beat
   in session `DeviceLost()` (line 721, before LogHeartbeatDirect), the
   watchdog loop in item3's `PollHealthLockFree()` (so item4's atomic
   check never ran → no kill), and telemetry's own poll. Under a wedged
   D3D12 driver only driver-touching threads freeze; np survives — exactly
   the log. Fix shipped: (a) session `DeviceLost()`/Present-entry checks →
   atomic `Halted()` latches only (funnels heartbeat/watchdog/HUD at once);
   (b) all three skip/paced Present paths drop `SampleHealth()` (fence
   read) for the atomic `Halted()` check — ui-main stays driver-free and
   keeps looping/beating through a wedge; (c) watchdog item3 and telemetry
   polls → atomic latch checks only; (d) NEW sacrificial
   `ScopedGpuSamplerThread` (250 ms) = the only non-submit thread allowed
   to touch the fence — if the driver wedges it dies alone, beats + kill
   + dead-man survive, and the kill line (or a resumed run after a
   transient wedge) becomes reachable. The `OR` verdict in
   `EvaluateUiPresentWatchdog` (ui OR present silent) guarantees the kill
   still fires from pure GetTickCount state.
   Run G result (log files `-2`, build `025d9ce`): **the protection chain
   worked end-to-end** — driver-free watchdog fired at t=65.500 with a
   COMPLETE kill record (`UI/present stalled >3500 ms, ui_silent=3530,
   present_silent=3546, presents=2550, ui_loop=DrawFrame_Present,
   present_phase=EndFrame_DxgiPresent, gpu_mutex=Present; terminating
   (code 1)` + `gpu watch: idle, fence 2857/2857 (0 outstanding)` + ring),
   landed via the heartbeat direct sink (loader's copy was lost to the
   storage wedge — the double-sink saved the only full record). Freeze
   point pinned to its final form: **the raw `swapchain_->Present()` kernel
   call blocked >=3.5 s with the GPU 100% idle** — compositor/WDDM class
   (Q90/#57), triggered at the game's video-load moment (AJM creates
   60.844, flip gaps 110–463 ms, wedge ~61.96), DO_NOT_WAIT already set,
   no timeout API exists for a kernel-stuck Present. Beats ran to 61.469
   (storage-wedged at ~62.4, NOT driver-fenced — the run-F fix held), np
   to 62.032, storage alive again by 65.5. Measured recovery of this
   stall class = 3.6–4.1 s (run D logged at +4.1 s; this run's storage
   alive at 65.5) → **the old 3,500 ms idle ceiling killed at the
   recovery edge**. Fix shipped: idle-tier ceiling 3,500 → 6,000 ms (busy
   GPU tier stays 3,000; 6 s covers measured recovery and sits 4 s under
   the 10 s Dev-Mode danger, Q64). Non-fix framing: the console-side
   compositor stall at the video-load moment remains the root event
   (internal-storage split still never run); this change lets the
   recoverable class recover so the run continues into gameplay.
   Guard updated in the same commit: `local_precheck.sh` rule 4 now pins
   the two-tier policy (`threshold_ms = 6000;`, never 10000) with the
   evidence in-line; `gpu_watch_test` renamed to
   `EvaluateUiPresentWatchdogIdleCeiling` (the evaluator is
   threshold-agnostic — the test pins boundary math; the policy literal
   lives in main.cpp). The guard's original citation (3,656 ms
   PrewarmShaders USB-I/O stall) was a *different class* — our own I/O
   under gpu_mutex — already fixed by moving the cache read outside the
   lock (`d3d12_session.cpp` PrewarmShaders comment).
   Run H result (log files `-3`, build `ba101bc`): **the 6,000 ms ceiling
   held and the run set every record** — t=133.797 (2.1x every prior run),
   beats continuous 1.297 to 133.531 with zero gaps >2 s (no storage wedge
   this run), the Run G killer window (55-75 s) rode out clean
   (gpu=idle, presents climbing 4/s), and the game reached the
   **interactive main menu for the first time** (dvdroot menu .gfx loads,
   scePadOpen, mouse camera, NP signaling, AJM x4 at 131.609), presents
   2949 at ~59/s. Exact freeze point: `133.688 Present skipped; gpu_mutex
   busy >25 ms (owner=MemWrite, skips=1)` -> `133.781 skips=2` ->
   `133.797 flip #86 dump (guest CP alive)` -> **total silence** — no beat
   at ~134.5, no telemetry at ~136, no watchdog kill at ~139.8, no
   shutdown lines. Why nothing fired: ui-main kept pumping heartbeats
   while skipping Presents behind MemWrite (item 4's silence verdict never
   arms in a skip-spin), AND two sites documented as "atomic-only" still
   probed the fence — the heartbeat builder's `DeviceLost()`
   (main.cpp:721; device.h:189 ORs a live `GetCompletedValue()` whenever
   the latch is unset) froze the beat thread at wedge onset, and watchdog
   item 3's `DeviceLost()` (main.cpp:992) froze the watchdog itself.
   ExecuteAndSignal/Signal likewise ran `SampleHealth()` (fence read) on
   submit threads holding gpu_mutex — MemWrite's observed owner state.
   Fix in this patch (fence reads gone from every non-sacrificial thread,
   sampler at 250 ms remains the ONLY fence reader): ExecuteAndSignal/
   Signal SampleHealth x4 removed; WaitFor's initial + per-slice queries
   and its SampleHealth removed (event-bounded loop: completion proven by
   SetEventOnCompletion, loss by the Halted latch, deadline by
   timeout_ms); heartbeat/watchdog/health-line `DeviceLost()` ->
   new `DeviceLostLockFree()`; LogFrameDiag, FenceWait fast+post-flush
   paths, Present-tail reclamation, FormatSubmitRing(To) `CompletedValue()`
   -> new `CompletedValueLockFree()` (sampler-mirrored, <=250 ms stale,
   never ahead — conservative in every direction); bbx_guest_mem submit
   path DeviceLost->Halted x10 and CompletedValue->LockFree x6;
   WaitForRetirement template now reads Halted()+CompletedValueLockFree()
   (test fake updated). Skip-spin blindness closed: `NoteOwner` stamps
   held-since + MemWrite stage checkpoints (flush-c/flush-g/write) between
   every call in its critical section; new watchdog item 4b kills when any
   owner holds > threshold (same two-tier 3000/6000) with
   owner+stage+held+skips in the kill line; MemWrite's lock wait reports
   after 5 s with holder+stage (run-E rule) — the next run that dies here
   names the exact hanging call. Known remaining fence-read site: the
   swapchain gate (PresentDecision/DeviceLost at swapchain.cpp:352-353,
   ui-main under gpu_mutex) — covered by item 4 silence + item 4b
   held-time (owner=Present) rather than converted this patch.
   §7 item5 (internal-storage split) still never run.

## 8. Console-Freeze Safeguards Audit (2026-12-12, audit-first then implement)

**Already implemented (verified in tree, left alone):** GPU deferred
deletion — fence-gated retirements everywhere they matter: guest buffers
(`FenceRetirement` bbx_guest_mem.h:339, pending allocators
`pending_allocators_`:358/`Collect`:672, `RetireGuestRegion` device.h:250),
descriptor-table and staging-allocator retirement (device.h comments
:21/:25), readback `Reset` only after `WaitFor(fence)` before the CPU copy
(guest_graphics:923-930), upload-buffer reset only after the fence
completed (device.cpp `Upload`/teardown), PSO retirement
(`RetiredPso` guest_graphics:986-1012, `retired_present_targets`
session.cpp:1237-1246), DXGI fence retirement of swapchain targets.
Exact view sizes — SRV/UAV `NumElements = bytes/4` on the raw
guest-memory views (replay:1130/1140/1328, guest_graphics:1635/1658/2064);
IBV length `ib_bytes` bounds-checked against `kIndexStagingBytes`
(guest_graphics:3311-3335); VBV staged at exact byte sizes
(guest_graphics:3508/:3536); zero_vb 16-byte VBVs (:3388/:3435).
Device-removed handling — Present `0x887A0005` → `NoteDeviceLost`
(swapchain.cpp:467), `FAILED(hr)` → `NoteDeviceLost` on Execute and Signal
(device.cpp:561/:595), `GetDeviceRemovedReason` logged on entry
(device.cpp:693/:892). Memory budget — per-owner caps that fail fast with
a reason (never cross-owner, bbx_budget.h:89-93), 640 MiB reserve ≥ the
512 MiB headroom requirement, pager hysteresis start/stop at ~80%/~77% of
the ceiling (bbx_budget.h:47-51), PSO-cache byte LRU (`EvictUntil`
bbx_psocache.cpp:109), upload/descriptor/submit rings instead of
per-resource CreateCommittedResource; placed pools deliberately avoided
(landmine #62, bbx_guest_mem.cpp:641 comment). Threading — zero unbounded
busy-wait spins (pacing is sleep-based bbx_present.cpp:94; try_lock+Sleep
polls swapchain.cpp:395-410), worker caps `min(4, hw/2)` / `min(hw,2)`
(guest_compute.cpp:973, shader_baker.cpp:1031), background threads
LOWEST/BELOW_NORMAL (baker main:1681, log worker, acquire-watch:1158);
TIME_CRITICAL only on watchdog:941 + deadman:874 (the safety threads).
JIT fastmem — VEH retry cap: same (rip,addr) faulted twice →
EXCEPTION_CONTINUE_SEARCH with a diagnostic (win_vm.cpp:211-233), a
fault-storm breaker; no software-access fallback exists today. Logging —
async 256 KiB ring with file-first ring-second ordering, kDebug/kInfo
never block the hot path, fault lines are synchronous, per-site cooldowns
on the fault/wedge lines (main.cpp:271), startup rotation only
(log.h:5). Media — queue caps `kMaxQueuedVideo=16` / `kMaxQueuedAudio=256`
(avplayer.cpp:293-294) plus AJM bounds (ajm.cpp:41/:151-160); packet
contents validated by the ffmpeg demuxer before decode.

**Gaps found and closed by this audit:**
1. `DXGI_ERROR_DEVICE_RESET` (0x887A0007) was not in the Present
   device-removed branch → now handled beside 0x887A0005
   (swapchain.cpp:466-474): latch `NoteDeviceLost`, stop re-presenting.
2. No runtime log size cap (rotation is startup-only) → 32 MiB per
   runtime file in `LogCapAdmit` (log.cpp, before MirrorWriteBytes:87),
   atomic per-handle byte counters, one final cap notice, later writes
   dropped; covers loader/errors/heartbeat including `WriteAndFlush`.
3. No per-site repeat cap on plain warn/error lines → 64-slot
   direct-mapped table keyed by the format pointer, 10 lines/1000 ms
   (`WarnSiteAllow`, log.cpp; called at the top of `FormatAndWrite:585`),
   checked before formatting; milestones/mirror/emergency bypass it.
4. Emitted guest-shader loops were unbounded `for (;;)` → bounded
   `[loop] for (unsigned _bbx_i<m> = 0; … < 16777216u; ++…)` with
   `kLoopIterCap = 1u<<24` (hlsl.cpp `loop()`, the only loop site;
   counter keyed by merge-block id; fall-out lands on the merge block with
   phis at last values — same as `break`). 16M iterations of a guest loop
   is a corrupted back edge that would TDR the GPU; cap-fallout is defined
   HLSL instead of a hang.
5. Fastmem permission transitions issued one `VirtualProtectFromApp` per
   page → consecutive equal-access pages coalesced into one call per run
   (guest_memory.inc `Protect()`, common whole-range case = 1 syscall),
   single `FlushInstructionCache` for the range unchanged.
6. No packet size guard in the software movie path → packets with
   `size < 0 || size > 64 MiB` are dropped before `avcodec_send_packet`
   (avplayer.cpp DemuxThread loop, one compare per packet).
7. Pager/pressure machinery existed and was tested but had NO runtime
   caller → wired at the frame boundary: `Present_OnFrame` calls
   `Budget::ShouldPage()` (session.cpp after the OnFrame trio) and, while
   paging, trims each PSO cache to a 25% floor (`TrimPsoToFloor`,
   guest_compute/guest_graphics — evicted objects fence-retired through
   the exact OnFrame path, never Released against an in-flight list), with
   a 1 s rate-limited `budget pressure:` alarm naming used/allocatable/
   level. One pass converges to the floor, so pressure cannot cause a
   rebuild storm; allocations past the cap still fail fast (never an OOM
   wait).

**Verification:** `tools/local_precheck.sh` PASS — 500 cases / syntax 21
TUs / audit clean. No per-draw locks, no synchronous GPU flushes, no
debug-only overhead added; the only new hot-path work is one relaxed
atomic per log batch (size cap) and one pointer-keyed slot probe per
warn/error line, both before formatting.

**Gate outcome:** host precheck PASS locally (500 cases, syntax 21 TUs,
audit clean). CI caught one real defect the local gate cannot see (no DXC
on the sandbox): DXC 1.10 rejects bare `unsigned <ident>` in a for-init
with `'unspecified' cannot be signed or unsigned` — the loop counter is
now spelled `uint` (hlsl.cpp:2390), the dialect's own spelling; the
prebake self-test's cloth fixture compiles under `-WX` again (30,836
bytes, digest 8d1633dc…). The self-test also used to swallow Build's
reason on an empty object — it now prints it and carries it as a
`::error` annotation (bbx_bake_cache.cpp:1323-1331), which is how the
DXC message became readable at all. CI 49072895047 GREEN; release
`Xbox-Pre-release-20261213-345388a` (bbxbox-XboxSeriesXS-UWP.zip).
Commits: 202549b (safeguards), 97e550d (annotation), 345388a (uint).

## 9. Present Backpressure / Load-Burst Hardening (2026-12-13, Run "xbox caps" abort at ~40 s)

**Evidence (user's console run, safeguards build):** `xbox caps` aborted
before a hard freeze: not OOM (1208/5120 Low), not guest 3D (draws 0,
PSOs 0, removed 0x00000000), queue idle (qmu 0 ms) while the raw DXGI
call escalated 281 -> 593 ms inside `IDXGISwapChain::Present`
(frame 960: present 329 ms, frame 961: present 631 ms); heartbeat stuck
`ph=EndFrame_Submit own=Present stage=enter`; `gpu stalled: fence
962/964 (2 outstanding), silent 294 ms` (the stall is the symptom: the
slow Present holds QueueMutex, so Signal cannot advance the fence);
presents=960 in ~40 s against guest frames=19 (+6 dropped) - the host
was flipping at the fps cap through the whole Scaleform .gfx load with
ALLOW_TEARING, and ui_hb/present_hb jumped 0-1 -> 31/109 ms at the same
instant (the loop inside the escalating call, not thread starvation).

**Already in place (verified, left alone):** swapchain = 3 buffers,
FLIP_DISCARD, created with ALLOW_TEARING + FRAME_LATENCY_WAITABLE_OBJECT
(swapchain.cpp:75-125, retries logged), `SetMaximumFrameLatency(2)` +
`GetFrameLatencyWaitableObject` (:145-159); `AcquireFrameSlot(16 ms)`
bounded wait on that handle BEFORE gpu_mutex and the present submit
(d3d12_session.cpp:993) with skip-on-timeout; `DXGI_PRESENT_DO_NOT_WAIT`
while the watch gate is healthy/hung-aware (swapchain.cpp:369,
bbx_gpu_watch.cpp:22-46); gpu_mutex try-lock 25 ms skip; ProcessEvents
and Present are sequential on ui-main (same thread - they cannot contend
with each other, only serialize); ui-main is ABOVE_NORMAL + ui affinity
(main.cpp:226-228), the guest thread BELOW_NORMAL (bbhost_bridge.cpp:1615),
the E:/ hostfs reader BELOW_NORMAL (host_fs_uwp.cpp:238), log worker
BELOW_NORMAL (log.cpp:186) - guest I/O cannot starve the UI or the
compositor; `frame_mutex` holders are counter/flag copies only
(d3d12_session.cpp:584-589/:1080-1095) - no I/O or driver calls under it.

**Changed this run:**
1. Guest-flow present mode (main.cpp): `bridge::Flips()` comes from the
   guest's video HLE once per guest frame; a gap >= 100 ms (3+ frames at
   30 fps) means loading/idle, and `g_present_idle_vsync` then forces
   `SyncInterval=1` with no ALLOW_TEARING for host redraws (DrawFrame,
   main.cpp:3415-3421) - vblank-paced by DXGI itself, so the flip queue
   cannot outrun the compositor during the .gfx burst. Gameplay with
   fresh frames keeps the configured VRR/tearing path unchanged. Mode
   changes log one `present mode:` line.
2. Slow-present circuit breaker (swapchain.cpp Present): a raw DXGI call
   >= `kSlowPresentMs` (100 ms, swapchain.h:36-39) marks the frame paced,
   so HostPresentPacer backs off a full period instead of escalating
   281 -> 593 -> abort (rate-limited `present slow:` line carrying
   sync_interval/flags/call ms).
3. Submit-ring dumps print only the NEWEST 16 entries, newest->oldest
   (bbx_gpu_watch.cpp FormatTo), so the fixed 8 KiB Format() buffer and
   the ~3 KiB device-lost detail buffer can never truncate the submits
   that led to a stall (the abort hid fence 962..966 behind a cut at
   submit[20]). The `xbox caps` abort (max_present_ms_abort=1800) stays
   as the backstop.

## §10 - 71.563 s hard-freeze: independent 1500 ms watchdog abort, flushed
   transition one-shots, unconditional `present mode:` log (2026-12-13)

Evidence chain (uploaded loader.log-10 / heartbeat.log-8 / errors.log-10 +
user-quoted lines; §0b): freeze at 71.563 s immediately after the 4th
`sceAjmInstanceCreate ctx=1 codec=1 -> 1..4` - ZERO lines after it (no
heartbeat at ~72.4, no submit-ring dump, console dead); `present mode:`
count = 0 in loader.log; package `bbxbox.Bloodborne_0.1.340.0`;
heartbeat 71.422 `ui_hb=140 present_hb=140 gpu=ok out=1 lost=0 ph=idle
own=none`; presents=1176, flips #50, memory=1262/5120, guest draws=0.
DECISIVE build forensics: 0.1.340.0 = CI run 340 = `4759aaf` (the
safeguards release, PRE-present-mode); `554f266` = run 341 =
0.1.341.0 was never installed - the tested package predates the pacing
fix entirely, which is why `present mode:` is absent (the in-thread
`max_present_ms_abort` also cannot fire if Present()/the first submit
never returns - the user's diagnosis).

Changes:
1. Independent watchdog hard-abort, driver-free (Core-0
   ScopedWatchdogThread, 250 ms cadence, atomic reads only), all three
   paths -> EmergencyExitOnGpuHang (newest-16 ring + ph/own/stage +
   health draw/dispatch counters, ring drained, FlushFileBuffers to
   loader/errors/crash) -> TerminateProcess BEFORE the ~2 s Xbox TDR
   can wedge the console (Q64 - the reason this freeze left nothing):
   a. DXGI Present in-flight > kPresentInFlightAbortMs (1500):
      start/stop marker around the raw `swapchain_->Present(si, fl)`
      (swapchain.cpp, `g_dxgi_present_entered_ms`), read via
      `DxgiPresentInFlightMs()` (declared bbx_gpu_watch.h).
   b. Fence/submit silent > kFenceSilentAbortMs (1500) with
      outstanding > 0: `LastSilentMsLockFree()` chain
      (GpuWatch -> Device -> D3d12Session) - the backup for when the
      sacrificial gpu-sampler is frozen inside a wedged
      GetCompletedValue (the700 ms hang latch then never sets).
   c. 4b: gpu_mutex owner == "Present" now uses the 1500 ms ceiling
      (was 3000/6000 two-tier; the in-thread abort runs only after
      Present() returns).
2. Flushed transition one-shots (bbhost: `host_log(...)` +
   `host_log_flush()` -> new `g_host_log_flush` hook in upstream
   log.h wired to new `bbx::platform::LogFlushNow()` = drain ring +
   FlushFileBuffers; ours: LogMilestone): 4th sceAjmInstanceCreate
   marker (the exact freeze point), first sceAjmBatchStartBuffer
   (jobs decode synchronously inside -> WriteGuest -> MemWrite ->
   first GPU flush), first sceAvPlayerStart, first guest command
   buffer (hle_gnm_submit / hle_gnm_submit_flip, shared one-shot),
   first ExecuteCommandLists (device.cpp, kind/ops/tag/fence logged
   BEFORE the call). First guest draw already milestone-logged
   (guest_graphics.cpp first-20 LogMilestone).
3. `present mode:` now evaluated EVERY loop iteration and logged
   unconditionally on first use (boot/launcher line at loop start)
   then on change; idle hysteresis enters >=150 ms flip silence,
   exits <75 ms (no per-flip flap); has_pending_guest dropped from
   the decision (gap-only). AppxManifest Identity Version
   0.1.0.0 -> 0.1.342.0 (cosmetic - ci.yml run_number stamping
   guarantees the packed version anyway; next run = 342 > installed
   340/341, Device Portal clean replacement).

Verification: tools/local_precheck.sh both-500 + syntax 21 TUs;
CI UWP job compiles main.cpp; watch for `present mode:` as the FIRST
present line, `first ...` markers before any wedge, and the watchdog
1500 ms kill line with ring dump in any future freeze.
