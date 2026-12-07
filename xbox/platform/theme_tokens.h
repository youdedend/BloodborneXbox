// SPDX-License-Identifier: GPL-3.0-or-later
// The 10-foot theme: one table of colours, type sizes and safe margins, measured.
//
// A HUD that looks fine on a monitor at 60 cm is not the same HUD at 2.5 m on a
// TV in a dark room, and the failure is quiet: nothing crashes, the player just
// cannot read the stick-deadzone row or the button hints. So the numbers live
// here, in one place, with the rules they satisfy written next to them and a test
// that computes them instead of trusting this comment:
//
//   * **Safe margins** — 5% of each edge, the same inset Microsoft's TV guidance
//     and the older console certification rules ask for. Text outside it can be
//     cropped by a TV's overscan, which is still a real setting on real TVs.
//   * **Body text** — at least 26 px em at 1080p. The glyph atlas is drawn by cap
//     height (`Hud::UiTextHeight` = 7 px per unit scale, Inter's cap height is
//     0.727 em), so the em size of a scale is `7 * scale / 0.727`: the launcher's
//     body scale of 2.75 is a 26.5 px em at 1080p, which is why it stays.
//   * **Contrast** — every text/background pair the UI actually uses is at least
//     4.5:1 (WCAG AA for body text), computed over composited alpha, because the
//     panels are translucent and a ratio against the wrong background is a lie.
//
// Colours are in linear-space floats as the D3D12 present pass expects them (the
// swapchain is R8G8B8A8_UNORM with sRGB written by the shader, so these are the
// sRGB byte values / 255, which is what the overlay has always used).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace bbx::platform {

// A colour as the overlay pipeline takes it: RGBA floats, 0..1, sRGB-encoded.
struct ThemeColor {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};

// The palette. Bloodborne's own look — cold ash, dried blood, candle amber — on a
// near-black ground, because the launcher sits in front of a horror game and a
// bright grey sheet is the thing that makes a TV feel cheap.
namespace theme {

inline constexpr ThemeColor kBackground{0.035f, 0.035f, 0.043f, 1.00f};
inline constexpr ThemeColor kSurface{0.110f, 0.110f, 0.118f, 0.94f};
inline constexpr ThemeColor kSurfaceElevated{0.165f, 0.165f, 0.176f, 0.88f};
inline constexpr ThemeColor kSegmentTrack{0.075f, 0.075f, 0.084f, 0.94f};
inline constexpr ThemeColor kSegmentActive{0.235f, 0.235f, 0.250f, 0.96f};
inline constexpr ThemeColor kLabel{0.961f, 0.961f, 0.969f, 1.00f};
inline constexpr ThemeColor kSecondary{0.600f, 0.600f, 0.624f, 1.00f};
// Was 0.42, which is 3.75:1 on the background: legible in a screenshot, not from
// a sofa. 0.58 is 6.6:1 there and 5.0:1 on the elevated surface — see
// tests/theme_test.cpp, which computes every pair rather than quoting these.
inline constexpr ThemeColor kTertiary{0.580f, 0.580f, 0.605f, 1.00f};
// Two blues, because they answer two different questions. `kAccent` is what a
// filled control is (a 3.9:1 blue is fine as a shape); `kAccentText` is what a
// blue *word* is, and 3.9:1 is not a promise this theme keeps. Lightening the
// text blue costs nothing visually and is the difference between reading a
// linked label on a TV and squinting at it.
inline constexpr ThemeColor kAccent{0.039f, 0.518f, 1.000f, 1.00f};
inline constexpr ThemeColor kAccentText{0.250f, 0.620f, 1.000f, 1.00f};
inline constexpr ThemeColor kAccentFill{0.039f, 0.518f, 1.000f, 0.24f};
inline constexpr ThemeColor kPositive{0.188f, 0.820f, 0.345f, 1.00f};
inline constexpr ThemeColor kWarning{1.000f, 0.624f, 0.039f, 1.00f};
inline constexpr ThemeColor kDanger{1.000f, 0.271f, 0.227f, 1.00f};
inline constexpr ThemeColor kHairline{1.000f, 1.000f, 1.000f, 0.13f};
inline constexpr ThemeColor kSeparator{1.000f, 1.000f, 1.000f, 0.08f};
inline constexpr ThemeColor kHighlight{1.000f, 1.000f, 1.000f, 0.20f};

}  // namespace theme

// --- type --------------------------------------------------------------------
// The glyph atlas draws by cap height; these are the numbers that turn a scale
// into a size a person can read across a room.
inline constexpr float kAtlasCapPxPerScale = 7.0f;   // Hud::UiTextHeight's factor
inline constexpr float kInterCapHeightEm = 0.727f;   // Inter 4.0 Medium cap height
inline constexpr float kMinBodyEmPxAt1080 = 26.0f;   // the 10-foot body minimum
inline constexpr float kMinSupportingEmPxAt1080 = 18.0f;
inline constexpr float kReferenceHeightPx = 1080.0f;

// The em size a HUD text scale renders at a 1080p viewport.
[[nodiscard]] inline float EmPxForScale(float scale) {
    return kAtlasCapPxPerScale * scale / kInterCapHeightEm;
}

// --- layout ------------------------------------------------------------------
inline constexpr float kSafeFraction = 0.05f;  // of each axis, per edge

struct SafeInsets {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    // The drawing area left between them.
    [[nodiscard]] float Width(float viewport_width) const { return viewport_width - left - right; }
    [[nodiscard]] float Height(float viewport_height) const { return viewport_height - top - bottom; }
};

// 5% of each axis on each edge: 96 px and 54 px at 1080p, 192/108 at 4K.
[[nodiscard]] inline SafeInsets SafeInsetsFor(float viewport_width, float viewport_height) {
    SafeInsets insets;
    insets.left = viewport_width * kSafeFraction;
    insets.right = viewport_width * kSafeFraction;
    insets.top = viewport_height * kSafeFraction;
    insets.bottom = viewport_height * kSafeFraction;
    return insets;
}

// --- contrast ----------------------------------------------------------------
// WCAG 2.1 relative luminance and contrast ratio. `Composite` flattens a
// translucent colour onto what is behind it, because the panels are 88-94%
// opaque: a ratio computed against the wrong background is the number that gets
// a grey-on-grey label shipped.
[[nodiscard]] inline float SrgbToLinear(float channel) {
    if (channel <= 0.03928f) return channel / 12.92f;
    return std::pow((channel + 0.055f) / 1.055f, 2.4f);
}

[[nodiscard]] inline float RelativeLuminance(const ThemeColor& colour) {
    return 0.2126f * SrgbToLinear(colour.r) + 0.7152f * SrgbToLinear(colour.g) +
           0.0722f * SrgbToLinear(colour.b);
}

[[nodiscard]] inline ThemeColor Composite(const ThemeColor& foreground, const ThemeColor& background) {
    const float a = std::clamp(foreground.a, 0.0f, 1.0f);
    ThemeColor out;
    out.r = foreground.r * a + background.r * (1.0f - a);
    out.g = foreground.g * a + background.g * (1.0f - a);
    out.b = foreground.b * a + background.b * (1.0f - a);
    out.a = 1.0f;
    return out;
}

[[nodiscard]] inline float ContrastRatio(const ThemeColor& text, const ThemeColor& background) {
    const ThemeColor flat_text = Composite(text, background);
    const float l_text = RelativeLuminance(flat_text);
    const float l_back = RelativeLuminance(background);
    const float lighter = std::max(l_text, l_back);
    const float darker = std::min(l_text, l_back);
    return (lighter + 0.05f) / (darker + 0.05f);
}

// The minimum the theme promises for body text.
inline constexpr float kMinContrastRatio = 4.5f;

// The background a text colour is measured against, in the three ways the UI
// puts text on the screen: the void, a card, and a raised segment inside a card.
struct ContrastPair {
    const char* name;
    ThemeColor text;
    ThemeColor background;
};

// Every pair the launcher and overlays actually draw: four text colours on the
// three backgrounds the UI puts them on. tests/theme_test.cpp walks this list and
// asserts the ratio, so adding a colour without checking it is the only way to
// ship an unreadable one.
struct ContrastTable {
    ContrastPair pairs[12];
};

[[nodiscard]] inline ContrastTable ThemeContrastPairs() {
    const ThemeColor surfaces[3] = {theme::kBackground, theme::kSurface, theme::kSurfaceElevated};
    const ThemeColor texts[4] = {theme::kLabel, theme::kSecondary, theme::kTertiary,
                                 theme::kAccentText};
    const char* names[4] = {"label", "secondary", "tertiary", "accent"};
    ContrastTable table{};
    int index = 0;
    for (int surface = 0; surface < 3; ++surface) {
        for (int text = 0; text < 4; ++text) {
            table.pairs[index++] = ContrastPair{names[text], texts[text], surfaces[surface]};
        }
    }
    return table;
}

}  // namespace bbx::platform
