#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate xbox/platform/ui_icon_atlas.h from the CC0 Kenney Xbox Series
controller-button PNGs in xbox/Assets/icons/.

The overlay shader (overlay.hlsl) samples coverage from a single R8_UNORM
texture and tints via vertex colour.  The Kenney PNGs are converted to alpha
masks (coverage) and packed into a 1024x1024 atlas in the same RLE format as
ui_font_atlas.h, so the launcher can draw real Xbox Series button sprites
without a second texture or shader change.

Wide glyphs (menu/view/lb/rb/ls/rs) get extra horizontal slots so they are not
squished into circles at draw time.
"""

from __future__ import annotations

import struct
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
ICONS_DIR = ROOT / "xbox" / "Assets" / "icons"
OUT = ROOT / "xbox" / "platform" / "ui_icon_atlas.h"

ATLAS_W = 1024
ATLAS_H = 1024
SLOT = 128  # each icon slot is 128x128 (source resolution)

# Icons that need extra horizontal room (wide glyphs)
WIDE = {"xbox_menu", "xbox_view", "xbox_lb", "xbox_rb", "xbox_ls", "xbox_rs"}

ICONS = [
    "xbox_a", "xbox_b", "xbox_x", "xbox_y",
    "xbox_lb", "xbox_rb",
    "xbox_dpad",
    "xbox_view", "xbox_menu",
    "xbox_ls", "xbox_rs",
]


def pack_atlas(icons: list[str]) -> tuple[bytearray, dict[str, tuple[float, float, float, float]]]:
    """Pack icon alpha masks into the atlas. Returns (pixel_data, uv_map)."""
    atlas = bytearray(ATLAS_W * ATLAS_H)
    uv_map: dict[str, tuple[float, float, float, float]] = {}

    col = 0
    row = 0
    for name in icons:
        path = ICONS_DIR / f"{name}.png"
        if not path.is_file():
            raise SystemExit(f"Missing icon: {path}")
        img = Image.open(path).convert("RGBA")
        # Use alpha channel as coverage (0-255 -> 0-1 in the atlas)
        alpha = img.split()[3]
        px = alpha.load()

        # Wide glyphs get 2 slots horizontally
        w_slots = 2 if name in WIDE else 1
        h_slots = 1

        # Check if the icon fits in the current row; if not, wrap to the next row.
        if col * SLOT + SLOT * w_slots > ATLAS_W:
            col = 0
            row += 1
        if row * SLOT + SLOT > ATLAS_H:
            raise SystemExit("Icon atlas overflow")

        x0 = col * SLOT
        y0 = row * SLOT
        x1 = x0 + SLOT * w_slots
        y1 = y0 + SLOT

        for y in range(SLOT):
            for x in range(SLOT):
                v = px[x, y]
                atlas[(y0 + y) * ATLAS_W + (x0 + x)] = v

        # For wide glyphs, copy the alpha into the second slot as well
        if w_slots == 2:
            for y in range(SLOT):
                for x in range(SLOT):
                    v = px[x, y]
                    atlas[(y0 + y) * ATLAS_W + (x0 + SLOT + x)] = v

        # UV coordinates: normalized to atlas
        u0 = x0 / ATLAS_W
        v0 = y0 / ATLAS_H
        u1 = x1 / ATLAS_W
        v1 = y1 / ATLAS_H
        uv_map[name] = (u0, v0, u1, v1)

        col += w_slots

    return atlas, uv_map


def rle_encode(data: bytes) -> list[int]:
    """RLE encode: tags < 128 mean (tag+1) repeats of the next byte;
    tags >= 127 mean (tag-127) literal bytes follow."""
    out: list[int] = []
    i = 0
    n = len(data)
    while i < n:
        v = data[i]
        j = i + 1
        while j < n and data[j] == v and j - i < 127:
            j += 1
        run = j - i
        if run >= 3:
            out.append(run - 1)
            out.append(v)
            i = j
        else:
            lit_start = i
            while i < n:
                v2 = data[i]
                j2 = i + 1
                while j2 < n and data[j2] == v2 and j2 - i < 127:
                    j2 += 1
                run2 = j2 - i
                if run2 >= 3:
                    break
                i += 1
                if i - lit_start >= 127:
                    break
            lit_len = i - lit_start
            if lit_len > 0:
                out.append(127 + lit_len)
                out.extend(data[lit_start:i])
    return out


def main() -> None:
    atlas, uv_map = pack_atlas(ICONS)
    rle = rle_encode(bytes(atlas))

    lines: list[str] = []
    lines.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    lines.append("// Auto-generated high-DPI anti-aliased R8_UNORM icon atlas for the")
    lines.append("// Bloodborne Xbox UI controller-button sprites.")
    lines.append("//")
    lines.append("// Source: CC0 Kenney Input Prompts — Xbox Series (Double 128x128).")
    lines.append("// Each icon's alpha channel is stored as coverage; the overlay shader")
    lines.append("// (overlay.hlsl) tints it via the vertex colour, so the launcher draws")
    lines.append("// real Xbox Series button sprites with no second texture or shader.")
    lines.append("//")
    lines.append("// Wide glyphs (menu/view/lb/rb/ls/rs) occupy two 128px slots so they are")
    lines.append("// not squished into circles at draw time.")
    lines.append("#pragma once")
    lines.append("")
    lines.append("#include <cstddef>")
    lines.append("#include <cstdint>")
    lines.append("#include <vector>")
    lines.append("")
    lines.append("namespace bbx::platform {")
    lines.append("")
    lines.append(f"inline constexpr std::uint32_t kUiIconAtlasW = {ATLAS_W};")
    lines.append(f"inline constexpr std::uint32_t kUiIconAtlasH = {ATLAS_H};")
    lines.append("")
    lines.append("// UV rect (u0, v0, u1, v1) for each icon in the atlas.")
    lines.append("struct UiIconRect {")
    lines.append("    float u0, v0, u1, v1;")
    lines.append("};")
    lines.append("")

    # Emit icon rects
    for name in ICONS:
        u0, v0, u1, v1 = uv_map[name]
        lines.append(f"inline constexpr UiIconRect kUiIcon_{name} = "
                     f"{{ {u0:.6f}f, {v0:.6f}f, {u1:.6f}f, {v1:.6f}f }};")
    lines.append("")

    # Emit RLE array
    lines.append("inline constexpr std::uint8_t kUiIconAtlasRle[] = {")
    for i in range(0, len(rle), 18):
        chunk = rle[i:i + 18]
        lines.append("    " + ", ".join(str(v) for v in chunk) + ",")
    lines.append("};")
    lines.append("")

    # Decode function (same format as ui_font_atlas.h)
    lines.append("inline std::vector<std::uint8_t> DecodeUiIconAtlas() {")
    lines.append("    std::vector<std::uint8_t> out;")
    lines.append(f"    out.reserve(static_cast<std::size_t>(kUiIconAtlasW) * kUiIconAtlasH);")
    lines.append("    std::size_t p = 0;")
    lines.append("    const std::size_t n = sizeof(kUiIconAtlasRle);")
    lines.append("    while (p < n) {")
    lines.append("        const std::uint8_t tag = kUiIconAtlasRle[p++];")
    lines.append("        if (tag < 128u) {")
    lines.append("            if (p >= n) break;")
    lines.append("            const std::uint8_t v = kUiIconAtlasRle[p++];")
    lines.append("            out.insert(out.end(), static_cast<std::size_t>(tag) + 1u, v);")
    lines.append("        } else {")
    lines.append("            const std::size_t cnt = static_cast<std::size_t>(tag) - 127u;")
    lines.append("            const std::size_t avail = (p + cnt <= n) ? cnt : (n - p);")
    lines.append("            out.insert(out.end(), kUiIconAtlasRle + p, kUiIconAtlasRle + p + avail);")
    lines.append("            p += avail;")
    lines.append("        }")
    lines.append("    }")
    lines.append(f"    out.resize(static_cast<std::size_t>(kUiIconAtlasW) * kUiIconAtlasH, 0u);")
    lines.append("    return out;")
    lines.append("}")
    lines.append("")
    lines.append("}  // namespace bbx::platform")
    lines.append("")

    OUT.write_text("\n".join(lines))
    print(f"Wrote {OUT.relative_to(ROOT)} ({len(rle)} RLE bytes, {len(ICONS)} icons)")


if __name__ == "__main__":
    main()
