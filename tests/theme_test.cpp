// SPDX-License-Identifier: GPL-3.0-or-later
// The 10-foot theme, measured rather than asserted in a comment: contrast over
// composited alpha, actual HUD text geometry, the 5% safe area, and button hints.
#include <cmath>
#include <string>

#include "harness.h"

#include "xbox/platform/hud.h"
#include "xbox/platform/theme_tokens.h"

using namespace bbx::platform;

TEST(ThemeContrastOfEveryDrawnTextPairMeetsAa) {
    const ContrastTable table = ThemeContrastPairs();
    for (const ContrastPair& pair : table) {
        const float ratio = ContrastRatio(pair.text, pair.background);
        CHECK_MSG(ratio >= kMinContrastRatio,
                  std::string("text '") + pair.name + "' is " + std::to_string(ratio) +
                      ":1, below the " + std::to_string(kMinContrastRatio) + ":1 promise");
    }
}

TEST(ThemeTertiaryIsThePairThatUsedToFail) {
    // 0.42 grey was below AA on the obsidian background. Keep that regression
    // pinned while the antique-gold palette keeps disabled rows readable.
    const ThemeColor old_tertiary{0.420f, 0.420f, 0.445f, 1.0f};
    CHECK(ContrastRatio(old_tertiary, theme::kBackground) < kMinContrastRatio);
    CHECK(ContrastRatio(theme::kTertiary, theme::kBackground) >= kMinContrastRatio);
}

TEST(ThemeCompositeFlattensAlphaBeforeMeasuring) {
    const ThemeColor half_white{1.0f, 1.0f, 1.0f, 0.5f};
    const ThemeColor flattened = Composite(half_white, theme::kBackground);
    CHECK(std::fabs(flattened.r - (1.0f * 0.5f + theme::kBackground.r * 0.5f)) < 1e-6f);
    CHECK_EQ(flattened.a, 1.0f);
    CHECK(std::fabs(ContrastRatio(theme::kBackground, theme::kBackground) - 1.0f) < 1e-5f);
    CHECK(std::fabs(ContrastRatio(ThemeColor{0.0f, 0.0f, 0.0f, 1.0f},
                                  ThemeColor{1.0f, 1.0f, 1.0f, 1.0f}) - 21.0f) < 0.05f);
}

TEST(ThemeLauncherBodyAndSupportingTextUseTheHudScale) {
    constexpr float kLauncherBodyScale = 2.15f;
    constexpr float kSupportingScale = 1.75f;
    CHECK(Hud::UiTextHeight(kLauncherBodyScale) >= kMinBodyTextPxAt1080);
    CHECK(Hud::UiTextHeight(kLauncherBodyScale) < 25.0f);
    CHECK(Hud::UiTextHeight(kSupportingScale) >= kMinSupportingTextPxAt1080);
    CHECK(TextLinePxForScale(kLauncherBodyScale) == Hud::UiTextHeight(kLauncherBodyScale));

    for (const float height : {720.0f, 1080.0f, 2160.0f}) {
        const float u = height / kReferenceHeightPx;
        CHECK(Hud::UiTextHeight(kLauncherBodyScale * u) >= kMinBodyTextPxAt1080 * u - 0.001f);
    }
}

TEST(ThemeSafeAreaIsFivePercentPerEdge) {
    const SafeInsets hd = SafeInsetsFor(1920.0f, 1080.0f);
    CHECK(std::fabs(hd.left - 96.0f) < 0.01f);
    CHECK(std::fabs(hd.top - 54.0f) < 0.01f);
    CHECK(std::fabs(hd.Width(1920.0f) - (1920.0f - 192.0f)) < 0.01f);
    CHECK(std::fabs(hd.Height(1080.0f) - (1080.0f - 108.0f)) < 0.01f);
    const SafeInsets uhd = SafeInsetsFor(3840.0f, 2160.0f);
    CHECK(std::fabs(uhd.left - 192.0f) < 0.01f);
    Hud hud(1920.0f, 1080.0f);
    CHECK(std::fabs(hud.SafeArea().bottom - 54.0f) < 0.01f);
    hud.Resize(1280.0f, 720.0f);
    CHECK(std::fabs(hud.SafeArea().left - 64.0f) < 0.01f);
}

TEST(ThemeSafeContentReservesHintBarWithoutLeavingTheSafeArea) {
    for (const float height : {720.0f, 1080.0f, 2160.0f}) {
        const float width = height * 16.0f / 9.0f;
        const float u = height / kReferenceHeightPx;
        const float reserve = HintBarHeightForScale(1.80f * u) + u * 8.0f;
        const float badge = HardwareBadgeReservationForScale(
            HardwareBadgeScaleFor(width, height), u * 12.0f);
        const SafeInsets edges = SafeInsetsFor(width, height);
        const SafeRect content = SafeContentRectFor(width, height, reserve, badge);
        CHECK(std::fabs(content.left - edges.left) < 0.01f);
        CHECK(std::fabs(content.right - (width - edges.right)) < 0.01f);
        CHECK(std::fabs(content.top - (edges.top + badge)) < 0.01f);
        CHECK(content.bottom <= height - edges.bottom - reserve + 0.01f);
        CHECK(content.Height() > height * 0.5f);
    }
}

TEST(ThemeHintBarSitsInsideTheSafeAreaAndIsReadable) {
    for (const float height : {720.0f, 1080.0f, 2160.0f}) {
        const float width = height * 16.0f / 9.0f;
        Hud hud(width, height);
        const float u = std::clamp(height / kReferenceHeightPx, 0.65f, 2.2f);
        const float scale = 1.80f * u;
        const float bar = hud.HintBar("A Select    B Back    LB / RB Tabs    Menu Hunter Name    LS + RS Quick Menu", scale);
        CHECK(bar > 0.0f);
        const SafeInsets safe = hud.SafeArea();
        float lowest = 0.0f;
        for (const HudQuad& quad : hud.Quads()) {
            if (quad.width <= 0.0f || quad.height <= 0.0f) continue;
            CHECK(quad.x >= safe.left - 0.5f);
            CHECK(quad.x + quad.width <= width - safe.right + 0.5f);
            lowest = std::max(lowest, quad.y + quad.height);
        }
        CHECK(lowest <= height - safe.bottom + 0.5f);
        CHECK(Hud::UiTextHeight(scale) >= kMinSupportingTextPxAt1080 * (u < 1.0f ? u : 1.0f) - 0.001f);
    }
}

TEST(ThemeHintBarTruncatesInsteadOfOverflowing) {
    Hud hud(1920.0f, 1080.0f);
    CHECK(hud.HintBar("", 1.80f) == 0.0f);
    const std::string long_hint(400, 'W');
    CHECK(hud.HintBar(long_hint, 1.80f) > 0.0f);
    for (const HudQuad& quad : hud.Quads()) {
        CHECK(quad.x + quad.width <= hud.Width() - hud.SafeArea().right + 0.5f);
    }
}
