# Design: the 10-foot UI

The launcher is read at 2.5 m, on a TV, in a dark room, with a controller and no
cursor. That is a different design problem from a desktop menu, and the way it
fails is quiet: nothing crashes, the player simply cannot read the row that says
what the stick deadzone is. So the numbers are tokens
(`xbox/platform/theme_tokens.h`), the rules are measured
(`tests/theme_test.cpp`), and this page is the reasoning behind both.

## The tokens

| token | value (sRGB) | used for |
| --- | --- | --- |
| `kBackground` | `0.035, 0.035, 0.043` | the void behind every sheet |
| `kSurface` | `0.110, 0.110, 0.118` @ 94% | launcher card, hint bar |
| `kSurfaceElevated` | `0.165, 0.165, 0.176` @ 88% | rows, keys, the controller-lost card |
| `kSegmentTrack` | `0.075, 0.075, 0.084` @ 94% | unselected segment, progress track |
| `kLabel` | `0.961, 0.961, 0.969` | primary text |
| `kSecondary` | `0.600, 0.600, 0.624` | supporting text, hints |
| `kTertiary` | `0.580, 0.580, 0.605` | quiet text (was 0.42 — see below) |
| `kAccent` | `0.039, 0.518, 1.000` | filled controls, selection |
| `kAccentText` | `0.250, 0.620, 1.000` | blue *words* (links, "current") |
| `kPositive` / `kWarning` / `kDanger` | green / amber / red | state, never decoration |

The palette is the game's own: cold ash, dried blood, candle amber on a near-black
ground. A default ImGui grey sheet is the thing that makes a port feel like a
debug build, and it is also worse to read: 0.13 grey surfaces under 0.5 grey text
is about 3:1.

## The three rules, and how each is checked

### 1. Safe margins: 5% of each edge

`SafeInsetsFor(width, height)` returns 96 px left/right and 54 px top/bottom at
1920×1080, 192/108 at 4K. TVs still ship with overscan, and Dev Mode's
`ApplicationViewBoundsMode::UseCoreWindow` removes the *window* crop but not the
panel's. Everything that must be read lives inside the inset: the launcher card,
the hint bar, the controller-lost card. The HUD exposes it as
`Hud::SafeArea()`, and `tests/theme_test.cpp` asserts that every quad the hint bar
emits is inside it at 720p, 1080p and 4K.

### 2. Body text: at least 26 px em at 1080p

The glyph atlas is drawn by **cap height**: `Hud::UiTextHeight(scale)` is
`7 × scale`, and Inter 4.0's cap height is 0.727 em, so a scale renders at
`7 × scale / 0.727` px em. The launcher's body scale is `2.75 × u` (`u = 1` at
1080p), which is 26.5 px — above the floor, not by luck but because the token
`kMinBodyEmPxAt1080 = 26` and its test compute the same number. Supporting text
has its own floor (18 px) and is never the only place information lives.

### 3. Contrast: 4.5:1 for every text pair

WCAG AA for body text, computed over **composited alpha**: the panels are 88–94%
opaque, so a ratio measured against the wrong background is a number about a
colour nobody sees. `ContrastRatio(text, background)` flattens the text onto the
surface first, then applies the WCAG relative-luminance formula.

Two pairs failed when the table was first written, and both are fixed rather than
documented:

* `kTertiary` at 0.42 was **3.75:1** on the background and 4.44:1 on the elevated
  surface. It is now 0.58: 6.6:1 and 5.0:1.
* The system blue used for filled controls is **3.9:1** on an elevated surface —
  fine as a shape, not as a word. Text gets `kAccentText` (7.2:1 on the
  background, 5.4:1 elevated); the fill keeps the deeper blue.

`ThemeContrastPairs()` lists the twelve pairs the UI actually draws, and the test
walks all twelve. Adding a text colour without checking it is the only way to
ship an unreadable one.

## The button hint bar

`Hud::HintBar(hints, scale)` draws a pill on the bottom safe edge, centred, in the
surface colour, with the controller hints in supporting text. It truncates rather
than overflowing: a hint cut off at the safe edge is a hint that disappears under
overscan, which is worse than one that says less. It is drawn for the launcher
(where the buttons *are* the manual) and not over the running game, where a hint
bar is furniture on top of Bloodborne's own HUD.

## Input feel

* **Radial deadzone, not axial.** `ApplyRadialStickDeadzone`
  (`xbox/platform/ux.{h,cpp}`) scales the stick vector by its magnitude: circular,
  direction-preserving, no "plus"-shaped snapping at 45°, and no deadzone jump at
  the edge. The player's `[controls] stick_deadzone_percent` (0–20%) is the inner
  radius; there is no per-axis variant to drift out of sync with it.
* **Impulse triggers.** `LeftTrigger`/`RightTrigger` are read as analog
  (`s.l2`/`s.r2`) and pass a threshold before the digital bit is set, so a
  trigger pull is a range, not a switch.
* **Controller disconnect.** With no pad left and the guest running, the HLE's pad
  input is suppressed (re-asserted every frame, because the IME and quick menu
  write the same flag) and a card says so on the TV. The game's own threads keep
  running — a port cannot pause a title that does not expose a pause — but nothing
  moves on a stick that no longer exists.
* **Hardware tier.** `GetGamingDeviceModelInformation` decides Series S vs X
  (`ConsoleCapsFor`), which is what picks the default internal render resolution:
  a Series S starts at 900p upscaled, a Series X at native. Guessing here costs
  either image quality or frame rate on the console the player actually owns.

## What is deliberately not here

No animation curves longer than a frame's worth of state change, no parallax, no
pointer. A 10-foot menu is legible text, a visible selection, and the four buttons
written at the bottom; everything else is a way to lose the player between the
sofa and the screen.
