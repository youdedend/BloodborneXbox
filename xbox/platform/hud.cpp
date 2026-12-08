// SPDX-License-Identifier: GPL-3.0-or-later
// HUD geometry and the 1024px anti-aliased Inter glyph atlas. Text is laid out
// at a 10px line-height unit so 1080p body copy clears the console's 22-26px floor.
#include "xbox/platform/hud.h"
#include "xbox/platform/ui_font_atlas.h"

#include <algorithm>
#include <cmath>

namespace bbx::platform {

Hud::Hud(float width, float height) : width_(width), height_(height) {}

void Hud::Resize(float width, float height) {
    width_ = width;
    height_ = height;
}

void Hud::Clear() { quads_.clear(); }

void Hud::Rect(float x, float y, float width, float height, HudColor colour) {
    if (width <= 0.0f || height <= 0.0f) { return; }
    HudQuad quad{};
    quad.x = x;
    quad.y = y;
    quad.width = width;
    quad.height = height;
    // Solid fills emit 0..1 UVs (remapped to the atlas's solid white block in
    // D3d12Session::Present).
    quad.u0 = 0.0f;
    quad.v0 = 0.0f;
    quad.u1 = 1.0f;
    quad.v1 = 1.0f;
    quad.r = colour.r;
    quad.g = colour.g;
    quad.b = colour.b;
    quad.a = colour.a;
    quads_.push_back(quad);
}

void Hud::Panel(float x, float y, float width, float height, HudColor colour) {
    Rect(x, y, width, height, colour);
}

namespace {

const UiFontGlyph& LookupUiFontGlyph(char c) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc >= 32u && uc <= 126u) {
        return kUiFontGlyphs[uc - 32u];
    }
    return kUiFontGlyphs[0];  // space
}

}  // namespace

float Hud::UiTextWidth(std::string_view text, float scale) {
    if (text.empty()) return 0.0f;
    if (scale <= 0.0f) scale = 1.0f;
    const float cap_px = kUiTextHeightPxPerScale * scale;
    float w = 0.0f;
    for (const char ch : text) {
        w += LookupUiFontGlyph(ch).advance * cap_px;
    }
    return w;
}

float Hud::HintBar(std::string_view hints, float scale) {
    // The single clean bottom Xbox hint bar with real Kenney button icons.
    // `hints` is checked for the empty-string contract (returns 0 when there is
    // nothing to say); the bar always shows the standard controller mapping:
    // A Select, B Back, Menu Tabs, View Detail, LS + RS Quick Menu.
    if (hints.empty() || width_ <= 0.0f || height_ <= 0.0f) return 0.0f;
    const SafeInsets safe = SafeArea();
    const float safe_w = safe.Width(width_);
    if (safe_w <= 0.0f) return 0.0f;
    const float text_h = UiTextHeight(scale);
    // ButtonIcon expects pixels (not scale units): 1.0 scale = 10 px.
    const float icon_size = scale * 1.15f * kUiTextHeightPxPerScale;
    const float bar_h = HintBarHeightForScale(scale);
    const float y = height_ - safe.bottom - bar_h;
    RoundedPanel(safe.left, y, safe_w, bar_h, bar_h * 0.5f, ThemeTokens::surface);
    Hairline(safe.left + bar_h * 0.5f, y, safe_w - bar_h, ThemeTokens::border);

    // Real Kenney icons + labels, centered in the bar.
    struct HintItem {
        const char* icon;
        const char* label;
    };
    static constexpr HintItem kHints[] = {
        {"xbox_a", "Select"},
        {"xbox_b", "Back"},
        {"xbox_menu", "Tabs"},
        {"xbox_view", "Detail"},
        {"xbox_ls", "LS + RS"},
        {"xbox_rs", "Quick Menu"},
    };
    constexpr float kSpacing = 28.0f;
    // Compute total width to center the row (width-only, no quads pushed).
    auto icon_width = [icon_size](const char* name) -> float {
        const bool wide = (std::string_view(name) == "xbox_menu" ||
                           std::string_view(name) == "xbox_view" ||
                           std::string_view(name) == "xbox_lb" ||
                           std::string_view(name) == "xbox_rb" ||
                           std::string_view(name) == "xbox_ls" ||
                           std::string_view(name) == "xbox_rs");
        return wide ? icon_size * 1.45f : icon_size;
    };
    float total_w = 0.0f;
    for (const HintItem& item : kHints) {
        total_w += icon_width(item.icon) + 7.0f + UiTextWidth(item.label, scale) + kSpacing;
    }
    total_w -= kSpacing;

    float x = safe.left + (safe_w - total_w) * 0.5f;
    const float icon_y = y + (bar_h - icon_size) * 0.5f;
    const float text_y = y + (bar_h - text_h) * 0.5f;
    for (const HintItem& item : kHints) {
        const float glyph_w = ButtonIcon(x, icon_y, icon_size, item.icon,
                                         ThemeTokens::antique_gold);
        UiText(x + glyph_w + 7.0f, text_y, scale, item.label, ThemeTokens::text_muted);
        x += glyph_w + 7.0f + UiTextWidth(item.label, scale) + kSpacing;
    }
    return bar_h;
}

float Hud::UiTextHeight(float scale) {
    if (scale <= 0.0f) scale = 1.0f;
    return TextLinePxForScale(scale);
}

void Hud::UiText(float x, float y, float scale, std::string_view text, HudColor colour) {
    if (scale <= 0.0f) scale = 1.0f;
    const float cap_px = kUiTextHeightPxPerScale * scale;
    float pen = std::round(x);
    const float base_y = std::round(y);
    for (const char ch : text) {
        const UiFontGlyph& g = LookupUiFontGlyph(ch);
        if (g.w > 0.0f && g.h > 0.0f) {
            HudQuad quad{};
            quad.x = std::round(pen + g.x_off * cap_px);
            quad.y = std::round(base_y + g.y_off * cap_px);
            quad.width = g.w * cap_px;
            quad.height = g.h * cap_px;
            quad.u0 = g.u0;
            quad.v0 = g.v0;
            quad.u1 = g.u1;
            quad.v1 = g.v1;
            quad.r = colour.r;
            quad.g = colour.g;
            quad.b = colour.b;
            quad.a = colour.a;
            quads_.push_back(quad);
        }
        pen += g.advance * cap_px;
    }
}

void Hud::RoundedPanel(float x, float y, float width, float height, float radius, HudColor colour) {
    if (width <= 0.0f || height <= 0.0f) return;
    const float max_r = std::min(width, height) * 0.5f;
    const float r = std::clamp(radius, 0.0f, max_r);
    if (r < 1.5f) {
        Rect(x, y, width, height, colour);
        return;
    }
    // Center body between top and bottom corner bands.
    if (height > r * 2.0f) {
        Rect(x, y + r, width, height - r * 2.0f, colour);
    }
    // High-resolution 1px-per-row corner strips so curved edges look razor-smooth on 1080p/4K TVs.
    const int steps = std::clamp(static_cast<int>(std::ceil(r)), 4, 32);
    const float step_h = r / static_cast<float>(steps);
    for (int i = 0; i < steps; ++i) {
        const float y_mid = (static_cast<float>(i) + 0.5f) * step_h;
        const float dy = r - y_mid;
        const float dx = std::sqrt(std::max(0.0f, r * r - dy * dy));
        const float inset = std::max(0.0f, r - dx);
        const float strip_w = width - inset * 2.0f;
        if (strip_w <= 0.0f) continue;
        // Top strip
        Rect(x + inset, y + static_cast<float>(i) * step_h, strip_w, step_h + 0.25f, colour);
        // Bottom strip
        Rect(x + inset, y + height - static_cast<float>(i + 1) * step_h - 0.25f, strip_w,
             step_h + 0.25f, colour);
    }
}

void Hud::GlassCard(float x, float y, float width, float height, float radius, HudColor fill,
                    HudColor border) {
    if (width <= 0.0f || height <= 0.0f) return;
    // A single dark surface with a quiet brass outline; no stacked glass cards
    // or floating shadow layers compete with the key art.
    const float b = std::max(1.5f, width * 0.0015f);
    RoundedPanel(x, y, width, height, radius, border);
    RoundedPanel(x + b, y + b, width - b * 2.0f, height - b * 2.0f,
                 std::max(0.0f, radius - b), fill);
    const float sheen_inset = std::min(radius, width * 0.2f);
    if (width > sheen_inset * 2.0f) {
        Rect(x + sheen_inset, y + b, width - sheen_inset * 2.0f, b,
             ThemeTokens::highlight);
    }
}

void Hud::ToggleSwitch(float x, float y, float height, bool on, bool focused) {
    if (height <= 2.0f) return;
    const float w = height * 1.75f;
    const float r = height * 0.5f;
    const HudColor track = on ? ThemeTokens::accent_deep
                              : (focused ? ThemeTokens::surface_selected
                                         : ThemeTokens::surface_track);
    RoundedPanel(x, y, w, height, r, track);
    const float pad = std::max(2.0f, height * 0.12f);
    const float knob_d = height - pad * 2.0f;
    const float knob_x = on ? (x + w - pad - knob_d) : (x + pad);
    const float knob_y = y + pad;
    if (focused) {
        RoundedPanel(knob_x - 2.0f, knob_y - 2.0f, knob_d + 4.0f, knob_d + 4.0f,
                     (knob_d + 4.0f) * 0.5f, ThemeTokens::focus_ring);
    }
    RoundedPanel(knob_x, knob_y, knob_d, knob_d, knob_d * 0.5f, ThemeTokens::text_primary);
}

void Hud::ButtonGlyph(float x, float y, float size, std::string_view label) {
    if (size <= 4.0f || label.empty()) return;
    HudColor tint = ThemeTokens::antique_gold;
    const char key = label.front();
    if (label.size() == 1u) {
        if (key == 'A' || key == 'a') tint = ThemeTokens::xbox_a;
        else if (key == 'B' || key == 'b') tint = ThemeTokens::xbox_b;
        else if (key == 'X' || key == 'x') tint = ThemeTokens::xbox_x;
        else if (key == 'Y' || key == 'y') tint = ThemeTokens::xbox_y;
        const float inset = std::max(2.0f, size * 0.11f);
        RoundedPanel(x, y, size, size, size * 0.5f, tint);
        RoundedPanel(x + inset, y + inset, size - inset * 2.0f, size - inset * 2.0f,
                     (size - inset * 2.0f) * 0.5f, ThemeTokens::surface_track);
        const float scale = size * 0.06f;
        const float tw = UiTextWidth(label, scale);
        const float th = UiTextHeight(scale);
        UiText(x + (size - tw) * 0.5f, y + (size - th) * 0.5f, scale, label, tint);
        return;
    }

    const float h = size * 0.62f;
    const float w = size * 1.52f;
    const float y_offset = (size - h) * 0.5f;
    RoundedPanel(x, y + y_offset, w, h, h * 0.25f, ThemeTokens::antique_gold);
    RoundedPanel(x + 1.5f, y + y_offset + 1.5f, w - 3.0f, h - 3.0f,
                 h * 0.22f, ThemeTokens::surface_track);
    const float scale = h * 0.055f;
    const float tw = UiTextWidth(label, scale);
    const float th = UiTextHeight(scale);
    UiText(x + (w - tw) * 0.5f, y + (size - th) * 0.5f, scale, label,
           ThemeTokens::antique_gold);
}

float Hud::ButtonIcon(float x, float y, float size, std::string_view icon_name,
                      HudColor tint) {
    if (size <= 4.0f || icon_name.empty()) return 0.0f;

    // Look up the UV rect for this icon in the icon atlas.
    const UiIconRect* rect = nullptr;
    if (icon_name == "xbox_a")      rect = &kUiIcon_xbox_a;
    else if (icon_name == "xbox_b") rect = &kUiIcon_xbox_b;
    else if (icon_name == "xbox_x") rect = &kUiIcon_xbox_x;
    else if (icon_name == "xbox_y") rect = &kUiIcon_xbox_y;
    else if (icon_name == "xbox_lb") rect = &kUiIcon_xbox_lb;
    else if (icon_name == "xbox_rb") rect = &kUiIcon_xbox_rb;
    else if (icon_name == "xbox_dpad") rect = &kUiIcon_xbox_dpad;
    else if (icon_name == "xbox_view") rect = &kUiIcon_xbox_view;
    else if (icon_name == "xbox_menu") rect = &kUiIcon_xbox_menu;
    else if (icon_name == "xbox_ls") rect = &kUiIcon_xbox_ls;
    else if (icon_name == "xbox_rs") rect = &kUiIcon_xbox_rs;
    else return 0.0f;

    // Wide glyphs (menu/view/lb/rb/ls/rs) get extra horizontal room so they
    // are not squished into circles.
    const bool wide = (icon_name == "xbox_menu" || icon_name == "xbox_view" ||
                       icon_name == "xbox_lb" || icon_name == "xbox_rb" ||
                       icon_name == "xbox_ls" || icon_name == "xbox_rs");
    // Wide glyphs occupy a 2:1 UV cell (two 128px slots). Draw at 1.45x width
    // with proportional height so the icon is not squished vertically.
    const float w = wide ? size * 1.45f : size;
    const float h = wide ? size * 0.725f : size;

    HudQuad quad{};
    quad.x = x;
    quad.y = y;
    quad.width = w;
    quad.height = h;
    quad.u0 = rect->u0;
    quad.v0 = rect->v0;
    quad.u1 = rect->u1;
    quad.v1 = rect->v1;
    quad.r = tint.r;
    quad.g = tint.g;
    quad.b = tint.b;
    quad.a = tint.a;
    quad.texsel = 1.0f;  // icon atlas
    quads_.push_back(quad);
    return w;
}

float Hud::PillBadge(float x, float y, float height, std::string_view text, float scale,
                     HudColor bg, HudColor fg) {
    const float tw = UiTextWidth(text, scale);
    const float th = UiTextHeight(scale);
    const float pad_x = std::max(8.0f, height * 0.42f);
    const float w = tw + pad_x * 2.0f;
    RoundedPanel(x, y, w, height, height * 0.5f, bg);
    UiText(x + pad_x, y + (height - th) * 0.5f, scale, text, fg);
    return w;
}

void Hud::ProgressBar(float x, float y, float width, float height, float fraction, HudColor fill,
                      HudColor track) {
    if (width <= 0.0f || height <= 0.0f) return;
    const float r = height * 0.5f;
    RoundedPanel(x, y, width, height, r, track);
    const float f = std::clamp(fraction, 0.0f, 1.0f);
    if (f > 0.0f) {
        const float fw = std::max(height, width * f);
        RoundedPanel(x, y, std::min(width, fw), height, r, fill);
    }
}

void Hud::IndeterminateBar(float x, float y, float width, float height, float phase, HudColor fill,
                           HudColor track) {
    if (width <= 0.0f || height <= 0.0f) return;
    const float r = height * 0.5f;
    RoundedPanel(x, y, width, height, r, track);
    const float p = phase - std::floor(phase);
    const float seg_w = std::max(height * 2.0f, width * 0.28f);
    // Smooth ping-pong ease across the track.
    const float t = 0.5f - 0.5f * std::cos(p * 6.2831853f);
    const float sx = x + (width - seg_w) * t;
    RoundedPanel(sx, y, seg_w, height, r, fill);
}

void Hud::Hairline(float x, float y, float width, HudColor colour) {
    if (width <= 0.0f) return;
    Rect(x, y, width, 1.0f, colour);
}

void Hud::ChevronRight(float x, float y, float size, HudColor colour) {
    if (size <= 2.0f) return;
    const float stroke = std::max(1.5f, size * 0.16f);
    const float half = size * 0.5f;
    const int steps = std::clamp(static_cast<int>(std::ceil(half)), 5, 16);
    for (int i = 0; i <= steps; ++i) {
        const float frac = static_cast<float>(i) / static_cast<float>(steps);
        const float dx = frac * half;
        const float dy_top = frac * (half - stroke * 0.5f);
        const float dy_bot = size - stroke - dy_top;
        Rect(x + dx, y + dy_top, stroke, stroke, colour);
        Rect(x + dx, y + dy_bot, stroke, stroke, colour);
    }
}

}  // namespace bbx::platform
