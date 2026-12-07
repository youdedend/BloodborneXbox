// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay HUD's geometry: solid chrome quads and textured anti-aliased glyph
// quads backed by the 512x512 R8_UNORM Inter 4.0 Medium atlas (ui_font_atlas.h).
//
// Coordinates are D3D12 viewport pixels with the origin at the top left, in the
// swapchain's space, so the replay can hand the first vertex straight to
// DrawInstanced.
#pragma once

#include "xbox/platform/theme_tokens.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bbx::platform {

// A vertex colour. The palette itself is `theme_tokens.h` — this is the wire
// format the overlay quads carry, and these accessors are aliases for the tokens
// so a colour is defined once. The Apple* names predate the table and are kept
// because the launcher reads like a menu from that family; the values are the
// theme's.
struct HudColor {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;

    static constexpr HudColor From(const ThemeColor& colour) {
        return {colour.r, colour.g, colour.b, colour.a};
    }

    static constexpr HudColor White() { return {1.0f, 1.0f, 1.0f, 1.0f}; }

    static constexpr HudColor AppleBg() { return From(theme::kBackground); }
    static constexpr HudColor AppleSurface() { return From(theme::kSurface); }
    static constexpr HudColor AppleSurfaceElevated() { return From(theme::kSurfaceElevated); }
    static constexpr HudColor AppleSegmentTrack() { return From(theme::kSegmentTrack); }
    static constexpr HudColor AppleSegmentActive() { return From(theme::kSegmentActive); }
    static constexpr HudColor AppleBlue() { return From(theme::kAccent); }
    static constexpr HudColor AppleBlueFill() { return From(theme::kAccentFill); }
    static constexpr HudColor AppleGreen() { return From(theme::kPositive); }
    static constexpr HudColor AppleOrange() { return From(theme::kWarning); }
    static constexpr HudColor AppleRed() { return From(theme::kDanger); }
    static constexpr HudColor AppleLabel() { return From(theme::kLabel); }
    static constexpr HudColor AppleSecondary() { return From(theme::kSecondary); }
    static constexpr HudColor AppleTertiary() { return From(theme::kTertiary); }
    static constexpr HudColor AppleHairline() { return From(theme::kHairline); }
    static constexpr HudColor AppleSeparator() { return From(theme::kSeparator); }
    static constexpr HudColor AppleSpecHighlight() { return From(theme::kHighlight); }
};

// One quad: position, UV rect (0..1 for solid fills; sub-rect for font glyphs),
// and RGBA colour. Matches pipeline.cpp's overlay vertex layout.
struct HudQuad {
    float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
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
    // Apple dark-mode translucent glass sheet with soft shadow, hairline border, and top highlight.
    void GlassCard(float x, float y, float width, float height, float radius,
                   HudColor fill = HudColor::AppleSurface(),
                   HudColor border = HudColor::AppleHairline());
    // Authentic iOS/tvOS capsule toggle switch.
    void ToggleSwitch(float x, float y, float height, bool on, bool focused = false);
    // Capsule pill badge with centered UiText; returns rendered width.
    float PillBadge(float x, float y, float height, std::string_view text, float scale,
                    HudColor bg, HudColor fg);
    // Rounded capsule progress bar (fraction in 0..1).
    void ProgressBar(float x, float y, float width, float height, float fraction,
                     HudColor fill = HudColor::AppleBlue(),
                     HudColor track = HudColor::AppleSegmentTrack());
    // Animated indeterminate sliding capsule bar (phase in 0..1).
    void IndeterminateBar(float x, float y, float width, float height, float phase,
                          HudColor fill = HudColor::AppleBlue(),
                          HudColor track = HudColor::AppleSegmentTrack());
    // Crisp 1px horizontal separator.
    void Hairline(float x, float y, float width, HudColor colour = HudColor::AppleSeparator());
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
