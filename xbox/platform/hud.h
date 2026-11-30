// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay HUD's geometry: solid chrome quads and textured anti-aliased glyph
// quads backed by the 512x512 R8_UNORM Inter 4.0 Medium atlas (ui_font_atlas.h).
//
// Coordinates are D3D12 viewport pixels with the origin at the top left, in the
// swapchain's space, so the replay can hand the first vertex straight to
// DrawInstanced.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bbx::platform {

struct HudColor {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;

    static constexpr HudColor White() { return {1.0f, 1.0f, 1.0f, 1.0f}; }

    // Apple HIG Dark Mode (tvOS / macOS Sonoma / visionOS) palette
    static constexpr HudColor AppleBg() { return {0.035f, 0.035f, 0.043f, 1.0f}; }
    static constexpr HudColor AppleSurface() { return {0.110f, 0.110f, 0.118f, 0.94f}; }
    static constexpr HudColor AppleSurfaceElevated() { return {0.165f, 0.165f, 0.176f, 0.88f}; }
    static constexpr HudColor AppleSegmentTrack() { return {0.075f, 0.075f, 0.084f, 0.94f}; }
    static constexpr HudColor AppleSegmentActive() { return {0.235f, 0.235f, 0.250f, 0.96f}; }
    static constexpr HudColor AppleBlue() { return {0.039f, 0.518f, 1.000f, 1.0f}; }
    static constexpr HudColor AppleBlueFill() { return {0.039f, 0.518f, 1.000f, 0.24f}; }
    static constexpr HudColor AppleGreen() { return {0.188f, 0.820f, 0.345f, 1.0f}; }
    static constexpr HudColor AppleOrange() { return {1.000f, 0.624f, 0.039f, 1.0f}; }
    static constexpr HudColor AppleRed() { return {1.000f, 0.271f, 0.227f, 1.0f}; }
    static constexpr HudColor AppleLabel() { return {0.961f, 0.961f, 0.969f, 1.0f}; }
    static constexpr HudColor AppleSecondary() { return {0.600f, 0.600f, 0.624f, 1.0f}; }
    static constexpr HudColor AppleTertiary() { return {0.420f, 0.420f, 0.445f, 1.0f}; }
    static constexpr HudColor AppleHairline() { return {1.0f, 1.0f, 1.0f, 0.13f}; }
    static constexpr HudColor AppleSeparator() { return {1.0f, 1.0f, 1.0f, 0.08f}; }
    static constexpr HudColor AppleSpecHighlight() { return {1.0f, 1.0f, 1.0f, 0.20f}; }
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
