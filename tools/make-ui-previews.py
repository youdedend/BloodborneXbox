#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Render deterministic 1080p design previews for the Bloodborne Xbox UI.

These are static design comps, not captures from a running Xbox. The launcher
background and palette are from the package/source, the controls and sample
values mirror the current UI model, and the text uses bundled OFL fonts
(Cinzel for Victorian-Gothic display, Source Sans 3 for body, DejaVu Sans Mono
for logs/hex masks) rather than the app's packed Inter glyph atlas. Real CC0
Kenney Xbox Series controller-button PNG sprites are composited for the hint
bar and controller hints. The native FolderPicker is not redrawn: the USB
preview shows the existing app-side handoff.

Requires Pillow (see tools/ui-previews/requirements.txt):
    python3 -m pip install -r tools/ui-previews/requirements.txt
    python3 tools/make-ui-previews.py
"""

from __future__ import annotations

import math
import os
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs" / "ui-previews"
BACKGROUND = ROOT / "xbox" / "Assets" / "LauncherBackground.png"
ICONS_DIR = ROOT / "xbox" / "Assets" / "icons"
WIDTH, HEIGHT = 1920, 1080
SCALE = 2
CANVAS_SIZE = (WIDTH * SCALE, HEIGHT * SCALE)

BG = (11, 11, 15)
SURFACE = (22, 19, 26)
ELEVATED = (31, 26, 31)
TRACK = (14, 12, 16)
ACTIVE = (45, 26, 29)
ACCENT = (242, 107, 117)
ACCENT_DEEP = (168, 31, 43)
GOLD = (182, 144, 86)
LABEL = (232, 223, 206)
MUTED = (158, 147, 134)
DIM = (153, 143, 130)
POSITIVE = (130, 194, 143)
WARNING = (227, 168, 92)
DIVIDER = (112, 89, 57)
MONO = (198, 190, 178)

# --- Fonts ---------------------------------------------------------------
# Cinzel (OFL) for Victorian-Gothic display: "Bloodborne", tab headers,
# section headings.  Source Sans 3 (OFL) for body text/values.
# DejaVu Sans Mono for logs and hex masks (strictly monospace).
FONT_SERIF_PATHS = [
    os.environ.get("BBX_UI_PREVIEW_SERIF", ""),
    str(ROOT / "xbox" / "Assets" / "fonts" / "cinzel.ttf"),
    "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
]
FONT_SANS_PATHS = [
    os.environ.get("BBX_UI_PREVIEW_SANS", ""),
    str(ROOT / "xbox" / "Assets" / "fonts" / "sourcesans3.ttf"),
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
]
FONT_SANS_BOLD_PATHS = [
    os.environ.get("BBX_UI_PREVIEW_SANS_BOLD", ""),
    str(ROOT / "xbox" / "Assets" / "fonts" / "sourcesans3.ttf"),
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]
FONT_MONO_PATHS = [
    os.environ.get("BBX_UI_PREVIEW_MONO", ""),
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
]


def find_font(paths: list[str]) -> str:
    for path in paths:
        if path and Path(path).is_file():
            return path
    raise SystemExit("No TrueType font found; set BBX_UI_PREVIEW_* to a local font")


FONT_SERIF = find_font(FONT_SERIF_PATHS)
FONT_SANS = find_font(FONT_SANS_PATHS)
FONT_SANS_BOLD = find_font(FONT_SANS_BOLD_PATHS)
FONT_MONO = find_font(FONT_MONO_PATHS)

_FONT_CACHE: dict[tuple[int, str], ImageFont.FreeTypeFont] = {}
_MEASURE_DRAW = ImageDraw.Draw(Image.new("L", (1, 1)))


def font(size: float, style: str = "sans") -> ImageFont.FreeTypeFont:
    px = max(1, int(round(size * SCALE)))
    key = (px, style)
    if key not in _FONT_CACHE:
        if style == "serif":
            _FONT_CACHE[key] = ImageFont.truetype(FONT_SERIF, px)
        elif style == "bold":
            _FONT_CACHE[key] = ImageFont.truetype(FONT_SANS_BOLD, px)
        elif style == "mono":
            _FONT_CACHE[key] = ImageFont.truetype(FONT_MONO, px)
        else:
            _FONT_CACHE[key] = ImageFont.truetype(FONT_SANS, px)
    return _FONT_CACHE[key]


def p(value: float) -> int:
    return int(round(value * SCALE))


def measure(text: str, size: float, style: str = "sans") -> float:
    return _MEASURE_DRAW.textlength(text, font=font(size, style)) / SCALE


def fit(text: str, size: float, max_width: float, style: str = "bold") -> str:
    if max_width <= 0:
        return ""
    if measure(text, size, style) <= max_width:
        return text
    value = text
    while value and measure(value, size, style) > max_width:
        if len(value) > 3:
            value = value[:-4] + "..."
        else:
            value = value[:-1]
    return value


# --- Icons --------------------------------------------------------------
# Real CC0 Kenney Xbox Series "Double" 128x128 PNG sprites.  Loaded once and
# tinted to the theme accent so they read as part of the Bloodborne palette.
_ICON_CACHE: dict[str, Image.Image] = {}


def load_icon(name: str) -> Image.Image:
    if name not in _ICON_CACHE:
        path = ICONS_DIR / f"{name}.png"
        if not path.is_file():
            raise SystemExit(f"Missing Kenney icon: {path}")
        img = Image.open(path).convert("RGBA")
        _ICON_CACHE[name] = img
    return _ICON_CACHE[name]


def tint_icon(name: str, color: tuple[int, int, int]) -> Image.Image:
    """Return a tinted copy of the icon, preserving alpha."""
    base = load_icon(name)
    r, g, b = color
    tinted = Image.new("RGBA", base.size, (0, 0, 0, 0))
    tinted.paste(base, (0, 0), base)
    # Multiply RGB by the tint color, keep alpha
    px = tinted.load()
    for y in range(tinted.height):
        for x in range(tinted.width):
            a = px[x, y][3]
            if a == 0:
                continue
            nr = (px[x, y][0] * r) // 255
            ng = (px[x, y][1] * g) // 255
            nb = (px[x, y][2] * b) // 255
            px[x, y] = (nr, ng, nb, a)
    return tinted


def icon(screen: Image.Image, x: float, y: float, name: str, size: float = 24,
         tint: tuple[int, int, int] | None = None) -> float:
    """Composite a real Kenney PNG icon at (x, y) scaled to `size` px.

    Returns the width actually rendered.  Wide glyphs (menu/view/lb/rb) get
    ~1.45x width so they are not squished into circles.
    """
    base = load_icon(name)
    # Wide glyphs: give them extra horizontal room
    wide = name in ("xbox_menu", "xbox_view", "xbox_lb", "xbox_rb", "xbox_ls", "xbox_rs")
    w = size * 1.45 if wide else size
    h = size
    img = base.resize((p(w), p(h)), Image.Resampling.LANCZOS)
    if tint is not None:
        img = tint_icon(name, tint).resize((p(w), p(h)), Image.Resampling.LANCZOS)
    screen.alpha_composite(img, (p(x), p(y)))
    return w


# --- Drawing primitives -------------------------------------------------
def new_screen() -> Image.Image:
    source = Image.open(BACKGROUND).convert("RGB")
    if source.size != (3840, 2160):
        source = source.resize((3840, 2160), Image.Resampling.LANCZOS)
    screen = source.convert("RGBA")
    scrim = Image.new("RGBA", screen.size, (0, 0, 0, 87))
    screen.alpha_composite(scrim)
    return screen


def rounded(screen: Image.Image, box: tuple[float, float, float, float], radius: float,
            fill: tuple[int, int, int, int], outline: tuple[int, int, int, int] | None = None,
            outline_width: float = 1.0) -> None:
    x0, y0, x1, y1 = (p(v) for v in box)
    pad = max(2, p(outline_width) + 1) if outline else 1
    origin_x, origin_y = max(0, x0 - pad), max(0, y0 - pad)
    end_x, end_y = min(screen.width, x1 + pad), min(screen.height, y1 + pad)
    if end_x <= origin_x or end_y <= origin_y:
        return
    layer = Image.new("RGBA", (end_x - origin_x, end_y - origin_y), (0, 0, 0, 0))
    draw = ImageDraw.Draw(layer)
    coords = (x0 - origin_x, y0 - origin_y, x1 - origin_x, y1 - origin_y)
    draw.rounded_rectangle(coords, radius=p(radius), fill=fill, outline=outline,
                           width=max(1, p(outline_width)) if outline else 1)
    screen.alpha_composite(layer, (origin_x, origin_y))


def text(screen: Image.Image, x: float, y: float, value: str, size: float,
         color: tuple[int, int, int], style: str = "sans",
         anchor: str = "lt") -> None:
    if not value:
        return
    draw = ImageDraw.Draw(screen)
    draw.text((p(x), p(y)), value, font=font(size, style), fill=(*color, 255), anchor=anchor)


def text_center(screen: Image.Image, cx: float, cy: float, value: str, size: float,
                color: tuple[int, int, int], style: str = "sans") -> None:
    text(screen, cx, cy, value, size, color, style, "mm")


def panel(screen: Image.Image, x: float, y: float, w: float, h: float,
          radius: float = 20.0, fill: tuple[int, int, int] = SURFACE,
          border: bool = True) -> None:
    # Match Hud::GlassCard: one thin antique-gold outline and one high-opacity
    # interior, with no invented second shadow or dark veil around the card.
    if border:
        rounded(screen, (x, y, x + w, y + h), radius,
                (*GOLD, 133))
        inset = 4.0
    else:
        inset = 0.0
    rounded(screen, (x + inset, y + inset, x + w - inset, y + h - inset),
            max(0.0, radius - inset), (*fill, 245))
    if border and w > 80:
        rounded(screen, (x + radius, y + 4, x + w - radius, y + 6), 1.0,
                (255, 230, 190, 40))


def pill(screen: Image.Image, x: float, y: float, value: str, size: float,
         fg: tuple[int, int, int], bg: tuple[int, int, int],
         max_width: float | None = None) -> float:
    label = fit(value, size, max_width - 18 if max_width is not None else 10000, "bold")
    w = measure(label, size, "bold") + 20
    h = size + 12
    rounded(screen, (x, y, x + w, y + h), h / 2, (*bg, 245))
    text_center(screen, x + w / 2, y + h / 2, label, size, fg, "bold")
    return w


def chevron_right(screen: Image.Image, x: float, y: float, size: float,
                  color: tuple[int, int, int]) -> None:
    draw = ImageDraw.Draw(screen)
    points = [(p(x), p(y)), (p(x + size * 0.52), p(y + size * 0.5)),
              (p(x), p(y + size))]
    draw.line(points, fill=(*color, 255), width=max(2, p(size * 0.18)), joint="curve")


def button_icon(screen: Image.Image, x: float, y: float, name: str,
                size: float = 24) -> float:
    """Draw a real Kenney Xbox Series PNG icon for a controller button.

    Wide glyphs (menu/view/lb/rb/ls/rs) get ~1.45x width so they are not
    squished into circles.
    """
    return icon(screen, x, y, name, size)


def safe_base(screen: Image.Image) -> None:
    # D3d12Session::BuildReportHud's status badge: all geometry is inside the
    # strict 5% TV safe area and reserved from the launcher card below.
    y = 54 + 15.75
    label = "Xbox Series S  |  D3D12 SM 6.4  |  1080p SDR"
    size = 22.5
    w = measure(label, size, "bold") + 40
    x = (WIDTH - w) / 2
    rounded(screen, (x, y, x + w, y + 45), 22, (*SURFACE, 245))
    rounded(screen, (x + 22, y, x + w - 22, y + 1), 0.5, (*GOLD, 80))
    text_center(screen, WIDTH / 2, y + 22.5, label, size, MUTED, "bold")


def tab_bar(screen: Image.Image, x: float, y: float, width: float,
            active: int, size: float = 18.0) -> float:
    labels = ["Home", "Display", "Audio", "QoL", "Stability", "Storage", "Debug"]
    h = 30.0
    rounded(screen, (x, y, x + width, y + h), 10, (*TRACK, 245))
    inset = 3.0
    tab_w = (width - inset * 2) / len(labels)
    for i, label in enumerate(labels):
        tx = x + inset + i * tab_w
        if i == active:
            rounded(screen, (tx, y + inset, tx + tab_w, y + h - inset), 7, (*ACTIVE, 250))
            rounded(screen, (tx + 14, y + h - 5, tx + tab_w - 14, y + h - 3), 1,
                    (*ACCENT, 255))
        # Tab headers use the Victorian-Gothic serif
        text_center(screen, tx + tab_w / 2, y + h / 2 - 1, label, size,
                    LABEL if i == active else MUTED, "serif" if i == active else "sans")
    return h


def controller_hint(screen: Image.Image, x: float, y: float, icon_name: str,
                    caption: str) -> float:
    """A controller hint: real Kenney PNG icon + label."""
    glyph_w = button_icon(screen, x, y, icon_name, 24)
    text(screen, x + glyph_w + 7, y + 2, caption, 18, MUTED)
    return x + glyph_w + 7 + measure(caption, 18) + 18


def hint_bar(screen: Image.Image) -> None:
    """The single clean bottom Xbox hint bar with real button icons.

    This is the ONLY hint bar on the screen — no duplicate inside the card.
    Uses real Kenney Xbox Series PNG sprites and LS + RS naming.
    """
    safe_x, safe_w = 96, 1728
    size = 21.5
    height = 45.15
    y = HEIGHT - 54 - height
    rounded(screen, (safe_x, y, safe_x + safe_w, y + height), height / 2,
            (*SURFACE, 245))
    rounded(screen, (safe_x + height / 2, y, safe_x + safe_w - height / 2, y + 1),
            0.5, (*GOLD, 115))

    # Real Kenney icons + labels, centered
    bar_y = y + (height - 24) / 2
    cx = WIDTH / 2

    # Compute total width to center
    items = [
        ("xbox_a", "Select"),
        ("xbox_b", "Back"),
        ("xbox_menu", "Tabs"),
        ("xbox_view", "Detail"),
        ("xbox_ls", "LS + RS"),
        ("xbox_rs", "Quick Menu"),
    ]
    spacing = 28.0
    total_w = 0
    for name, label in items:
        glyph_w = 24 * (1.45 if name in ("xbox_menu", "xbox_view", "xbox_ls", "xbox_rs") else 1.0)
        total_w += glyph_w + 7 + measure(label, 18) + spacing
    total_w -= spacing

    x = cx - total_w / 2
    for name, label in items:
        glyph_w = button_icon(screen, x, bar_y, name, 24)
        text(screen, x + glyph_w + 7, bar_y + 2, label, 18, MUTED)
        x += glyph_w + 7 + measure(label, 18) + spacing


def fit_row(screen: Image.Image, x: float, y: float, w: float, h: float,
            label: str, value: str = "", selected: bool = False,
            toggle: bool = False, primary: bool = False, disabled: bool = False) -> None:
    if selected:
        fill = ACCENT_DEEP if primary else (ACCENT[0], ACCENT[1], ACCENT[2])
        alpha = 255 if primary else 56
        rounded(screen, (x + 5, y + 2, x + w - 5, y + h - 2), 9, (*fill, alpha))
    else:
        rounded(screen, (x + 18, y, x + w - 18, y + 1), 0.5, (*DIVIDER, 70))
    color = DIM if disabled else LABEL
    yy = y + (h - 28) / 2 - 1
    left = x + 20
    right = x + w - 20
    if value:
        if toggle:
            max_label = right - left - 54
            text(screen, left, yy, fit(label, 27.5, max_label, "bold"), 27.5, color, "bold")
            sw_h, sw_w = 24, 42
            sx, sy = right - sw_w, y + (h - sw_h) / 2
            on = value.lower() in ("on", "true", "yes")
            rounded(screen, (sx, sy, sx + sw_w, sy + sw_h), 12,
                    (*((ACCENT if on else MUTED)), 210))
            rounded(screen, (sx + (sw_w - 18 if on else 3), sy + 3,
                             sx + (sw_w - 3 if on else 18), sy + sw_h - 3), 9,
                    (*LABEL, 255))
        else:
            has_chevron = not disabled
            chevron_w = 12 if has_chevron else 0
            value_right = right - chevron_w - (9 if has_chevron else 0)
            value = fit(value, 27.5, (right - left) * 0.48, "bold")
            value_w = measure(value, 27.5, "bold")
            name_limit = value_right - value_w - left - 12
            text(screen, left, yy, fit(label, 27.5, name_limit, "bold"), 27.5, color, "bold")
            text(screen, value_right - value_w, yy, value, 27.5,
                 LABEL if selected else MUTED, "bold")
            if has_chevron:
                chevron_right(screen, right - chevron_w, y + (h - chevron_w) / 2,
                              chevron_w, ACCENT if selected else DIM)
    elif primary and selected:
        text(screen, left, yy, fit(label, 27.5, w - 140, "bold"), 27.5, LABEL, "bold")
        button_icon(screen, right - 80, y + (h - 22) / 2, "xbox_a", 22)
        text(screen, right - 50, yy + 3, "Run", 20, LABEL, "bold")
    else:
        has_chevron = not disabled and not selected
        chev_w = 12 if has_chevron else 0
        text(screen, left, yy, fit(label, 27.5, right - left - chev_w - 12, "bold"),
             27.5, color, "bold")
        if selected:
            button_icon(screen, right - 24, y + (h - 24) / 2, "xbox_a", 24)
        elif has_chevron:
            chevron_right(screen, right - chev_w, y + (h - chev_w) / 2, chev_w, DIM)


def launcher_screen(active: int, section: str, rows: list[dict[str, object]],
                    selected: int = 0, hint: str = "",
                    screen_title: str = "Bloodborne", stages: str = "1,284 SHADERS",
                    position: str = "") -> Image.Image:
    screen = new_screen()
    safe_base(screen)
    u = 1.0
    card_w = 1260.0
    # Generous padding >= 20-24px inside the card
    pad_x, pad_y = 34.0, 28.0
    inner_w = card_w - pad_x * 2
    row_h = 45.5
    list_h = row_h * len(rows) + 8
    hint_lines = 1 if hint else 0
    header_h, tab_h, section_h = 62.0, 30.0, 24.0
    footer_h = 32.0
    card_h = (pad_y * 2 + header_h + tab_h + 7 + section_h + list_h + 14
              + hint_lines * 28 + footer_h + 12)
    # Reserve the hardware bar and the bottom controller hint bar just like the
    # runtime's SafeContentRectFor(1920,1080,45.15+8,72.75).
    content_top = 54 + 72.75
    content_bottom = 1080 - 54 - 45.15 - 8
    content_h = content_bottom - content_top
    card_h = min(card_h, content_h)
    x = (WIDTH - card_w) / 2
    y = content_top + (content_h - card_h) / 2
    panel(screen, x, y, card_w, card_h, 22)
    inner_x = x + pad_x
    yy = y + pad_y
    # "Bloodborne" uses the Victorian-Gothic Cinzel serif
    text(screen, inner_x, yy, screen_title, 42, LABEL, "serif")
    chip_y = yy + 2
    version_w = measure("v1.09", 18, "bold") + 20
    stage_w = measure(stages, 18, "bold") + 20
    pill(screen, inner_x + inner_w - version_w, chip_y, "v1.09", 18, ACCENT, ACTIVE)
    pill(screen, inner_x + inner_w - version_w - stage_w - 8, chip_y,
         stages, 18, POSITIVE, (25, 44, 32))
    yy += header_h
    yy += tab_bar(screen, inner_x, yy, inner_w, active)
    yy += 7
    # Section heading uses the serif
    text(screen, inner_x + 4, yy, section.upper(), 18, GOLD, "serif")
    yy += section_h
    list_x, list_y = inner_x, yy
    rounded(screen, (list_x, list_y, list_x + inner_w, list_y + list_h), 14,
            (*ELEVATED, 245))
    for i, item in enumerate(rows):
        fit_row(screen, list_x, list_y + 4 + i * row_h, inner_w, row_h,
                str(item.get("label", "")), str(item.get("value", "")),
                selected=i == selected, toggle=bool(item.get("toggle", False)),
                primary=bool(item.get("primary", False)), disabled=bool(item.get("disabled", False)))
    yy = list_y + list_h + 12
    if hint:
        text(screen, inner_x + 4, yy, fit(hint, 21.5, inner_w - 8), 21.5, MUTED)
        yy += 28
    yy += 3
    rounded(screen, (inner_x, yy, inner_x + inner_w, yy + 1), 0.5, (*GOLD, 65))
    yy += 8
    # Footer hints inside the card use real Kenney icons
    hx = inner_x + 4
    hx = controller_hint(screen, hx, yy, "xbox_a", "Select")
    hx = controller_hint(screen, hx, yy, "xbox_b", "Back")
    hx = controller_hint(screen, hx, yy, "xbox_lb", "Previous tab")
    controller_hint(screen, hx, yy, "xbox_rb", "Next tab")
    if position:
        text(screen, inner_x + inner_w - measure(position, 17, "bold") - 4,
             y + card_h - pad_y - 20, position, 17, DIM, "bold")
    # EXACTLY ONE bottom hint bar — no duplicate inside the card
    hint_bar(screen)
    return screen


def debug_screen() -> Image.Image:
    screen = new_screen()
    safe_base(screen)
    u = 1.0
    card_w, pad_x, pad_y = 1500.0, 34.0, 24.0
    header_h, tab_h = 60.0, 32.0
    metric_h, row_h, log_h = 26.5, 37.5, 23.5
    visible_logs = 7
    card_h = (pad_y * 2 + header_h + tab_h + 22 + metric_h * 6 + row_h * 6
              + log_h * visible_logs + 92)
    top_res, bottom_res = 72.75, 45.15 + 8
    content_top, content_bottom = 54 + top_res, HEIGHT - 54 - bottom_res
    content_h = content_bottom - content_top
    card_h = min(card_h, content_h)
    x, y = (WIDTH - card_w) / 2, content_top + (content_h - card_h) / 2
    panel(screen, x, y, card_w, card_h, 20)
    inner_x, inner_w = x + pad_x, card_w - 2 * pad_x
    yy = y + pad_y
    # Debug heading uses the serif
    text(screen, inner_x, yy, "Xbox Debug", 42, LABEL, "serif")
    pill(screen, inner_x + inner_w - 118, yy + 3, "LAUNCHER", 18, ACCENT, ACTIVE)
    yy += header_h
    yy += tab_bar(screen, inner_x, yy, inner_w, 6)
    yy += 12

    half = inner_w / 2
    metrics = [
        ("Hardware tier: Xbox Series S", "GPU: AMD custom RDNA 2"),
        ("Driver: SraKmd_arden", "CPU masks: process 0x3c / system 0xff"),
        ("RAM: 3,268 / 5,120 MiB", "CP backlog: 1 / 2"),
        ("Guest threads: 9 named / 46 total", "FPS 30.0 | frame 33.3 ms | presents 18,204"),
        ("Present call 0.82 ms | abort cap 1,800 ms", "D3D12 phase: idle | mutex none"),
        ("Submit: queue 0 waited 1.2 ms", "QMU: no active owner"),
    ]
    for left, right in metrics:
        text(screen, inner_x + 4, yy, fit(left, 21.5, half - 8), 21.5, MUTED)
        text(screen, inner_x + half, yy, fit(right, 21.5, half - 8), 21.5, MUTED)
        yy += metric_h
    yy += 4

    actions = [
        ("Live Telemetry", "On", True),
        ("Verbose Logging", "Off", True),
        ("Next-Boot Safe Mode", "Off", True),
        ("Flush Logs Now", "", False),
        ("Export Diagnostics to USB", "", False),
        ("Run Memory Self-Test", "", False),
    ]
    action_h = row_h * len(actions) + 4
    rounded(screen, (inner_x, yy, inner_x + inner_w, yy + action_h), 12, (*ELEVATED, 245))
    for i, (label, value, toggle) in enumerate(actions):
        fit_row(screen, inner_x, yy + 2 + i * row_h, inner_w, row_h, label, value,
                selected=False, toggle=toggle)
    yy += action_h + 8
    # Section heading uses the serif
    text(screen, inner_x + 4, yy, "RECENT LOADER / ERROR LOG", 18, GOLD, "serif")
    yy += 21
    log_lines = [
        "[INFO] d3d12: output plan Xbox Series S 1920x1080 SDR",
        "[INFO] cache: validated manifest for 1,284 shader stages",
        "[INFO] guest: worker pool online; process affinity 0x3c",
        "[INFO] present: flip-discard path; VRR available",
        "[WARN] storage: transient USB read retried; no data was lost",
        "[INFO] storage: FutureAccessList folder grant restored",
        "[INFO] watch: 33.3 ms frame; command backlog 1 of 2",
    ]
    # Logs use monospace
    for line in log_lines:
        text(screen, inner_x + 4, yy, fit(line, 21.5, inner_w - 8, "mono"), 21.5, DIM, "mono")
        yy += log_h
    yy += 4
    rounded(screen, (inner_x, yy, inner_x + inner_w, yy + 1), 0.5, (*GOLD, 65))
    yy += 8
    hx = inner_x + 4
    hx = controller_hint(screen, hx, yy, "xbox_a", "Run / Toggle")
    controller_hint(screen, hx, yy, "xbox_b", "Back")
    # EXACTLY ONE bottom hint bar
    hint_bar(screen)
    return screen


def downsample(screen: Image.Image) -> Image.Image:
    return screen.convert("RGB").resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS)


def save_screen(name: str, screen: Image.Image) -> Image.Image:
    OUT.mkdir(parents=True, exist_ok=True)
    out = downsample(screen)
    out.save(OUT / name, format="PNG", optimize=True, compress_level=9)
    return out


def build_contact_sheet(screens: list[tuple[str, Image.Image]]) -> None:
    thumb_w, thumb_h = 480, 270
    margin, gap = 32, 20
    heading_h, label_h = 76, 34
    cols, rows = 4, math.ceil(len(screens) / 4)
    sheet_w = margin * 2 + cols * thumb_w + (cols - 1) * gap
    sheet_h = margin + heading_h + rows * (thumb_h + label_h + gap) + margin
    sheet = Image.new("RGB", (sheet_w, sheet_h), BG)
    d = ImageDraw.Draw(sheet)
    # Contact-sheet heading uses the Victorian-Gothic serif
    d.text((margin, 20), "BLOODBORNE XBOX  |  GATE 2 UI PREVIEWS",
           font=ImageFont.truetype(FONT_SERIF, 30), fill=LABEL)
    d.text((margin, 53), "10-foot screens · 5% safe-area layout · static 1080p design comps",
           font=ImageFont.truetype(FONT_SANS, 16), fill=MUTED)
    for i, (label, image) in enumerate(screens):
        row, col = divmod(i, cols)
        x = margin + col * (thumb_w + gap)
        y = margin + heading_h + row * (thumb_h + label_h + gap)
        thumb = image.resize((thumb_w, thumb_h), Image.Resampling.LANCZOS)
        sheet.paste(thumb, (x, y))
        d.rounded_rectangle((x, y, x + thumb_w - 1, y + thumb_h - 1), radius=7,
                            outline=GOLD, width=1)
        d.text((x + 2, y + thumb_h + 6), label,
               font=ImageFont.truetype(FONT_SERIF, 17), fill=LABEL)
    OUT.mkdir(parents=True, exist_ok=True)
    sheet.save(OUT / "contact-sheet.png", format="PNG", optimize=True, compress_level=9)


def main() -> None:
    specs: list[tuple[str, Image.Image]] = []

    home_rows = [
        {"label": "Play Bloodborne", "primary": True},
        {"label": "Precompile Shaders"},
        {"label": "Open Xbox Debug Menu"},
        {"label": "Quit"},
    ]
    specs.append(("Home", save_screen("home.png", launcher_screen(
        0, "Home / Hunter's Dream", home_rows, 0,
        "Launch the verified Bloodborne v1.09 layout on Xbox Series X|S"))))

    display_rows = [
        {"label": "Frame Rate", "value": "30 FPS"},
        {"label": "Render Resolution", "value": "1080p"},
        {"label": "VSync", "value": "On", "toggle": True},
        {"label": "Upscaling", "value": "FSR Sharp"},
        {"label": "Performance Mode", "value": "Off", "toggle": True},
        {"label": "Shadow Quality", "value": "Default"},
        {"label": "Dynamic Shadows", "value": "On", "toggle": True},
        {"label": "Ambient Occlusion", "value": "On", "toggle": True},
    ]
    specs.append(("Display & Performance", save_screen("display-performance.png", launcher_screen(
        1, "Display & Performance", display_rows, 1,
        "Internal resolution is upscaled to the television output", position="1-8 / 14"))))

    audio_rows = [
        {"label": "Master Volume", "value": "100%"},
        {"label": "Stick Deadzone", "value": "10%"},
        {"label": "Camera Sensitivity", "value": "100%"},
        {"label": "Camera FOV", "value": "100%"},
        {"label": "Camera Distance", "value": "100%"},
        {"label": "Invert Camera X", "value": "Off", "toggle": True},
        {"label": "Invert Camera Y", "value": "Off", "toggle": True},
    ]
    specs.append(("Audio & Input", save_screen("audio-input.png", launcher_screen(
        2, "Audio & Input", audio_rows, 0,
        "Right-stick camera response and independent invert options"))))

    qol_rows = [
        {"label": "Skip Intro Logos", "value": "On", "toggle": True},
        {"label": "Quality-of-Life Patches", "value": "On", "toggle": True},
        {"label": "Hunter Name", "value": "Hunter"},
        {"label": "Mods Overlay", "value": "On", "toggle": True},
    ]
    specs.append(("Bloodborne QoL", save_screen("bloodborne-qol.png", launcher_screen(
        3, "Bloodborne Quality of Life", qol_rows, 2,
        "Set the preferred name used by Bloodborne and the character-entry prompt"))))

    stability_rows = [
        {"label": "guest_max_cores", "value": "4", "disabled": True},
        {"label": "reserve_os_cores", "value": "2", "disabled": True},
        {"label": "max_cp_backlog", "value": "2", "disabled": True},
        {"label": "max_present_ms_abort", "value": "1800 ms", "disabled": True},
        {"label": "Reset to Safe Series S Defaults"},
    ]
    specs.append(("Xbox Stability & Resource Caps", save_screen("stability-resource-caps.png", launcher_screen(
        4, "Xbox Stability & Resource Caps", stability_rows, 4,
        "Applies CPU, command-queue and Present caps immediately; restores 30 FPS / 900p"))))

    storage_rows = [
        {"label": "USB Folder", "value": "Selected", "disabled": True},
        {"label": "Choose USB Game Folder"},
        {"label": "Use 1.09 Update", "value": "On", "toggle": True},
        {"label": "Shader Bake", "value": "Ready · 1,284 stages", "disabled": True},
        {"label": "Logs", "value": "LocalState + USB mirror", "disabled": True},
        {"label": "Wi-Fi Log Server", "value": "Unavailable", "disabled": True},
        {"label": "Next-Boot Safe Mode", "value": "Off", "disabled": True},
        {"label": "Auto-Backup Saves", "value": "On", "toggle": True},
    ]
    specs.append(("Storage & Logs", save_screen("storage-logs.png", launcher_screen(
        5, "Storage & Logs", storage_rows, 1,
        "Opens the existing Xbox system FolderPicker; its FutureAccessList grant is remembered",
        position="1-8 / 12"))))

    specs.append(("Xbox Debug", save_screen("debug.png", debug_screen())))
    specs.append(("USB Folder Browser · native handoff", save_screen(
        "usb-folder-browser.png", launcher_screen(
            5, "Storage & Logs", storage_rows, 1,
            "A opens the existing Xbox system FolderPicker. The OS owns the browser UI.",
            position="1-8 / 12"))))

    build_contact_sheet(specs)
    print(f"Wrote {len(specs)} 1920x1080 screen previews and contact-sheet.png to {OUT.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
