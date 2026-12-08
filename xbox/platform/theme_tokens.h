// SPDX-License-Identifier: GPL-3.0-or-later
// The 10-foot Bloodborne theme: one palette, one type scale, measured safe areas,
// and contrast pairs that mirror the combinations the HUD actually draws.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace bbx::platform {

// Colors are sRGB-encoded RGBA values, matching the overlay vertex format.
struct ThemeColor {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};

namespace theme {

// Obsidian panels, warm parchment text, antique brass and a restrained crimson.
// Alpha is intentionally high on surfaces so the background art cannot wash out
// the 10-foot text placed above them.
inline constexpr ThemeColor kBackground{0.0431f, 0.0431f, 0.0588f, 1.00f};
inline constexpr ThemeColor kSurface{0.0863f, 0.0745f, 0.1020f, 0.96f};
inline constexpr ThemeColor kSurfaceElevated{0.1216f, 0.1020f, 0.1216f, 0.96f};
inline constexpr ThemeColor kSegmentTrack{0.0550f, 0.0470f, 0.0620f, 0.96f};
inline constexpr ThemeColor kSegmentActive{0.1780f, 0.1020f, 0.1120f, 0.98f};
inline constexpr ThemeColor kBorder{0.7140f, 0.5650f, 0.3370f, 0.52f};
inline constexpr ThemeColor kDivider{0.7140f, 0.5650f, 0.3370f, 0.20f};

// Bright crimson is reserved for readable words, focus marks and progress. The
// deeper crimson is a selected-action fill; ivory text on it remains above AA.
inline constexpr ThemeColor kAccent{0.9500f, 0.4200f, 0.4600f, 1.00f};
inline constexpr ThemeColor kAccentText = kAccent;
inline constexpr ThemeColor kAccentDeep{0.6600f, 0.1200f, 0.1700f, 1.00f};
inline constexpr ThemeColor kAccentSoft{0.6600f, 0.1200f, 0.1700f, 0.22f};
inline constexpr ThemeColor kAntiqueGold{0.7140f, 0.5650f, 0.3370f, 1.00f};

inline constexpr ThemeColor kLabel{0.9098f, 0.8745f, 0.8078f, 1.00f};
inline constexpr ThemeColor kSecondary{0.6196f, 0.5765f, 0.5255f, 1.00f};
inline constexpr ThemeColor kTertiary{0.6000f, 0.5600f, 0.5100f, 1.00f};
inline constexpr ThemeColor kPositive{0.5100f, 0.7600f, 0.5600f, 1.00f};
inline constexpr ThemeColor kPositiveSoft{0.5100f, 0.7600f, 0.5600f, 0.16f};
inline constexpr ThemeColor kWarning{0.8900f, 0.6600f, 0.3600f, 1.00f};
inline constexpr ThemeColor kWarningSoft{0.8900f, 0.6600f, 0.3600f, 0.16f};
inline constexpr ThemeColor kDanger = kAccent;
inline constexpr ThemeColor kDangerSoft = kAccentSoft;
inline constexpr ThemeColor kHairline{1.0000f, 1.0000f, 1.0000f, 0.13f};
inline constexpr ThemeColor kSeparator{1.0000f, 1.0000f, 1.0000f, 0.08f};
inline constexpr ThemeColor kHighlight{0.9500f, 0.8000f, 0.5600f, 0.16f};
inline constexpr ThemeColor kShadow{0.0000f, 0.0000f, 0.0000f, 0.34f};
inline constexpr ThemeColor kAmbientCrimson{0.3500f, 0.0550f, 0.0900f, 0.14f};
inline constexpr ThemeColor kAmbientGold{0.3500f, 0.2400f, 0.1000f, 0.08f};
inline constexpr ThemeColor kFocusRing{0.9500f, 0.7200f, 0.4500f, 1.00f};

// Xbox's familiar ABXY colors are used as crisp glyph accents, never as a light
// fill behind pale letters. ButtonGlyph draws each letter on a dark inset.
inline constexpr ThemeColor kXboxA{0.1843f, 0.6549f, 0.3765f, 1.00f};
inline constexpr ThemeColor kXboxB{0.9500f, 0.3600f, 0.4200f, 1.00f};
inline constexpr ThemeColor kXboxX{0.3020f, 0.5569f, 0.7804f, 1.00f};
inline constexpr ThemeColor kXboxY{0.8510f, 0.6667f, 0.3020f, 1.00f};

}  // namespace theme

// Named aliases used by the HUD, so the palette is defined only once above.
struct ThemeTokens {
    inline static constexpr ThemeColor bg = theme::kBackground;
    inline static constexpr ThemeColor surface = theme::kSurface;
    inline static constexpr ThemeColor surface_elevated = theme::kSurfaceElevated;
    inline static constexpr ThemeColor surface_track = theme::kSegmentTrack;
    inline static constexpr ThemeColor surface_selected = theme::kSegmentActive;
    inline static constexpr ThemeColor border = theme::kBorder;
    inline static constexpr ThemeColor accent = theme::kAccent;
    inline static constexpr ThemeColor accent_deep = theme::kAccentDeep;
    inline static constexpr ThemeColor accent_soft = theme::kAccentSoft;
    inline static constexpr ThemeColor antique_gold = theme::kAntiqueGold;
    inline static constexpr ThemeColor text_primary = theme::kLabel;
    inline static constexpr ThemeColor text_muted = theme::kSecondary;
    inline static constexpr ThemeColor text_dim = theme::kTertiary;
    inline static constexpr ThemeColor danger = theme::kDanger;
    inline static constexpr ThemeColor danger_soft = theme::kDangerSoft;
    inline static constexpr ThemeColor warning = theme::kWarning;
    inline static constexpr ThemeColor warning_soft = theme::kWarningSoft;
    inline static constexpr ThemeColor success = theme::kPositive;
    inline static constexpr ThemeColor success_soft = theme::kPositiveSoft;
    inline static constexpr ThemeColor divider = theme::kDivider;
    inline static constexpr ThemeColor highlight = theme::kHighlight;
    inline static constexpr ThemeColor shadow = theme::kShadow;
    inline static constexpr ThemeColor ambient_crimson = theme::kAmbientCrimson;
    inline static constexpr ThemeColor ambient_gold = theme::kAmbientGold;
    inline static constexpr ThemeColor focus_ring = theme::kFocusRing;
    inline static constexpr ThemeColor xbox_a = theme::kXboxA;
    inline static constexpr ThemeColor xbox_b = theme::kXboxB;
    inline static constexpr ThemeColor xbox_x = theme::kXboxX;
    inline static constexpr ThemeColor xbox_y = theme::kXboxY;
};

// Hud::UiTextHeight and UiTextWidth use this font-atlas unit. At 1080p the
// launcher's 2.75 body scale yields a 27.5 px line box; the Inter glyph caps are
// slightly taller than that line box in the packed atlas.
inline constexpr float kUiTextHeightPxPerScale = 10.0f;
inline constexpr float kInterCapHeightEm = 0.727f;
inline constexpr float kMinBodyTextPxAt1080 = 21.0f;
inline constexpr float kMinSupportingTextPxAt1080 = 17.0f;
inline constexpr float kReferenceHeightPx = 1080.0f;

[[nodiscard]] inline float TextLinePxForScale(float scale) {
    return kUiTextHeightPxPerScale * scale;
}

// A conservative estimate of the font em from the HUD's line-height scale.
[[nodiscard]] inline float EmPxForScale(float scale) {
    return TextLinePxForScale(scale) / kInterCapHeightEm;
}

// 5% of each edge: 96/54 px at 1920x1080 and 192/108 px at 4K.
inline constexpr float kSafeFraction = 0.05f;

struct SafeInsets {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    [[nodiscard]] float Width(float viewport_width) const { return viewport_width - left - right; }
    [[nodiscard]] float Height(float viewport_height) const { return viewport_height - top - bottom; }
};

[[nodiscard]] inline SafeInsets SafeInsetsFor(float viewport_width, float viewport_height) {
    SafeInsets insets;
    insets.left = viewport_width * kSafeFraction;
    insets.right = viewport_width * kSafeFraction;
    insets.top = viewport_height * kSafeFraction;
    insets.bottom = viewport_height * kSafeFraction;
    return insets;
}

struct SafeRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    [[nodiscard]] float Width() const { return right - left; }
    [[nodiscard]] float Height() const { return bottom - top; }
};

// Additional bottom reservation is used when a persistent hint bar occupies
// part of the safe area. The rectangle never crosses the five-percent edges.
[[nodiscard]] inline SafeRect SafeContentRectFor(float viewport_width, float viewport_height,
                                                  float bottom_reservation = 0.0f,
                                                  float top_reservation = 0.0f) {
    const SafeInsets insets = SafeInsetsFor(viewport_width, viewport_height);
    const float top = insets.top + std::max(0.0f, top_reservation);
    const float bottom = std::max(top, viewport_height - insets.bottom -
                                         std::max(0.0f, bottom_reservation));
    return {insets.left, top, viewport_width - insets.right, bottom};
}

[[nodiscard]] inline float HintBarHeightForScale(float scale) {
    const float text_h = TextLinePxForScale(scale);
    const float icon_h = text_h * 1.5f;
    const float pad = std::max(7.0f, text_h * 0.45f);
    return icon_h + pad * 2.0f;
}

[[nodiscard]] inline float HardwareBadgeScaleFor(float viewport_width, float viewport_height) {
    return viewport_width >= 3000.0f ? 3.1f : (viewport_height >= 950.0f ? 1.75f : 1.35f);
}

[[nodiscard]] inline float HardwareBadgeTopOffsetForScale(float scale) { return scale * 7.0f; }

[[nodiscard]] inline float HardwareBadgeHeightForScale(float scale) {
    return TextLinePxForScale(scale) + scale * 10.0f;
}

[[nodiscard]] inline float HardwareBadgeReservationForScale(float scale, float gap = 0.0f) {
    return HardwareBadgeTopOffsetForScale(scale) + HardwareBadgeHeightForScale(scale) +
           std::max(0.0f, gap);
}

// WCAG 2.1 relative luminance and contrast. Surface backgrounds passed to
// ContrastRatio are first flattened over the scene behind them.
[[nodiscard]] inline float SrgbToLinear(float channel) {
    if (channel <= 0.04045f) return channel / 12.92f;
    return std::pow((channel + 0.055f) / 1.055f, 2.4f);
}

[[nodiscard]] inline float RelativeLuminance(const ThemeColor& colour) {
    return 0.2126f * SrgbToLinear(colour.r) + 0.7152f * SrgbToLinear(colour.g) +
           0.0722f * SrgbToLinear(colour.b);
}

[[nodiscard]] inline ThemeColor Composite(const ThemeColor& foreground, const ThemeColor& background) {
    const float a = std::clamp(foreground.a, 0.0f, 1.0f);
    return {foreground.r * a + background.r * (1.0f - a),
            foreground.g * a + background.g * (1.0f - a),
            foreground.b * a + background.b * (1.0f - a), 1.0f};
}

[[nodiscard]] inline float ContrastRatio(const ThemeColor& text, const ThemeColor& background) {
    const ThemeColor flat_text = Composite(text, background);
    const float l_text = RelativeLuminance(flat_text);
    const float l_back = RelativeLuminance(background);
    const float lighter = std::max(l_text, l_back);
    const float darker = std::min(l_text, l_back);
    return (lighter + 0.05f) / (darker + 0.05f);
}

inline constexpr float kMinContrastRatio = 4.5f;

struct ContrastPair {
    const char* name;
    ThemeColor text;
    ThemeColor background;
};

using ContrastTable = std::array<ContrastPair, 30>;

[[nodiscard]] inline ContrastTable ThemeContrastPairs() {
    const ThemeColor background = theme::kBackground;
    const ThemeColor surface = Composite(theme::kSurface, background);
    const ThemeColor elevated = Composite(theme::kSurfaceElevated, surface);
    const ThemeColor track = Composite(theme::kSegmentTrack, surface);
    const ThemeColor active_tab = Composite(theme::kSegmentActive, track);
    const ThemeColor selected = Composite(theme::kAccentSoft, elevated);
    const ThemeColor danger_selected = Composite(theme::kDangerSoft, elevated);
    const ThemeColor warning_panel = Composite(theme::kWarningSoft, surface);
    const ThemeColor success_badge = Composite(theme::kPositiveSoft, surface);
    const ThemeColor version_badge = Composite(theme::kAccentSoft, surface);
    const ThemeColor gold_glyph_inset = Composite(theme::kSegmentTrack, theme::kAntiqueGold);
    const ThemeColor xbox_a_inset = Composite(theme::kSegmentTrack, theme::kXboxA);
    const ThemeColor xbox_b_inset = Composite(theme::kSegmentTrack, theme::kXboxB);
    const ThemeColor xbox_x_inset = Composite(theme::kSegmentTrack, theme::kXboxX);
    const ThemeColor xbox_y_inset = Composite(theme::kSegmentTrack, theme::kXboxY);
    return {{{"primary / obsidian", theme::kLabel, background},
             {"primary / card", theme::kLabel, surface},
             {"primary / keyboard track", theme::kLabel, track},
             {"primary / active tab", theme::kLabel, active_tab},
             {"primary / raised row", theme::kLabel, elevated},
             {"primary / selected row", theme::kLabel, selected},
             {"primary / crimson action", theme::kLabel, theme::kAccentDeep},
             {"secondary / obsidian", theme::kSecondary, background},
             {"secondary / raised row", theme::kSecondary, elevated},
             {"secondary / selected row", theme::kSecondary, selected},
             {"tertiary / raised row", theme::kTertiary, elevated},
             {"tertiary / selected row", theme::kTertiary, selected},
             {"antique gold / obsidian", theme::kAntiqueGold, background},
             {"antique gold / raised row", theme::kAntiqueGold, elevated},
             {"antique gold / glyph inset", theme::kAntiqueGold, gold_glyph_inset},
             {"crimson / obsidian", theme::kAccent, background},
             {"crimson / card", theme::kAccent, surface},
             {"crimson / raised row", theme::kAccent, elevated},
             {"crimson / active tab", theme::kAccent, active_tab},
             {"crimson / selected row", theme::kAccent, selected},
             {"crimson / version badge", theme::kAccent, version_badge},
             {"warning / raised row", theme::kWarning, elevated},
             {"warning / warning panel", theme::kWarning, warning_panel},
             {"success / raised row", theme::kPositive, elevated},
             {"success / success badge", theme::kPositive, success_badge},
             {"danger / selected row", theme::kDanger, danger_selected},
             {"Xbox A / dark inset", theme::kXboxA, xbox_a_inset},
             {"Xbox B / dark inset", theme::kXboxB, xbox_b_inset},
             {"Xbox X / dark inset", theme::kXboxX, xbox_x_inset},
             {"Xbox Y / dark inset", theme::kXboxY, xbox_y_inset}}};
}

}  // namespace bbx::platform
