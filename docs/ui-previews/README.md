# Gate 2 UI previews

These are 1920×1080 static design comps for the controller-first launcher. They
use the checked-in `LauncherBackground.png`, a 34% black scrim matching the
renderer, the live Bloodborne palette, and representative values from the
launcher model. Text is rendered with a local DejaVu Sans fallback; the app
itself uses the packed Inter 4.0 Medium atlas. These are not Xbox captures and
do not claim to show live hardware or storage state.

## Contact sheet

![Eight-screen overview](contact-sheet.png)

| Preview | Screen |
| --- | --- |
| [`home.png`](home.png) | Home / Hunter's Dream |
| [`display-performance.png`](display-performance.png) | Display & Performance |
| [`audio-input.png`](audio-input.png) | Audio & Input |
| [`bloodborne-qol.png`](bloodborne-qol.png) | Bloodborne QoL and Hunter Name |
| [`stability-resource-caps.png`](stability-resource-caps.png) | Xbox Stability & Resource Caps |
| [`storage-logs.png`](storage-logs.png) | Storage & Logs |
| [`debug.png`](debug.png) | Xbox Debug, live sample metrics and a scrollable log tail |
| [`usb-folder-browser.png`](usb-folder-browser.png) | Storage page focused on the existing USB-folder handoff |

## Safe-area and system-picker notes

The runtime reserves 5% at every viewport edge. Launcher cards also stay below
the top hardware badge and above the bottom controller hint bar; the Settings,
Debug, keyboard, and quick-menu layouts use that reserved content rectangle.
The native picker remains the existing Xbox `FolderPicker` with its
`FutureAccessList` grant. `usb-folder-browser.png` is an app-side focus-state
preview of the row that opens it, **not** a redraw, replacement, or capture of
the OS-owned browser. No custom USB browser was introduced.

Regenerate the images from the repository root with:

```sh
python3 -m pip install -r tools/ui-previews/requirements.txt
python3 tools/make-ui-previews.py
```
