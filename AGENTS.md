## MANDATORY PRE-TASK PLAYBOOK SYNC (Before Every Task)

Before starting ANY new task or code change:

1. Check the latest commit on `https://github.com/youdedend/xbox-uwp-playbook` (`main`), e.g. via `git ls-remote https://github.com/youdedend/xbox-uwp-playbook.git refs/heads/main` or `gh api repos/youdedend/xbox-uwp-playbook/commits/main --jq '.sha'`.
2. Compare it against the last synced SHA recorded in `.xbox_playbook_sha` (or your previous check).
3. If there are NEW commits: fetch/read the changed files (`git log` / diff on `xbox-uwp-playbook`), update local `scripts/xbox_preflight_audit.py` and `docs/XBOX_LANDMINES.md` if changed, save the new SHA to `.xbox_playbook_sha`, and apply any new rules before writing code.
4. If the SHA is unchanged, skip re-reading and proceed immediately.

---

# AGENTS.md — how work on this repository is done

**Read [`docs/XBOX_LANDMINES.md`](docs/XBOX_LANDMINES.md) first.** It is the
mandatory pre-flight gate list (Gates A/B/C) and the 15 landmines that were
verified on real Xbox Series S and Series X Developer Mode hardware, and it comes
from [youdedend/xbox-uwp-playbook](https://github.com/youdedend/xbox-uwp-playbook).
Nothing in this file overrides it. Where the two disagree, the landmines doc wins
and this file gets fixed.

The one sentence version: **the target is a game that boots and renders cleanly
on a real Series S**, so a change that cannot be justified from the console's
behaviour — a black screen, a dropped device, a frozen frame, a crash loop — is
not an improvement, however tidy it looks.

## The guardrail, in one command

```sh
python3 scripts/xbox_preflight_audit.py --root . --scorecard
```

It greps the tree for the things that take the console down (RWX protections,
`GetCachedBlob`, `CreatePipelineLibrary`, tiled/reserved buffers, HLSL `fma()`,
manifest element order, desktop `VCRUNTIME140.dll`, `LoadLibraryA` leaks) and
prints a readiness scorecard. `tools/local_precheck.sh` runs it, so a push
cannot forget it. It is a text audit: a `MISS` line means a *pattern* is absent,
not that the feature works.

### The one escape hatch

A line may carry `// xbox-audit-ignore: <reason>` (at least 20 characters of
reason, else `tools/check_console_memory.py` fails the build). It exists for two
cases only:

1. **Vendored desktop arms.** `upstream/bbhost` is a vendored upstream and its
   `#elif defined(_WIN32)` / `#else` branches cannot compile under `BBX_UWP`.
   Annotate the line and say which guard excludes it; never "fix" the desktop
   path, and never delete it (it is the upstream diff).
2. **Negative assertions.** `xbox/platform/memory_selftest.cpp` names
   `PAGE_EXECUTE_READWRITE` to assert the OS *did not* hand one back.

Anything else that trips the audit is a real bug in code that ships.

## Before every push

```sh
./tools/local_precheck.sh          # build + tests + API rules + docs numbers + audit
./tools/syntax_check.sh            # the Windows-only TUs, type-checked on Linux
python3 tools/check_console_memory.py --self-test
```

CI runs the same scripts, so "it passed locally" means something. A green
`precheck` is the definition of done for a change that cannot be tested on
hardware; the UWP job (`UWP build + import audit`) is the authority for anything
that includes a `windows.h`, because it compiles against the real SDK.

## Rules that are not negotiable

- **No blind refactors of the emulator core.** `upstream/bbhost` is vendored at a
  pinned commit (`upstream/bbhost/UPSTREAM-PIN`) and every local change in it is
  marked `BBX_UWP`. Renderer, cache and GPU fixes are checked against upstream
  `droogie/bbhost` before they are written, and the pin is only moved on purpose.
- **Never freeze the console.** No `INFINITE` fence wait, no blocking `Present`
  (`DXGI_PRESENT_DO_NOT_WAIT` + a bounded wait is the pattern), no cross-thread
  GPU/copy wait, no I/O under a mutex.
- **W^X only.** Write with `PAGE_READWRITE`, `FlushInstructionCache`, then
  `PAGE_EXECUTE_READ`. A `PAGE_EXECUTE_READWRITE` request is refused by the
  AppContainer and a black screen is the report.
- **Docs and CI must stay honest.** Numbers in `docs/` are checked by
  `tools/local_precheck.sh`; if a count changes, the sentence changes with it.
  A test that pins a bug pins behaviour, not intent.
- **Saves are atomic.** Temp file, `FlushFileBuffers`, `MoveFileExW`
  (`MOVEFILE_REPLACE_EXISTING`), CRC32. A save that can be truncated by a crash
  is a lost 40-hour character.
- **Log first, guess second.** The launch path opens `loader.log` write-through
  before anything that can fail. New diagnostics go into that log, on the same
  discipline: bounded, no allocation in the fault path.

## Where things live

| Path | What it is |
| --- | --- |
| `xbox/platform/` | UWP app: `main.cpp` (launch, PLM, present loop), storage, HUD, gamepad UX |
| `src/host/d3d12/` | The D3D12 backend (device, swapchain, replay, PSO cache, guest slabs) |
| `upstream/bbhost/` | Vendored recompiler core, pinned; local changes marked `BBX_UWP` |
| `xbox/shaders/` | HLSL compiled to DXIL at build time (no shader compiler ships) |
| `docs/` | Architecture, port status, landmines, design tokens |
| `tools/` | Precheck, syntax check, bake cache, packaging helpers, stubs for syntax check |

## Reporting

When a change is done, the report is: what failed before, what pins it now (test
or gate), and which command proves it. "Should work" is not a result, and a
scorecard number without the run that produced it is not either.
