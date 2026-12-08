// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay HUD's geometry: solid chrome quads and textured anti-aliased glyph
// quads backed by the 1024x1024 R8_UNORM Inter 4.0 Medium atlas (ui_font_atlas.h).
//
// Coordinates are D3D12 viewport pixels with the origin at the top left, in the
// swapchain's space, so the replay can hand the first vertex straight to
// DrawInstanced.
#pragma once

#include "xbox/platform/theme_tokens.h"
#include "xbox/platform/ui_icon_atlas.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bbx::platform {

// A vertex color is the same sRGB RGBA type used by the measured palette.
using HudColor = ThemeColor;

// One quad: position, UV rect (0..1 for solid fills; sub-rect for font glyphs
// or icon atlas sprites), RGBA colour, and a texture selector (0 = glyph
// atlas, 1 = icon atlas).  Matches pipeline.cpp's overlay vertex layout.
struct HudQuad {
    float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
    float texsel = 0.0f;
};

class Hud {
public:
    Hud(float width, float height);

    // The viewport changed (a TV mode change, or a swapchain resize).
    void Resize(float width, float height);
    [[nodiscard]] float Width() const { return width_; }
    [[nodiscard]] float Height() const { return height_; }

    // The 5% TV safe area for this viewport (theme_tokens.h). A TV's overscan
    // still crops edges, so anything that must be read is placed inside this.
    [[nodiscard]] SafeInsets SafeArea() const { return SafeInsetsFor(width_, height_); }

    // The bottom button-hint bar: a pill on the safe-area bottom edge with the
    // controller hints, sized from the reference height so it is legible at any
    // TV mode. Returns the bar's height (0 when there is nothing to say). The
    // text is truncated to the safe width rather than written past the edge.
    float HintBar(std::string_view hints, float scale);

    void Clear();
    [[nodiscard]] bool Empty() const { return quads_.empty(); }
    [[nodiscard]] const std::vector<HudQuad>& Quads() const { return quads_; }

    void Panel(float x, float y, float width, float height, HudColor colour);
    // Smooth rounded rectangle approximated with crisp horizontal strips.
    void RoundedPanel(float x, float y, float width, float height, float radius, HudColor colour);
    // One restrained Yharnam panel with a thin brass outline (no layered card shadow).
    void GlassCard(float x, float y, float width, float height, float radius,
                   HudColor fill = ThemeTokens::surface,
                   HudColor border = ThemeTokens::border);
    // Controller-friendly toggle switch.
    void ToggleSwitch(float x, float y, float height, bool on, bool focused = false);
    // Crisp vector Xbox button glyph (A/B/X/Y circles or LB/RB shoulder pills).
    void ButtonGlyph(float x, float y, float size, std::string_view label);
    // Draw a real Kenney Xbox Series PNG icon from the icon atlas (texsel=1).
    // `size` is the icon height in pixels: round buttons render at `size x size`,
    // while wide shoulder buttons (xbox_lb / xbox_rb) render at `(size * 1.65f) x size`
    // (same full height, never shorter). Returns the rendered width.
    float ButtonIcon(float x, float y, float size, std::string_view icon_name,
                     HudColor tint = ThemeTokens::antique_gold);
    // Capsule pill badge with centered UiText; returns rendered width.
    float PillBadge(float x, float y, float height, std::string_view text, float scale,
                    HudColor bg, HudColor fg);
    // Rounded capsule progress bar (fraction in 0..1).
    void ProgressBar(float x, float y, float width, float height, float fraction,
                     HudColor fill = ThemeTokens::accent,
                     HudColor track = ThemeTokens::surface_track);
    // Animated indeterminate sliding capsule bar (phase in 0..1).
    void IndeterminateBar(float x, float y, float width, float height, float phase,
                          HudColor fill = ThemeTokens::accent,
                          HudColor track = ThemeTokens::surface_track);
    // Crisp 1px horizontal separator.
    void Hairline(float x, float y, float width, HudColor colour = ThemeTokens::divider);
    // Clean disclosure chevron '>'.
    void ChevronRight(float x, float y, float size, HudColor colour);

    // Smooth anti-aliased Inter 4.0 Medium proportional UI text (1 quad per glyph).
    void UiText(float x, float y, float scale, std::string_view text, HudColor colour);

    [[nodiscard]] static float UiTextWidth(std::string_view text, float scale);
    [[nodiscard]] static float UiTextHeight(float scale);

private:
    void Rect(float x, float y, float width, float height, HudColor colour);

    float width_ = 1920.0f;
    float height_ = 1080.0f;
    std::vector<HudQuad> quads_;
};

}  // namespace bbx::platform
