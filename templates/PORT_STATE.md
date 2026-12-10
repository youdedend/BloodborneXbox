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

### 5.1 NEWEST — Whole-console freeze at t≈44.5 s on Series S (build `ba8fe82`, reported 2026-12-10)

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
| M1 | **GPU queue wedge → `Present()` waits in-kernel behind the shell's compositor → frozen console** — the project's own verified mechanism (`src/host/d3d12/bbx_gpu_watch.h:5-16`: "a frozen console, not a dropped frame… presents 58473→58478→58479, then `ui_phase=EndFrame_Present` for five seconds"; playbook landmine #4 GPU-hang class, FAQ Q65) | last line = first GPU-behind flip (GPU not retiring work at 44.468 s) | if the process lived ≥1.5 s after the fence went silent, `GpuProgressWatch` latches → `Present refused`/`watchdog: D3D12 GPU hung/lost` lines (`swapchain.cpp:340`, `main.cpp`); if ui-main stopped ≥3.5 s → watchdog exit line; if health was `kStalled` while presenting ≥250 ms → a `gpu frame … stalled` W-line (`GpuFrameDiagWanted`) — **none of these appear** | **UNKNOWN** — either death beat every app-side bound (<~1 s, kernel-level wedge) or the GPU never went silent ≥250 ms while the app ran. This record cannot decide. |
| M2 | **CPU starvation of OS/UI/watchdog cores — landmine #18**, this project's *previous* whole-console lockup (commit `c861284`: "ed85114 (0.1.290.0) at t=48.55s … 48 uncapped guest pthreads saturating Core 0/1, cp-backlog 5..6, DXGI Present spiking 243→1694 ms") | 48 guest pthreads again | every runtime signature of the old lockup is absent: partition applied (`0.843`), helpers pinned (`16.890`), `cp-backlog ≤ 2` (old: 5–6), zero tripwire warns (old: 1694 ms presents), guest threads sleeping (`sync: sleeps/s 1923`), telemetry ticking normally to 40.578 | **KILLED as primary** — residual unknown: no runtime line proves *every* thread's affinity mask, only the configuration |
| M3 | **Blocking `Present` / DO_NOT_WAIT ratchet** (AGENTS.md "never freeze the console"; landmine #4) | — | `do_not_wait=1` from the first Present; one bounded 16 ms waitable skip at 21.687; no `Present refused DXGI_PRESENT_DO_NOT_WAIT … presenting synchronously` ratchet line (`swapchain.cpp:308`) | **KILLED** |
| M4 | **OS memory/pagefile thrash** (`main.cpp` detector: 1 s tick delayed ≥6 s → exit) | — | memory 1846/5120 `level=0/Low` the whole run; no thrash line | **KILLED** |
| M5 | **Log-sink wedge (app CPU alive, logging stuck)** vs **whole-kernel wedge** | the missing 45.578 telemetry line fits both (telemetry's line is a synchronous write; the async ring drops rather than blocks, so async silence ≠ thread death) | — | **UNKNOWN** — only the phone experiment (below) can split it |
| M6 | **Watchdog too slow to recover — FAQ Q64 / landmine #57** ("10 s lets Dev Mode freeze the console before recovery") | `StallWatchdog` needs 2×5 s = 10 s of zero presents — above the ≤3.5 s policy | presents never stalled before the freeze (climbing to 40.578), so it never had a chance to fire | Latent deviation (§4), **not this freeze's cause** |

**No cause is demonstrated ⇒ this session ships instrumentation, not a fix.**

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

- **2026-12-10 · Series S · build `6d8abe0` (instrumentation live)** ·
  `loader.log (1)` / `errors.log (1)`: Frame 1 at 2.094 s, selection accepted
  12.406 s, steady ~30 fps to 66 s, guest shader cache 40.344 s — then
  present latency escalates 241 → 1541 ms (dxgi call 976 ms under DO_NOT_WAIT),
  tripwire warn 73.234 s, **last heartbeat t=74.125 s: `ui_hb=31 ms
  present_hb=595 ms gpu=stalled out=1 beat=726`** (ui-main + Core 0 alive,
  present thread mid-frame, GPU kStalled), then silence — no heartbeat, no
  `Present refused`, no abort, no watchdog line. Console/app state at the
  freeze not yet reported (asked). See §5.1 "Run 2".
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
3. **Run-3 freeze capture — four artifacts, in this order, BEFORE
   power-cycling:** phone `GET /health` (whole line), Guide button (does the
   dashboard appear?), Device Portal reachable?, then `loader.log`,
   `errors.log` **and `heartbeat.log`** after the power-cycle. The §5.1 split
   table decides M1 vs M5 from the files alone; /health + Guide decide the
   console-side flavor. Also report the run-2 observation (whole console vs
   app-only) still pending from §6.
4. **Only after a demonstrated mechanism, apply the fix** and record it here in
   the same commit with its evidence (§0b of the playbook: claim → command →
   result).
5. If the experiment confirms a new platform behavior (e.g. a `Present()` that
   blocks under `DXGI_PRESENT_DO_NOT_WAIT` — measured at 976 ms in run 2),
   write it back into the playbook corpus (FAQ/landmine entry) per Mode 3b
   step 4.
