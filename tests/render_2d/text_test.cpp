// SPDX-License-Identifier: Apache-2.0
// Text shaping and the MSDF glyph atlas (Charter §14.3) against the bundled Noto fonts.

#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace r2d = kagami::render_2d;

namespace {

std::vector<std::byte> readFont(const char* name) {
    const std::filesystem::path path = std::filesystem::path(KAGAMI_FONT_DIR) / name;
    std::ifstream file(path, std::ios::binary);
    REQUIRE_MESSAGE(file.good(), "missing font " << path.string());
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    std::vector<std::byte> out(bytes.size());
    std::ranges::transform(bytes, out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

r2d::FontId addFont(r2d::FontLibrary& library, const char* name) {
    auto id = library.addFont(readFont(name));
    REQUIRE(id.has_value());
    return *id;
}

struct Fonts {
    r2d::FontLibrary library;
    r2d::FontId latin = addFont(library, "NotoSans-Regular.ttf");
    r2d::FontId arabic = addFont(library, "NotoSansArabic-Regular.ttf");
    r2d::FontId hebrew = addFont(library, "NotoSansHebrew-Regular.ttf");
    r2d::FontId cjk = addFont(library, "NotoSansSC-Regular.otf");
    std::array<r2d::FontId, 4> chain{latin, arabic, hebrew, cjk};

    [[nodiscard]] r2d::ShapedLine shape(const std::string& text, float size = 32.0F) const {
        auto line = r2d::shapeLine(library, chain, text, size);
        REQUIRE_MESSAGE(line.has_value(), line.error().message);
        return *line;
    }
};

const Fonts& fonts() {
    static const Fonts instance;
    return instance;
}

bool increasingX(const r2d::ShapedLine& line) {
    return std::ranges::is_sorted(line.glyphs, {}, &r2d::ShapedGlyph::x);
}

} // namespace

TEST_CASE("Latin text shapes left to right with the first font") {
    const r2d::ShapedLine line = fonts().shape("Kagami");
    REQUIRE(line.glyphs.size() == 6);
    CHECK(std::ranges::all_of(line.glyphs,
                              [](const r2d::ShapedGlyph& g) { return g.font == fonts().latin; }));
    CHECK(increasingX(line));
    CHECK(line.glyphs.front().cluster == 0);
    CHECK(line.glyphs.back().cluster == 5);
    CHECK(line.width > 0.0F);
    CHECK(line.metrics.ascent > 0.0F);
    CHECK(line.metrics.descent > 0.0F);
    // Advances scale linearly with the pixel size.
    CHECK(fonts().shape("Kagami", 64.0F).width == doctest::Approx(2.0F * line.width).epsilon(1e-4));
}

TEST_CASE("CJK characters fall back to the CJK font, spaces stay with the first font") {
    const r2d::ShapedLine line = fonts().shape("你好 world");
    REQUIRE(line.glyphs.size() == 8);
    CHECK(line.glyphs[0].font == fonts().cjk);
    CHECK(line.glyphs[1].font == fonts().cjk);
    CHECK(line.glyphs[2].font == fonts().latin); // The space.
    CHECK(line.glyphs[3].font == fonts().latin);
    CHECK(increasingX(line));
    CHECK(line.glyphs[1].cluster == 3); // UTF-8 byte offsets.
    CHECK(line.glyphs[2].cluster == 6);
}

TEST_CASE("Arabic joins and runs right to left") {
    // "سلام": four letters, each in a contextual form.
    const r2d::ShapedLine line = fonts().shape("سلام");
    REQUIRE_FALSE(line.glyphs.empty());
    CHECK(std::ranges::all_of(line.glyphs,
                              [](const r2d::ShapedGlyph& g) { return g.font == fonts().arabic; }));
    CHECK(increasingX(line));
    // Visual order is the reverse of logical order: the leftmost glyph is the last letter.
    CHECK(line.glyphs.front().cluster > line.glyphs.back().cluster);
    CHECK(line.glyphs.back().cluster == 0);
    // The initial form of seen differs from its isolated form.
    const r2d::ShapedLine isolated = fonts().shape("س");
    REQUIRE(isolated.glyphs.size() == 1);
    CHECK(line.glyphs.back().glyph != isolated.glyphs.front().glyph);
}

TEST_CASE("Mixed directions keep the Latin runs in order around a reversed Hebrew run") {
    // "abc אבג def" in a left-to-right paragraph.
    const std::string text = "abc אבג def";
    const r2d::ShapedLine line = fonts().shape(text);
    REQUIRE(line.glyphs.size() == 11);
    CHECK(increasingX(line));
    std::vector<std::uint32_t> clusters;
    std::ranges::transform(line.glyphs, std::back_inserter(clusters), &r2d::ShapedGlyph::cluster);
    // a b c ␠ ג ב א ␠ d e f: the Hebrew letters (2 bytes each, from byte 4) are reversed.
    const std::vector<std::uint32_t> expected{0, 1, 2, 3, 8, 6, 4, 10, 11, 12, 13};
    CHECK(clusters == expected);
    CHECK(line.glyphs[4].font == fonts().hebrew);
}

TEST_CASE("A combining mark stays with its base character's font") {
    // e + U+0301 COMBINING ACUTE ACCENT.
    const r2d::ShapedLine line = fonts().shape("é");
    REQUIRE_FALSE(line.glyphs.empty());
    CHECK(std::ranges::all_of(line.glyphs,
                              [](const r2d::ShapedGlyph& g) { return g.font == fonts().latin; }));
}

TEST_CASE("shapeLine rejects invalid UTF-8 and paragraph separators") {
    const auto bad = r2d::shapeLine(fonts().library, fonts().chain, "\xC3\x28", 16.0F);
    REQUIRE_FALSE(bad.has_value());
    CHECK((bad.error().code == kagami::ErrorCode::InvalidArgument));
    const auto overlong = r2d::shapeLine(fonts().library, fonts().chain, "\xC0\xAF", 16.0F);
    CHECK_FALSE(overlong.has_value());
    const auto twoLines = r2d::shapeLine(fonts().library, fonts().chain, "a\nb", 16.0F);
    CHECK_FALSE(twoLines.has_value());
    const auto empty = r2d::shapeLine(fonts().library, fonts().chain, "", 16.0F);
    REQUIRE(empty.has_value());
    CHECK(empty->glyphs.empty());
}

TEST_CASE("addFont rejects bytes that are not a font") {
    r2d::FontLibrary library;
    const std::array<std::byte, 16> junk{};
    const auto added = library.addFont(junk);
    REQUIRE_FALSE(added.has_value());
    CHECK((added.error().code == kagami::ErrorCode::InvalidArgument));
}

namespace {

// Median of the three MSDF channels at (x, y), in [0, 1]: > 0.5 inside the outline.
float coverage(const r2d::GlyphMsdf& msdf, std::uint32_t x, std::uint32_t y) {
    const auto t = std::span(msdf.rgba).subspan(((std::size_t{y} * msdf.width) + x) * 4, 3);
    const std::array<std::uint8_t, 3> c{t[0], t[1], t[2]};
    return static_cast<float>(
               std::max(std::min(c[0], c[1]), std::min(std::max(c[0], c[1]), c[2]))) /
           255.0F;
}

} // namespace

TEST_CASE("The MSDF of 'O' is inside on its ring and outside in its counter") {
    const r2d::ShapedLine line = fonts().shape("O");
    REQUIRE(line.glyphs.size() == 1);
    constexpr float kEm = 64.0F;
    constexpr float kRange = 4.0F;
    const auto msdf =
        r2d::renderGlyphMsdf(fonts().library, fonts().latin, line.glyphs[0].glyph, kEm, kRange);
    REQUIRE(msdf.has_value());
    REQUIRE(msdf->width > 2 * static_cast<std::uint32_t>(kRange));
    REQUIRE(msdf->rgba.size() == std::size_t{msdf->width} * msdf->height * 4);
    const std::uint32_t cx = msdf->width / 2;
    const std::uint32_t cy = msdf->height / 2;
    CHECK(coverage(*msdf, cx, cy) < 0.5F); // The counter.
    CHECK(coverage(*msdf, 0, 0) < 0.5F);   // The padding.
    // Walking right from the center crosses the ring: some texel on that row is inside.
    bool inside = false;
    for (std::uint32_t x = cx; x < msdf->width; ++x) {
        inside = inside || coverage(*msdf, x, cy) > 0.5F;
    }
    CHECK(inside);
    // The image sits on the baseline: its top is above it (negative), its bottom below the
    // baseline by at most the padding plus the overshoot.
    CHECK(msdf->top < 0.0F);
    CHECK(msdf->top + static_cast<float>(msdf->height) == doctest::Approx(kRange).epsilon(0.5));
}

TEST_CASE("A space has no MSDF image") {
    const r2d::ShapedLine line = fonts().shape(" ");
    REQUIRE(line.glyphs.size() == 1);
    const auto msdf =
        r2d::renderGlyphMsdf(fonts().library, fonts().latin, line.glyphs[0].glyph, 32.0F, 4.0F);
    REQUIRE(msdf.has_value());
    CHECK(msdf->width == 0);
    CHECK(msdf->rgba.empty());
}

TEST_CASE("The glyph atlas packs on demand, caches, and reports dirty regions") {
    r2d::GlyphAtlas atlas(r2d::GlyphAtlasDesc{.width = 256, .height = 256});
    const r2d::ShapedLine line = fonts().shape("你好Ag");
    std::vector<r2d::AtlasRect> rects;
    for (const r2d::ShapedGlyph& g : line.glyphs) {
        const auto placed = atlas.glyph(fonts().library, g.font, g.glyph);
        REQUIRE(placed.has_value());
        rects.push_back(placed->rect);
    }
    // No two rectangles overlap, and all lie inside the page.
    for (std::size_t i = 0; i < rects.size(); ++i) {
        CHECK(rects[i].x + rects[i].width <= 256);
        CHECK(rects[i].y + rects[i].height <= 256);
        for (std::size_t j = i + 1; j < rects.size(); ++j) {
            const bool apart = rects[i].x + rects[i].width <= rects[j].x ||
                               rects[j].x + rects[j].width <= rects[i].x ||
                               rects[i].y + rects[i].height <= rects[j].y ||
                               rects[j].y + rects[j].height <= rects[i].y;
            CHECK(apart);
        }
    }
    const r2d::AtlasRect dirty = atlas.takeDirty();
    CHECK(dirty.width > 0);
    CHECK(dirty.height > 0);
    // A second lookup hits the cache: same place, nothing new to upload.
    const auto again = atlas.glyph(fonts().library, line.glyphs[0].font, line.glyphs[0].glyph);
    REQUIRE(again.has_value());
    CHECK(again->rect.x == rects[0].x);
    CHECK(again->rect.y == rects[0].y);
    CHECK(atlas.takeDirty().width == 0);
}

TEST_CASE("A full atlas page reports OutOfMemory") {
    r2d::GlyphAtlas atlas(r2d::GlyphAtlasDesc{.width = 64, .height = 64, .emSize = 32.0F});
    const r2d::ShapedLine line = fonts().shape("天地玄黄宇宙洪荒");
    bool full = false;
    for (const r2d::ShapedGlyph& g : line.glyphs) {
        const auto placed = atlas.glyph(fonts().library, g.font, g.glyph);
        if (!placed) {
            CHECK((placed.error().code == kagami::ErrorCode::OutOfMemory));
            full = true;
            break;
        }
    }
    CHECK(full);
}
