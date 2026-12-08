# Bloodborne Xbox 10-foot UI

The launcher is read from a sofa on a television, with a controller and no
pointer. The refreshed screens keep the existing Xbox system folder picker,
make the app's controls easier to scan, and use one measured theme for Home,
settings, the in-game quick menu, and diagnostics.

## Palette and typography

| token | sRGB | role |
| --- | --- | --- |
| `kBackground` | `#0B0B0F` | obsidian canvas |
| `kSurface` | `#16131A` at 96% | card and hint-bar surface |
| `kSurfaceElevated` | `#1F1A1F` at 96% | setting rows and panels |
| `kAccent` | `#F26B75` | crimson words, focus, and progress |
| `kAccentDeep` | `#A81F2B` | selected primary action with ivory text |
| `kAntiqueGold` | `#B69056` | category captions, outlines, and quiet emphasis |
| `kLabel` | `#E8DFCE` | primary text |
| `kSecondary` | `#9E9386` | supporting text |
| `kTertiary` | `#998F82` | disabled/tertiary text |

The values live in `xbox/platform/theme_tokens.h`; `ThemeTokens` is only a set of
named aliases to that palette. Xbox ABXY glyphs retain their familiar colors,
but use dark insets and colored letters rather than low-contrast white-on-color
fills.

The bundled Inter 4.0 Medium atlas is a 1024×1024 R8 texture. HUD geometry uses
a 10 px line-height unit per text scale: the launcher's 2.75 body scale is a
27.5 px line box at 1080p, and 2.15 supporting text is 21.5 px. Scales track the
reference viewport height so 720p, 1080p, and 4K layouts keep the same physical
hierarchy. The test measures the same `Hud::UiTextHeight` used by the renderer.

## Readability checks

### Safe area

`SafeInsetsFor(width, height)` reserves 5% on every edge: 96 px horizontally and
54 px vertically at 1920×1080. Cards, the top hardware badge, the footer, and the
controller hint bar stay inside that area. The hardware badge sits at the top so
it cannot collide with the bottom hint bar. `tests/theme_test.cpp` checks the
safe insets and hint-bar quads at 720p, 1080p, and 4K.

### Contrast

`ContrastRatio` uses WCAG relative luminance and flattens translucent text and
surface colors before measuring. `ThemeContrastPairs()` lists 30 combinations
that the screens actually draw, including selected rows, warning/success badges,
the crimson primary action, and each ABXY glyph on its dark inset. The host test
requires every pair to meet 4.5:1; the lowest current pair is above 4.7:1.

### Controller-first navigation

The seven LB/RB tabs are Home, Display, Audio, QoL, Stability, Storage, and
Debug. Each page has a full category caption (for example, “DISPLAY &
PERFORMANCE” and “XBOX STABILITY & RESOURCE CAPS”), with up to eight rows visible
at once and a position indicator when a list scrolls. A confirms, B backs out,
and the footer uses vector ABXY/LB/RB glyphs rather than mouse-oriented hints.

## Screens and behavior

- **Home:** verified Bloodborne launch, shader precompile, build state, and a
  direct route to Debug.
- **Display & Performance:** frame pacing, render scale, VSync, upscaling,
  shadows, post effects, model detail, and the performance HUD.
- **Audio & Input:** host master gain, radial deadzone, camera sensitivity,
  FOV/distance, and independent invert options.
- **Bloodborne QoL:** intro logos, existing QoL patches, Hunter Name, and the
  existing loose-file overlay.
- **Xbox Stability & Resource Caps:** live `[xbox]` values from `bbxbox.ini` and
  a one-button Series S reset. The reset immediately reapplies the safe CPU
  partition, CP backlog and Present tripwire caps, then restores 30 FPS, 900p,
  synchronized output, and conservative visual effects; it persists the profile.
- **Storage & Logs:** USB folder status, cache and save transfers, and the
  existing folder-selection entry point. `Choose USB Game Folder` still opens
  the Xbox system `FolderPicker`; its `FutureAccessList` grant is persisted. The
  screen refresh does not replace or emulate the OS browser.
- **Debug:** live hardware tier and adapter, `SraKmd_arden`, CPU masks, app RAM,
  the configured CP backlog and active thread count, frame/Present timing,
  queue/mutex breadcrumbs, and a scrollable recent log tail. Hiding telemetry
  does not disable the watchdog.

The launcher draws the same Inter atlas and measured HUD primitives as the
renderer. `docs/ui-previews/` contains 1920×1080 design renders using the shipped
background art and representative sample values; see its README for what is
static and what remains owned by Xbox/WinRT.

## Bloodborne-specific options worth considering next

These are recommendations, not part of the current implementation:

1. **Lamp-route favorites** saved locally for quick travel planning without
   writing to the game's save data.
2. **Local build notes** for weapons, runes, and gem setups, attached to a
   Hunter profile rather than injected into a save.
3. **Optional enlarged item and quest text** for TV-distance readability, with
   an independent HUD scale so it does not change the game's balance.
