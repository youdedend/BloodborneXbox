// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the Bloodborne 10-foot HUD primitives, Inter 4.0 glyph atlas, and PNG decoder.
#include "harness.h"

#include "xbox/platform/hud.h"
#include "xbox/platform/png_decode.h"
#include "xbox/platform/ui_font_atlas.h"

using namespace bbx::platform;

TEST(HudUiFontAtlasDecodesWithSolidWhiteBlock) {
    const std::vector<std::uint8_t> atlas = DecodeUiFontAtlas();
    CHECK_EQ(atlas.size(), static_cast<std::size_t>(kUiFontAtlasW) * kUiFontAtlasH);
    // Top-left 8x8 block is solid white (255) for rounded panels and chrome.
    for (std::uint32_t y = 1; y < 7; ++y) {
        for (std::uint32_t x = 1; x < 7; ++x) {
            CHECK_EQ(atlas[static_cast<std::size_t>(y) * kUiFontAtlasW + x], 255u);
        }
    }
}

TEST(HudUiTextEmitsSingleTexturedQuadPerVisibleGlyph) {
    Hud hud(1920.0f, 1080.0f);
    hud.UiText(100.0f, 200.0f, 3.0f, "Blood borne", ThemeTokens::text_primary);
    // "Blood borne" has 10 non-space characters -> 10 textured glyph quads.
    CHECK_EQ(hud.Quads().size(), 10u);
    for (const HudQuad& q : hud.Quads()) {
        CHECK(q.width > 0.0f);
        CHECK(q.height > 0.0f);
        // Textured glyphs carry sub-rect UVs (not the 0..1 solid marker).
        CHECK(!(q.u0 == 0.0f && q.v0 == 0.0f && q.u1 == 1.0f && q.v1 == 1.0f));
        CHECK(q.u0 >= 0.0f && q.u1 <= 1.0f && q.u0 < q.u1);
        CHECK(q.v0 >= 0.0f && q.v1 <= 1.0f && q.v0 < q.v1);
    }
}

TEST(HudPanelAndResizeClearResetGeometry) {
    Hud hud(1920.0f, 1080.0f);
    CHECK(hud.Empty());
    hud.Panel(0.0f, 0.0f, 400.0f, 200.0f, ThemeTokens::surface);
    CHECK_EQ(hud.Quads().size(), 1u);
    CHECK_EQ(hud.Quads()[0].u0, 0.0f);
    CHECK_EQ(hud.Quads()[0].u1, 1.0f);

    hud.Resize(3840.0f, 2160.0f);
    CHECK(hud.Width() == 3840.0f);
    CHECK(hud.Height() == 2160.0f);

    hud.Clear();
    CHECK(hud.Empty());
}

TEST(HudYharnamUiPrimitivesAndProportionalFont) {
    Hud hud(1920.0f, 1080.0f);
    CHECK(Hud::UiTextWidth("Bloodborne", 3.0f) > 0.0f);
    CHECK(Hud::UiTextWidth("iii", 3.0f) < Hud::UiTextWidth("MMM", 3.0f));
    CHECK(Hud::UiTextHeight(3.0f) == 30.0f);

    hud.GlassCard(100.0f, 100.0f, 800.0f, 500.0f, 20.0f);
    const std::size_t after_card = hud.Quads().size();
    CHECK(after_card > 20u);

    hud.ToggleSwitch(700.0f, 200.0f, 24.0f, true, true);
    hud.ToggleSwitch(700.0f, 250.0f, 24.0f, false, false);
    hud.ButtonGlyph(740.0f, 200.0f, 24.0f, "A");
    hud.ButtonGlyph(780.0f, 200.0f, 24.0f, "LB");
    const std::size_t after_toggles = hud.Quads().size();
    CHECK(after_toggles > after_card + 10u);

    const float pw = hud.PillBadge(200.0f, 140.0f, 28.0f, "v1.09", 2.0f,
                                   ThemeTokens::accent_soft, ThemeTokens::accent);
    CHECK(pw > Hud::UiTextWidth("v1.09", 2.0f));

    hud.ProgressBar(200.0f, 300.0f, 400.0f, 10.0f, 0.5f);
    hud.IndeterminateBar(200.0f, 330.0f, 400.0f, 10.0f, 0.25f);
    hud.Hairline(200.0f, 350.0f, 400.0f);
    hud.ChevronRight(840.0f, 200.0f, 12.0f, ThemeTokens::text_muted);
    hud.UiText(200.0f, 360.0f, 2.5f, "Play Bloodborne", ThemeTokens::text_primary);
    CHECK(hud.Quads().size() > after_toggles + 30u);
}

TEST(HudButtonIconAndHintBarGeometryAt1080p) {
    Hud hud(1920.0f, 1080.0f);
    const char* round_icons[] = {
        "xbox_a", "xbox_b", "xbox_x", "xbox_y", "xbox_ls", "xbox_rs", "xbox_view", "xbox_menu"};
    for (const char* name : round_icons) {
        const float w = hud.ButtonIcon(100.0f, 100.0f, 27.0f, name);
        CHECK(std::fabs(w - 27.0f) < 0.01f);
        const HudQuad& q = hud.Quads().back();
        CHECK(std::fabs(q.width - 27.0f) < 0.01f);
        CHECK(std::fabs(q.height - 27.0f) < 0.01f);
        // Must sample only the single 128px slot (< 0.125 UV span), never a duplicated second slot.
        CHECK((q.u1 - q.u0) < 0.125f);
        CHECK(q.texsel > 0.5f);
    }
    for (const char* shoulder : {"xbox_lb", "xbox_rb"}) {
        const float w = hud.ButtonIcon(200.0f, 100.0f, 27.0f, shoulder);
        CHECK(std::fabs(w - 27.0f * 1.65f) < 0.01f);
        const HudQuad& q = hud.Quads().back();
        CHECK(std::fabs(q.height - 27.0f) < 0.01f);  // SAME full height as round icons!
        CHECK(std::fabs(q.width - 27.0f * 1.65f) < 0.01f);
        CHECK((q.u1 - q.u0) < 0.125f);
        CHECK(q.texsel > 0.5f);
    }

    hud.Clear();
    const float bar_h = hud.HintBar("A Select", 1.80f);
    CHECK(bar_h > 0.0f);
    std::vector<HudQuad> icons;
    for (const HudQuad& q : hud.Quads()) {
        if (q.texsel > 0.5f) icons.push_back(q);
    }
    // 7 icons: A, B, LB, RB, Menu, LS, RS — all 27 px tall at 1080p!
    CHECK_EQ(icons.size(), 7u);
    for (const HudQuad& q : icons) {
        CHECK(q.height >= 26.0f && q.height <= 28.0f);
    }
    // Paired LB + RB (icons[2] and icons[3]) have +8 px gap and width = height * 1.65f.
    CHECK(std::fabs(icons[2].width - icons[2].height * 1.65f) < 0.01f);
    CHECK(std::fabs(icons[3].width - icons[3].height * 1.65f) < 0.01f);
    CHECK(std::fabs((icons[3].x - (icons[2].x + icons[2].width)) - 8.0f) < 0.01f);
    // Paired LS + RS (icons[5] and icons[6]) have +8 px gap.
    CHECK(std::fabs((icons[6].x - (icons[5].x + icons[5].width)) - 8.0f) < 0.01f);
}

TEST(PngDecoderRejectsInvalidData) {
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    const std::uint8_t junk[16] = {1, 2, 3, 4};
    CHECK(!DecodePngRgba(nullptr, 0, rgba, w, h));
    CHECK(!DecodePngRgba(junk, sizeof(junk), rgba, w, h));
    CHECK(rgba.empty());
}
