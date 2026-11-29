// SPDX-License-Identifier: GPL-3.0-or-later
// The HUD's geometry (see hud.h). Every glyph is five rows of three columns, so
// the table below is the font, spelled out where it can be read and checked.
#include "xbox/platform/hud.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

namespace bbx::platform {
namespace {

// 5 rows x 3 columns per glyph, '.' = empty, '#' = ink. Index 0 is a blank, and
// the table is indexed by the character's offset from kFirstGlyph.
struct Glyph {
    char character;
    const char* rows;  // 5 strings of 3 characters
};

constexpr const char* kBlank = "..."  "..."  "..."  "..."  "...";

// The rows are concatenated (15 characters) so the table stays one column wide.
constexpr Glyph kGlyphs[] = {
    {' ', kBlank},
    {'0', "###" "#.#" "#.#" "#.#" "###"},
    {'1', ".#." "##." ".#." ".#." "###"},
    {'2', "###" "..#" "###" "#.." "###"},
    {'3', "###" "..#" ".##" "..#" "###"},
    {'4', "#.#" "#.#" "###" "..#" "..#"},
    {'5', "###" "#.." "###" "..#" "###"},
    {'6', "###" "#.." "###" "#.#" "###"},
    {'7', "###" "..#" "..#" "..#" "..#"},
    {'8', "###" "#.#" "###" "#.#" "###"},
    {'9', "###" "#.#" "###" "..#" "###"},
    {'A', ".#." "#.#" "###" "#.#" "#.#"},
    {'B', "##." "#.#" "##." "#.#" "##."},
    {'C', "###" "#.." "#.." "#.." "###"},
    {'D', "##." "#.#" "#.#" "#.#" "##."},
    {'E', "###" "#.." "###" "#.." "###"},
    {'F', "###" "#.." "###" "#.." "#.."},
    {'G', "###" "#.." "#.#" "#.#" "###"},
    {'H', "#.#" "#.#" "###" "#.#" "#.#"},
    {'I', "###" ".#." ".#." ".#." "###"},
    {'J', "..#" "..#" "..#" "#.#" "###"},
    {'K', "#.#" "#.#" "##." "#.#" "#.#"},
    {'L', "#.." "#.." "#.." "#.." "###"},
    {'M', "#.#" "###" "###" "#.#" "#.#"},
    {'N', "##." "#.#" "#.#" "#.#" "#.#"},
    {'O', "###" "#.#" "#.#" "#.#" "###"},
    {'P', "###" "#.#" "###" "#.." "#.."},
    {'Q', "###" "#.#" "###" "..#" "..#"},
    {'R', "###" "#.#" "##." "#.#" "#.#"},
    {'S', "###" "#.." "###" "..#" "###"},
    {'T', "###" ".#." ".#." ".#." ".#."},
    {'U', "#.#" "#.#" "#.#" "#.#" "###"},
    {'V', "#.#" "#.#" "#.#" "#.#" ".#."},
    {'W', "#.#" "#.#" "###" "###" "#.#"},
    {'X', "#.#" "#.#" ".#." "#.#" "#.#"},
    {'Y', "#.#" "#.#" ".#." ".#." ".#."},
    {'Z', "###" "..#" ".#." "#.." "###"},
    {'-', "..." "..." "###" "..." "..."},
    {'.', "..." "..." "..." "..." ".#."},
    {':', "..." ".#." "..." ".#." "..."},
    {'/', "..#" "..#" ".#." "#.." "#.."},
    {'%', "#.#" "..#" ".#." "#.." "#.#"},
    {'(', "..#" ".#." ".#." ".#." "..#"},
    {')', "#.." ".#." ".#." ".#." "#.."},
    {'[', ".##" ".#." ".#." ".#." ".##"},
    {']', "##." ".#." ".#." ".#." "##."},
    {'+', "..." ".#." "###" ".#." "..."},
    {'=', "..." "###" "..." "###" "..."},
    {'!', ".#." ".#." ".#." "..." ".#."},
    {'?', "###" "..#" ".#." "..." ".#."},
    {',', "..." "..." "..." ".#." "#.."},
    {'_', "..." "..." "..." "..." "###"},
    {'>', "#.." ".#." "..#" ".#." "#.."},
    {'<', "..#" ".#." "#.." ".#." "..#"},
    {'*', "#.#" ".#." "###" ".#." "#.#"},
    {'|', ".#." ".#." ".#." ".#." ".#."},
    {'\'', ".#." ".#." "..." "..." "..."},
    {'"', "#.#" "#.#" "..." "..." "..."},
    {';', "..." ".#." "..." ".#." "#.."},
    {'&', ".#." "#.#" ".#." "#.#" ".##"},
    {'\\', "#.." "#.." ".#." "..#" "..#"},
};

// 9x13 bitmap of the Bloodborne Hunter's Mark (Caryll Rune of the Hunter).
constexpr const char* kHuntersMarkRows[13] = {
    "....#....",
    "..#####..",
    "....#....",
    "...###...",
    "..#.#.#..",
    ".#..#..#.",
    "#.##.##.#",
    "#..###..#",
    ".#.##.#..",
    "..#.#.#..",
    "...###...",
    "..#.#.#..",
    "....#....",
};

std::uint8_t RowMask(const Glyph& glyph, std::size_t row) {
    if (glyph.rows == nullptr || row >= HudFont::kGlyphHeight) { return 0; }
    std::uint8_t mask = 0;
    for (std::size_t column = 0; column < HudFont::kGlyphWidth; ++column) {
        if (glyph.rows[row * HudFont::kGlyphWidth + column] == '#') {
            mask |= static_cast<std::uint8_t>(1u << (HudFont::kGlyphWidth - 1 - column));
        }
    }
    return mask;
}

const Glyph* Find(char character) {
    const char upper = static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    for (const Glyph& glyph : kGlyphs) {
        if (glyph.character == upper) { return &glyph; }
    }
    // A character the font does not have draws as a blank rather than as garbage
    // that would look like a different glyph.
    return &kGlyphs[0];
}

}  // namespace

std::uint8_t HudFont::Rows(char c, std::uint8_t row) {
    return RowMask(*Find(c), row);
}

bool HudFont::Has(char c) {
    const char upper = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const Glyph& glyph : kGlyphs) {
        if (glyph.character == upper) { return true; }
    }
    return false;
}

Hud::Hud(float width, float height) : width_(width), height_(height) {}

void Hud::Resize(float width, float height) {
    width_ = width;
    height_ = height;
}

void Hud::Clear() { quads_.clear(); }

float Hud::TextWidth(std::string_view text, std::uint32_t scale) {
    if (text.empty()) { return 0.0f; }
    const float columns = static_cast<float>(text.size() * HudFont::kColumns - 1);
    return columns * static_cast<float>(scale);
}

float Hud::TextHeight(std::uint32_t scale) {
    return static_cast<float>(HudFont::kGlyphHeight * scale);
}

void Hud::Rect(float x, float y, float width, float height, HudColor colour) {
    if (width <= 0.0f || height <= 0.0f) { return; }
    HudQuad quad{};
    quad.x = x;
    quad.y = y;
    quad.width = width;
    quad.height = height;
    // The white 1x1 texture is the whole quad; a solid panel is the same draw with
    // any UV in 0..1.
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

void Hud::GothicPanel(float x, float y, float width, float height, HudColor fill, HudColor border,
                      HudColor accent) {
    if (width <= 0.0f || height <= 0.0f) { return; }
    // 1. Deep blood-obsidian body
    Rect(x, y, width, height, fill);

    // 2. Outer tarnished-brass Victorian frame
    const float t = std::max(2.0f, std::min(width, height) * 0.0045f);
    Rect(x, y, width, t, border);
    Rect(x, y + height - t, width, t, border);
    Rect(x, y, t, height, border);
    Rect(x + width - t, y, t, height, border);

    // 3. Inner blood-crimson filigree inset frame
    const float inset = t * 2.5f;
    if (width > inset * 4.0f && height > inset * 4.0f) {
        const HudColor inner_col{accent.r, accent.g, accent.b, accent.a * 0.65f};
        const float it = std::max(1.0f, t * 0.65f);
        Rect(x + inset, y + inset, width - inset * 2.0f, it, inner_col);
        Rect(x + inset, y + height - inset - it, width - inset * 2.0f, it, inner_col);
        Rect(x + inset, y + inset, it, height - inset * 2.0f, inner_col);
        Rect(x + width - inset - it, y + inset, it, height - inset * 2.0f, inner_col);
    }

    // 4. Four corner tarnished-gold finials
    const float corner = t * 3.2f;
    const HudColor gold = HudColor::TarnishedGold();
    Rect(x - t * 0.5f, y - t * 0.5f, corner, corner, gold);
    Rect(x + width - corner + t * 0.5f, y - t * 0.5f, corner, corner, gold);
    Rect(x - t * 0.5f, y + height - corner + t * 0.5f, corner, corner, gold);
    Rect(x + width - corner + t * 0.5f, y + height - corner + t * 0.5f, corner, corner, gold);
}

void Hud::GothicDivider(float x, float y, float width, std::uint32_t scale, HudColor line_colour,
                        HudColor gem_colour) {
    if (width <= 0.0f) { return; }
    const float px = static_cast<float>(scale == 0 ? 1u : scale);
    const float line_h = std::max(1.5f, px * 0.45f);
    const float mid_x = x + width * 0.5f;
    const float gap = px * 5.0f;
    if (width > gap * 2.5f) {
        Rect(x, y, (width - gap * 2.0f) * 0.5f, line_h, line_colour);
        Rect(mid_x + gap, y, (width - gap * 2.0f) * 0.5f, line_h, line_colour);
    } else {
        Rect(x, y, width, line_h, line_colour);
    }
    // End finials
    Rect(x, y - px * 0.5f, px * 1.2f, line_h + px, line_colour);
    Rect(x + width - px * 1.2f, y - px * 0.5f, px * 1.2f, line_h + px, line_colour);
    // Central Caryll diamond clasp
    Rect(mid_x - px * 2.2f, y - px * 0.55f, px * 4.4f, line_h + px * 1.1f, line_colour);
    Rect(mid_x - px * 1.1f, y - px * 1.35f, px * 2.2f, line_h + px * 2.7f, gem_colour);
}

void Hud::HuntersMark(float cx, float cy, std::uint32_t scale, HudColor rune_colour,
                      HudColor glow_colour) {
    const float px = static_cast<float>(scale == 0 ? 1u : scale) * 0.75f;
    constexpr std::uint32_t kCols = 9;
    constexpr std::uint32_t kRows = 13;
    const float x0 = cx - (static_cast<float>(kCols) * px) * 0.5f;
    const float y0 = cy - (static_cast<float>(kRows) * px) * 0.5f;

    // Subtle blood-crimson halo behind the mark
    Rect(x0 - px * 1.5f, y0 - px, static_cast<float>(kCols + 3) * px,
         static_cast<float>(kRows + 2) * px,
         HudColor{glow_colour.r * 0.45f, glow_colour.g * 0.25f, glow_colour.b * 0.25f, 0.55f});

    for (std::uint32_t r = 0; r < kRows; ++r) {
        const char* row_str = kHuntersMarkRows[r];
        std::uint32_t c = 0;
        while (c < kCols) {
            if (row_str[c] != '#') {
                ++c;
                continue;
            }
            std::uint32_t run = 0;
            while (c + run < kCols && row_str[c + run] == '#') {
                ++run;
            }
            Rect(x0 + static_cast<float>(c) * px, y0 + static_cast<float>(r) * px,
                 static_cast<float>(run) * px, px, rune_colour);
            c += run;
        }
    }
}

void Hud::Text(float x, float y, std::uint32_t scale, std::string_view text, HudColor colour) {
    if (scale == 0) { scale = 1; }
    const float pixel = static_cast<float>(scale);
    float pen = x;
    for (const char character : text) {
        const Glyph* glyph = Find(character);
        for (std::uint32_t row = 0; row < HudFont::kGlyphHeight; ++row) {
            const std::uint8_t mask = RowMask(*glyph, row);
            if (mask == 0) { continue; }
            // Runs of ink in a row become one rect: fewer quads, same picture.
            std::uint32_t column = 0;
            while (column < HudFont::kGlyphWidth) {
                if ((mask & (1u << (HudFont::kGlyphWidth - 1 - column))) == 0) {
                    ++column;
                    continue;
                }
                std::uint32_t run = 0;
                while (column + run < HudFont::kGlyphWidth &&
                       (mask & (1u << (HudFont::kGlyphWidth - 1 - column - run))) != 0) {
                    ++run;
                }
                Rect(pen + static_cast<float>(column) * pixel,
                     y + static_cast<float>(row) * pixel, static_cast<float>(run) * pixel, pixel,
                     colour);
                column += run;
            }
        }
        pen += static_cast<float>(HudFont::kColumns) * pixel;
    }
}

void Hud::Row(float x, float y, float width, std::uint32_t scale, std::string_view label,
              std::string_view value, HudColor value_colour) {
    Text(x, y, scale, label, HudColor::AshSilver());
    const float value_width = TextWidth(value, scale);
    Text(x + width - value_width, y, scale, value, value_colour);
}

void Hud::Status(float x, float y, std::uint32_t scale, bool ok, std::string_view text) {
    const float box = static_cast<float>(HudFont::kGlyphHeight * scale);
    Rect(x, y, box, box, ok ? HudColor::Green() : HudColor::Red());
    Text(x + box + static_cast<float>(scale) * 3.0f, y, scale, text,
         ok ? HudColor::BoneIvory() : HudColor::Amber());
}

namespace {

// Crisp 5x7 mixed-case proportional geometric sans-serif font (7 rows, bit 4 = left column).
struct UiGlyph {
    char ch;
    std::uint8_t width;  // ink width in columns (1..5); advance = width + 1
    std::uint8_t rows[7];
};

constexpr UiGlyph kUiGlyphs[] = {
    {' ', 2, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'!', 1, {0x10, 0x10, 0x10, 0x10, 0x10, 0x00, 0x10}},
    {'"', 3, {0x14, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'#', 5, {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00}},
    {'%', 5, {0x19, 0x1A, 0x04, 0x04, 0x0B, 0x13, 0x00}},
    {'&', 5, {0x0C, 0x12, 0x0C, 0x15, 0x12, 0x12, 0x0D}},
    {'\'', 1, {0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'(', 2, {0x08, 0x10, 0x10, 0x10, 0x10, 0x10, 0x08}},
    {')', 2, {0x10, 0x08, 0x08, 0x08, 0x08, 0x08, 0x10}},
    {'*', 5, {0x00, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0x00}},
    {'+', 5, {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {',', 2, {0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x10}},
    {'-', 4, {0x00, 0x00, 0x00, 0x1E, 0x00, 0x00, 0x00}},
    {'.', 1, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10}},
    {'/', 4, {0x02, 0x04, 0x04, 0x08, 0x08, 0x10, 0x10}},
    {'0', 5, {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', 3, {0x08, 0x18, 0x08, 0x08, 0x08, 0x08, 0x1C}},
    {'2', 5, {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
    {'3', 5, {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}},
    {'4', 5, {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', 5, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', 5, {0x0E, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x0E}},
    {'7', 5, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', 5, {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', 5, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {':', 1, {0x00, 0x00, 0x10, 0x00, 0x00, 0x10, 0x00}},
    {';', 2, {0x00, 0x00, 0x08, 0x00, 0x00, 0x08, 0x10}},
    {'<', 4, {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}},
    {'=', 4, {0x00, 0x00, 0x1E, 0x00, 0x1E, 0x00, 0x00}},
    {'>', 4, {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10}},
    {'?', 5, {0x0E, 0x11, 0x02, 0x04, 0x04, 0x00, 0x04}},
    {'@', 5, {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E}},
    {'A', 5, {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', 5, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', 5, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', 5, {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', 4, {0x1E, 0x10, 0x10, 0x1C, 0x10, 0x10, 0x1E}},
    {'F', 4, {0x1E, 0x10, 0x10, 0x1C, 0x10, 0x10, 0x10}},
    {'G', 5, {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', 5, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', 3, {0x1C, 0x08, 0x08, 0x08, 0x08, 0x08, 0x1C}},
    {'J', 4, {0x02, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}},
    {'K', 5, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', 4, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1E}},
    {'M', 5, {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', 5, {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', 5, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', 5, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', 5, {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', 5, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', 5, {0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E}},
    {'T', 5, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', 5, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', 5, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', 5, {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', 5, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', 5, {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', 5, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'[', 3, {0x1C, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1C}},
    {'\\', 4, {0x10, 0x10, 0x08, 0x08, 0x04, 0x04, 0x02}},
    {']', 3, {0x1C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1C}},
    {'_', 5, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F}},
    {'a', 4, {0x00, 0x00, 0x0C, 0x02, 0x0E, 0x12, 0x0F}},
    {'b', 4, {0x10, 0x10, 0x1C, 0x12, 0x12, 0x12, 0x1C}},
    {'c', 4, {0x00, 0x00, 0x0E, 0x10, 0x10, 0x10, 0x0E}},
    {'d', 4, {0x02, 0x02, 0x0E, 0x12, 0x12, 0x12, 0x0E}},
    {'e', 4, {0x00, 0x00, 0x0C, 0x12, 0x1E, 0x10, 0x0E}},
    {'f', 3, {0x04, 0x08, 0x1C, 0x08, 0x08, 0x08, 0x08}},
    {'g', 4, {0x00, 0x00, 0x0E, 0x12, 0x0E, 0x02, 0x0C}},
    {'h', 4, {0x10, 0x10, 0x1C, 0x12, 0x12, 0x12, 0x12}},
    {'i', 1, {0x10, 0x00, 0x10, 0x10, 0x10, 0x10, 0x10}},
    {'j', 2, {0x08, 0x00, 0x08, 0x08, 0x08, 0x08, 0x10}},
    {'k', 4, {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}},
    {'l', 2, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x08}},
    {'m', 5, {0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x11}},
    {'n', 4, {0x00, 0x00, 0x1C, 0x12, 0x12, 0x12, 0x12}},
    {'o', 4, {0x00, 0x00, 0x0C, 0x12, 0x12, 0x12, 0x0C}},
    {'p', 4, {0x00, 0x00, 0x1C, 0x12, 0x1C, 0x10, 0x10}},
    {'q', 4, {0x00, 0x00, 0x0E, 0x12, 0x0E, 0x02, 0x02}},
    {'r', 3, {0x00, 0x00, 0x14, 0x18, 0x10, 0x10, 0x10}},
    {'s', 4, {0x00, 0x00, 0x0E, 0x10, 0x0C, 0x02, 0x1C}},
    {'t', 3, {0x08, 0x08, 0x1C, 0x08, 0x08, 0x08, 0x04}},
    {'u', 4, {0x00, 0x00, 0x12, 0x12, 0x12, 0x12, 0x0E}},
    {'v', 5, {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'w', 5, {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A}},
    {'x', 4, {0x00, 0x00, 0x12, 0x0C, 0x0C, 0x12, 0x12}},
    {'y', 4, {0x00, 0x00, 0x12, 0x12, 0x0E, 0x02, 0x0C}},
    {'z', 4, {0x00, 0x00, 0x1E, 0x04, 0x08, 0x10, 0x1E}},
    {'|', 1, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10}},
};

const UiGlyph* FindUiGlyph(char c) {
    for (const UiGlyph& g : kUiGlyphs) {
        if (g.ch == c) return &g;
    }
    const char upper = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const UiGlyph& g : kUiGlyphs) {
        if (g.ch == upper) return &g;
    }
    return &kUiGlyphs[0];
}

}  // namespace

float Hud::UiTextWidth(std::string_view text, float scale) {
    if (text.empty()) return 0.0f;
    if (scale <= 0.0f) scale = 1.0f;
    float cols = 0.0f;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const UiGlyph* g = FindUiGlyph(text[i]);
        cols += static_cast<float>(g->width);
        if (i + 1 < text.size()) cols += 1.25f;
    }
    return cols * scale;
}

float Hud::UiTextHeight(float scale) {
    if (scale <= 0.0f) scale = 1.0f;
    return 7.0f * scale;
}

void Hud::UiText(float x, float y, float scale, std::string_view text, HudColor colour) {
    if (scale <= 0.0f) scale = 1.0f;
    float pen = x;
    for (const char ch : text) {
        const UiGlyph* g = FindUiGlyph(ch);
        for (std::uint32_t row = 0; row < 7u; ++row) {
            const std::uint8_t mask = g->rows[row];
            if (mask == 0) continue;
            std::uint32_t col = 0;
            while (col < g->width) {
                if ((mask & (1u << (4u - col))) == 0) {
                    ++col;
                    continue;
                }
                std::uint32_t run = 0;
                while (col + run < g->width && (mask & (1u << (4u - col - run))) != 0) {
                    ++run;
                }
                Rect(pen + static_cast<float>(col) * scale,
                     y + static_cast<float>(row) * scale,
                     static_cast<float>(run) * scale, scale, colour);
                col += run;
            }
        }
        pen += (static_cast<float>(g->width) + 1.25f) * scale;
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
    // Smooth horizontal corner strips (6 steps per corner balances roundness & quad count).
    const int steps = std::clamp(static_cast<int>(std::ceil(r * 0.45f)), 3, 8);
    const float step_h = r / static_cast<float>(steps);
    for (int i = 0; i < steps; ++i) {
        const float y_mid = (static_cast<float>(i) + 0.5f) * step_h;
        const float dy = r - y_mid;
        const float dx = std::sqrt(std::max(0.0f, r * r - dy * dy));
        const float inset = std::max(0.0f, r - dx);
        const float strip_w = width - inset * 2.0f;
        if (strip_w <= 0.0f) continue;
        // Top strip
        Rect(x + inset, y + static_cast<float>(i) * step_h, strip_w, step_h + 0.35f, colour);
        // Bottom strip
        Rect(x + inset, y + height - static_cast<float>(i + 1) * step_h - 0.35f, strip_w,
             step_h + 0.35f, colour);
    }
}

void Hud::GlassCard(float x, float y, float width, float height, float radius, HudColor fill,
                    HudColor border) {
    if (width <= 0.0f || height <= 0.0f) return;
    // Soft ambient elevation shadow (2 layered rounded silhouettes).
    RoundedPanel(x - 6.0f, y + 10.0f, width + 12.0f, height + 10.0f, radius + 5.0f,
                 HudColor{0.0f, 0.0f, 0.0f, 0.24f});
    RoundedPanel(x - 2.0f, y + 4.0f, width + 4.0f, height + 4.0f, radius + 2.0f,
                 HudColor{0.0f, 0.0f, 0.0f, 0.34f});
    // Outer 1px hairline border.
    const float b = std::max(1.25f, width * 0.0012f);
    RoundedPanel(x - b, y - b, width + b * 2.0f, height + b * 2.0f, radius + b, border);
    // Main frosted glass body.
    RoundedPanel(x, y, width, height, radius, fill);
    // Subtle Apple top specular rim sheen.
    const float sheen_inset = std::min(radius, width * 0.2f);
    if (width > sheen_inset * 2.0f) {
        Rect(x + sheen_inset, y, width - sheen_inset * 2.0f, std::max(1.0f, b),
             HudColor::AppleSpecHighlight());
    }
}

void Hud::ToggleSwitch(float x, float y, float height, bool on, bool focused) {
    if (height <= 2.0f) return;
    const float w = height * 1.75f;
    const float r = height * 0.5f;
    const HudColor track = on ? HudColor::AppleGreen()
                              : (focused ? HudColor{0.34f, 0.34f, 0.37f, 1.0f}
                                         : HudColor{0.23f, 0.23f, 0.25f, 1.0f});
    RoundedPanel(x, y, w, height, r, track);
    const float pad = std::max(2.0f, height * 0.12f);
    const float knob_d = height - pad * 2.0f;
    const float knob_x = on ? (x + w - pad - knob_d) : (x + pad);
    const float knob_y = y + pad;
    // Subtle knob drop shadow
    RoundedPanel(knob_x, knob_y + 1.0f, knob_d, knob_d, knob_d * 0.5f,
                 HudColor{0.0f, 0.0f, 0.0f, 0.28f});
    RoundedPanel(knob_x, knob_y, knob_d, knob_d, knob_d * 0.5f, HudColor::White());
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
    const float stroke = std::max(1.5f, size * 0.18f);
    const int steps = 4;
    const float half = size * 0.5f;
    for (int i = 0; i < steps; ++i) {
        const float frac = static_cast<float>(i) / static_cast<float>(steps);
        const float dx = frac * half;
        const float dy_top = frac * half;
        const float dy_bot = size - stroke - frac * half;
        Rect(x + dx, y + dy_top, stroke, stroke, colour);
        Rect(x + dx, y + dy_bot, stroke, stroke, colour);
    }
    Rect(x + half, y + half - stroke * 0.5f, stroke, stroke, colour);
}

}  // namespace bbx::platform
