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
    // nothing to say); the bar shows the controller mapping with paired icons:
    // A Select, B Back, LB + RB Tabs, Menu Hunter Name, LS + RS Quick Menu.
    if (hints.empty() || width_ <= 0.0f || height_ <= 0.0f) return 0.0f;
    const SafeInsets safe = SafeArea();
    const float safe_w = safe.Width(width_);
    if (safe_w <= 0.0f) return 0.0f;
    const float text_h = UiTextHeight(scale);
    // At 1080p (scale = 1.80 -> text_h = 18 px), icon_size = 27 px (26-28 px),
    // with +8 px between paired icons and +10 px before label text.
    const float u = text_h / 18.0f;
    const float icon_size = text_h * 1.5f;
    const float pair_gap = 8.0f * u;
    const float label_gap = 10.0f * u;
    const float group_gap = 28.0f * u;
    const float bar_h = HintBarHeightForScale(scale);
    const float y = height_ - safe.bottom - bar_h;
    RoundedPanel(safe.left, y, safe_w, bar_h, bar_h * 0.5f, ThemeTokens::surface);
    Hairline(safe.left + bar_h * 0.5f, y, safe_w - bar_h, ThemeTokens::border);

    struct HintGroup {
        const char* icon1;
        const char* icon2;
        const char* label;
    };
    static constexpr HintGroup kGroups[] = {
        {"xbox_a", nullptr, "Select"},
        {"xbox_b", nullptr, "Back"},
        {"xbox_lb", "xbox_rb", "Tabs"},
        {"xbox_menu", nullptr, "Hunter Name"},
        {"xbox_ls", "xbox_rs", "Quick Menu"},
    };
    auto icon_width = [icon_size](const char* name) -> float {
        if (name == nullptr) return 0.0f;
        const std::string_view sv(name);
        const bool shoulder = (sv == "xbox_lb" || sv == "xbox_rb");
        return shoulder ? icon_size * 1.65f : icon_size;
    };
    auto group_width = [&](const HintGroup& g) -> float {
        float w = icon_width(g.icon1);
        if (g.icon2 != nullptr) {
            w += pair_gap + icon_width(g.icon2);
        }
        w += label_gap + UiTextWidth(g.label, scale);
        return w;
    };

    std::size_t visible_groups = 0;
    float total_w = 0.0f;
    for (const HintGroup& g : kGroups) {
        const float gw = group_width(g);
        const float candidate = (visible_groups == 0) ? gw : (total_w + group_gap + gw);
        if (candidate > safe_w) break;
        total_w = candidate;
        ++visible_groups;
    }

    float x = safe.left + std::max(0.0f, (safe_w - total_w) * 0.5f);
    const float icon_y = y + (bar_h - icon_size) * 0.5f;
    const float text_y = y + (bar_h - text_h) * 0.5f;
    for (std::size_t i = 0; i < visible_groups; ++i) {
        const HintGroup& g = kGroups[i];
        float cursor = x;
        cursor += ButtonIcon(cursor, icon_y, icon_size, g.icon1, ThemeTokens::antique_gold);
        if (g.icon2 != nullptr) {
            cursor += pair_gap;
            cursor += ButtonIcon(cursor, icon_y, icon_size, g.icon2, ThemeTokens::antique_gold);
        }
        cursor += label_gap;
        UiText(cursor, text_y, scale, g.label, ThemeTokens::text_muted);
        x = cursor + UiTextWidth(g.label, scale) + group_gap;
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

    // Look up the UV rect for this icon in the 1024x1024 icon atlas.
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

    // Wide shoulder bumpers (LB/RB) keep the exact same full height (`size`) as
    // round button icons (never 0.725x shorter) and render at `size * 1.65f` wide.
    const bool shoulder = (icon_name == "xbox_lb" || icon_name == "xbox_rb");
    const float h = size;
    const float w = shoulder ? size * 1.65f : size;

    // Sample only the canonical first 128x128 sprite slot (never the duplicated
    // second slot in [128..256)), trimming empty transparent padding down to a
    // clean 2-texel AA border around the 96x96 (round) or 96x64 (LB/RB) artwork.
    constexpr float kInvAtlas = 1.0f / static_cast<float>(kUiIconAtlasW);
    const float u0 = rect->u0 + 14.0f * kInvAtlas;
    const float u1 = rect->u0 + 114.0f * kInvAtlas;
    const float v0 = rect->v0 + (shoulder ? 30.0f : 14.0f) * kInvAtlas;
    const float v1 = rect->v0 + (shoulder ? 98.0f : 114.0f) * kInvAtlas;

    HudQuad quad{};
    quad.x = x;
    quad.y = y;
    quad.width = w;
    quad.height = h;
    quad.u0 = u0;
    quad.v0 = v0;
    quad.u1 = u1;
    quad.v1 = v1;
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
