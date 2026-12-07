// SPDX-License-Identifier: GPL-3.0-or-later
// The 10-foot theme, measured rather than asserted in a comment: contrast over
// composited alpha, the em size a HUD scale actually renders at 1080p, the 5%
// safe area, and the bar that carries the button hints.
#include <cmath>
#include <string>

#include "harness.h"

#include "xbox/platform/hud.h"
#include "xbox/platform/theme_tokens.h"

using namespace bbx::platform;

TEST(ThemeContrastOfEveryTextPairMeetsAa) {
    const ContrastTable table = ThemeContrastPairs();
    for (const ContrastPair& pair : table.pairs) {
        const float ratio = ContrastRatio(pair.text, pair.background);
        CHECK_MSG(ratio >= kMinContrastRatio,
                  std::string("text '") + pair.name + "' is " + std::to_string(ratio) +
                      ":1, below the " + std::to_string(kMinContrastRatio) + ":1 promise");
    }
}

TEST(ThemeTertiaryIsThePairThatUsedToFail) {
    // 0.42 grey on the background is 3.75:1: the value the launcher shipped and a
    // sofa could not read. This pins the fix, not the number in a comment.
    const ThemeColor old_tertiary{0.420f, 0.420f, 0.445f, 1.0f};
    CHECK(ContrastRatio(old_tertiary, theme::kBackground) < kMinContrastRatio);
    CHECK(ContrastRatio(theme::kTertiary, theme::kBackground) >= kMinContrastRatio);
    CHECK(ContrastRatio(theme::kTertiary, theme::kSurfaceElevated) >= kMinContrastRatio);
}

TEST(ThemeCompositeFlattensAlphaBeforeMeasuring) {
    // A translucent label is measured against what is actually behind it: a 94%
    // panel over the background is very nearly the panel, and the ratio has to be
    // computed that way or it is measured against a colour nobody sees.
    const ThemeColor half_white{1.0f, 1.0f, 1.0f, 0.5f};
    const ThemeColor flattened = Composite(half_white, theme::kBackground);
    CHECK(std::fabs(flattened.r - (1.0f * 0.5f + theme::kBackground.r * 0.5f)) < 1e-6f);
    CHECK_EQ(flattened.a, 1.0f);
    // Identical colours are the floor of the WCAG ratio.
    CHECK(std::fabs(ContrastRatio(theme::kBackground, theme::kBackground) - 1.0f) < 1e-5f);
    // Black on white is the ceiling, 21:1.
    CHECK(std::fabs(ContrastRatio(ThemeColor{0.0f, 0.0f, 0.0f, 1.0f},
                                  ThemeColor{1.0f, 1.0f, 1.0f, 1.0f}) - 21.0f) < 0.05f);
}

TEST(ThemeLauncherBodyIsAtLeast26pxAt1080p) {
    // The launcher's body scale is 2.75 * u with u = 1 at 1080p, and the atlas
    // draws by cap height (7 px per unit scale) with Inter's 0.727 cap ratio.
    constexpr float kLauncherBodyScale = 2.75f;
    const float em = EmPxForScale(kLauncherBodyScale);
    CHECK(em >= kMinBodyEmPxAt1080);
    CHECK(em < 30.0f);  // and it is not a billboard
    // Supporting text has its own, lower floor - and it is still above the size a
    // 720p-mode viewport derives from the same scale.
    CHECK(EmPxForScale(2.15f) >= kMinSupportingEmPxAt1080);
    // The relationship itself: 1080p reference height, not a magic number.
    CHECK(EmPxForScale(kMinBodyEmPxAt1080 * kInterCapHeightEm / kAtlasCapPxPerScale) >=
          kMinBodyEmPxAt1080 - 0.001f);
}

TEST(ThemeSafeAreaIsFivePercentPerEdge) {
    const SafeInsets hd = SafeInsetsFor(1920.0f, 1080.0f);
    CHECK(std::fabs(hd.left - 96.0f) < 0.01f);
    CHECK(std::fabs(hd.top - 54.0f) < 0.01f);
    CHECK(std::fabs(hd.Width(1920.0f) - (1920.0f - 192.0f)) < 0.01f);
    CHECK(std::fabs(hd.Height(1080.0f) - (1080.0f - 108.0f)) < 0.01f);
    const SafeInsets uhd = SafeInsetsFor(3840.0f, 2160.0f);
    CHECK(std::fabs(uhd.left - 192.0f) < 0.01f);
    // The HUD reports the same inset for its own viewport.
    Hud hud(1920.0f, 1080.0f);
    CHECK(std::fabs(hud.SafeArea().bottom - 54.0f) < 0.01f);
    hud.Resize(1280.0f, 720.0f);
    CHECK(std::fabs(hud.SafeArea().left - 64.0f) < 0.01f);
}

TEST(ThemeHintBarSitsInsideTheSafeAreaAndIsReadable) {
    for (const float height : {720.0f, 1080.0f, 2160.0f}) {
        const float width = height * 16.0f / 9.0f;
        Hud hud(width, height);
        const float u = std::clamp(height / kReferenceHeightPx, 0.65f, 2.2f);
        const float scale = 2.15f * u;
        const float bar = hud.HintBar("A Select    B Back    Menu Tabs    L3+R3 Quick Menu", scale);
        CHECK(bar > 0.0f);
        // The bar ends above the bottom safe edge, and every quad is inside the
        // horizontal safe area: a hint under a TV's overscan is a hint nobody read.
        const SafeInsets safe = hud.SafeArea();
        float lowest = 0.0f;
        for (const HudQuad& quad : hud.Quads()) {
            if (quad.width <= 0.0f || quad.height <= 0.0f) continue;
            CHECK(quad.x >= safe.left - 0.5f);
            CHECK(quad.x + quad.width <= width - safe.right + 0.5f);
            lowest = std::max(lowest, quad.y + quad.height);
        }
        CHECK(lowest <= height - safe.bottom + 0.5f);
        // The hint text is supporting size, never the smallest thing on screen.
        CHECK(EmPxForScale(scale) >= kMinSupportingEmPxAt1080 * (u < 1.0f ? u : 1.0f) - 0.001f);
    }
}

TEST(ThemeHintBarTruncatesInsteadOfOverflowing) {
    // A hint long enough to run past the safe width is cut, not drawn off-screen.
    Hud hud(1920.0f, 1080.0f);
    CHECK(hud.HintBar("", 2.15f) == 0.0f);
    const std::string long_hint(400, 'W');
    CHECK(hud.HintBar(long_hint, 2.15f) > 0.0f);
    for (const HudQuad& quad : hud.Quads()) {
        CHECK(quad.x + quad.width <= hud.Width() - hud.SafeArea().right + 0.5f);
    }
}
