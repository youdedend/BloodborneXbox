# Next console test: the checklist

Fifteen minutes on a Series S, in this order. Each line has a pass condition you
can see on the TV or on a phone, and a log line that says the same thing — so a
failure is a diagnosis, not a shrug.

## Before you start

* Install the package from the **balance of this build** (Dev Home → Add
  package). The version is `0.1.<ci run>.0`; it upgrades in place over the last
  one and keeps LocalState (baked shader cache and saves).
* Phone on the same Wi-Fi as the console.
* USB stick with `D:\DevelopmentFiles` in it, if this run is about the dump.

## 1. It launches (Gate A)

| what | pass |
| --- | --- |
| Launch from Dev Home | the launcher card appears; no black screen, no crash to Dev Home |
| `http://<xbox-ip>:8080/logs` on the phone | the page loads and shows the last lines |
| log | `wifi log: serving on http://…:8080/logs` and `boot guard: armed (…)` |

The URL is also printed on the launcher's status line, so you do not have to
guess the IP.

## 2. It reads the dump (Gate B)

| what | pass |
| --- | --- |
| Launcher → dump row | `D:\DevelopmentFiles` is found without a folder picker |
| Prepare & Launch | the shader-bake sheet appears with a moving progress bar |
| log | `host fs: ok`, `d3d12: adapter …, swapchain …` |

## 3. It renders (the point of the port)

| what | pass |
| --- | --- |
| First frame of Bloodborne | an image, not a black screen with a spinning queue |
| 10-foot legibility | the launcher text is readable from the sofa; the bottom hint bar is inside the TV's edges |
| controller | sticks are circular, not snappy at 45°; triggers are analog |
| L3+R3 | the quick menu opens and closes |
| `http://…:8080/logs` | `presents` climbing, no `stall`/`hang` lines |

## 4. Failure paths, on purpose

| what | pass |
| --- | --- |
| Unplug the controller mid-game | card on the TV: "Controller disconnected"; nothing moves; reconnect resumes input |
| Menu button once (suspend), then resume | the app returns to the same frame; log shows `Suspending` then `Resuming` |
| Force-quit from Dev Home twice in a row within 20 s, launch again | third launch says **SAFE MODE** in the launcher banner and skips the shader cache warm start |

Safe mode is the only one of these that is expected to look different: it deletes
its marker after 20 s of presented frames, so a normal launch clears it.

## What to send back

Whatever `http://<xbox-ip>:8080/logs` shows from a failing run, plus the phone
photo of the TV if it is a rendering problem. `loader.log` and `errors.log` are
the two files; `crash.log` appears beside them if the last-chance handler ran.
`xbox/scripts/symbolicate.py` turns the `bbxbox.exe+0x…` addresses into
`file.cpp:line`.

## What is still not verified without hardware

The UWP build, the import audit, the manifest lint and 447 host tests are green in
CI, and the pre-flight scorecard is 14/14. Nothing here proves a frame reaches a
TV: the swapchain, the shader bake on the console's own DXC and the guest's first
flip are still hardware questions, and they are the first three lines of the list
above.
