// SPDX-License-Identifier: Apache-2.0
// Text shaping and the MSDF glyph atlas (Charter §14.3) against the bundled Noto fonts.

#include <kagami/core/jobs.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/text.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <utility>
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

TEST_CASE("Glyph fields are inside on strokes and outside elsewhere for TrueType and CFF fonts") {
    // Both have a counter: TrueType contours wind clockwise, CFF contours counterclockwise.
    for (const char* text : {"O", "\u53E3"}) {
        CAPTURE(text);
        const r2d::ShapedLine line = fonts().shape(text);
        REQUIRE(line.glyphs.size() == 1);
        const r2d::ShapedGlyph& glyph = line.glyphs.front();
        constexpr float kEm = 64.0F;
        constexpr float kPadding = kagami::gpu::kUiGlyphRange / 2.0F;
        const auto msdf = r2d::renderGlyphMsdf(fonts().library, glyph.font, glyph.glyph, kEm);
        REQUIRE(msdf.has_value());
        REQUIRE(msdf->width > static_cast<std::uint32_t>(kagami::gpu::kUiGlyphRange));
        REQUIRE(msdf->rgba.size() == std::size_t{msdf->width} * msdf->height * 4);
        const std::uint32_t cx = msdf->width / 2;
        const std::uint32_t cy = msdf->height / 2;
        CHECK(coverage(*msdf, cx, cy) < 0.5F); // The counter.
        CHECK(coverage(*msdf, 0, 0) < 0.05F);  // The padding.
        // Walking right from the center crosses the stroke, where the true distance in alpha
        // agrees with the median.
        bool inside = false;
        for (std::uint32_t x = cx; x < msdf->width; ++x) {
            const std::uint8_t alpha = msdf->rgba[(((std::size_t{cy} * msdf->width) + x) * 4) + 3];
            if (coverage(*msdf, x, cy) > 0.6F) {
                inside = true;
                CHECK(alpha > 127);
            }
        }
        CHECK(inside);
        // The image starts above the baseline and ends near it, below by the padding plus what
        // the glyph itself descends.
        CHECK(msdf->top < 0.0F);
        const float bottom = msdf->top + static_cast<float>(msdf->height);
        CHECK(bottom > kPadding);
        CHECK(bottom < kPadding + (0.1F * kEm));
    }
}

TEST_CASE("A space has no MSDF image") {
    const r2d::ShapedLine line = fonts().shape(" ");
    REQUIRE(line.glyphs.size() == 1);
    const auto msdf =
        r2d::renderGlyphMsdf(fonts().library, fonts().latin, line.glyphs[0].glyph, 32.0F);
    REQUIRE(msdf.has_value());
    CHECK(msdf->width == 0);
    CHECK(msdf->rgba.empty());
}

namespace {

struct Atlas {
    std::unique_ptr<kagami::JobSystem> jobs = [] {
        auto created = kagami::JobSystem::create({.workerCount = 4});
        REQUIRE(created.has_value());
        return std::move(*created);
    }();
    r2d::GlyphAtlas atlas;

    explicit Atlas(const r2d::GlyphAtlasDesc& desc) : atlas(fonts().library, *jobs, desc) {}

    /// One UI frame that looks up every glyph of `line`; returns those that are ready.
    std::vector<r2d::AtlasGlyph> frame(const r2d::ShapedLine& line) {
        atlas.beginFrame();
        std::vector<r2d::AtlasGlyph> found;
        for (const r2d::ShapedGlyph& g : line.glyphs) {
            if (const r2d::AtlasGlyph* entry = atlas.find(g.font, g.glyph)) {
                found.push_back(*entry);
            }
        }
        return found;
    }
    /// Two UI frames: the second has every glyph the pages have room for.
    std::vector<r2d::AtlasGlyph> show(const r2d::ShapedLine& line) {
        (void)frame(line);
        atlas.waitForGlyphs();
        return frame(line);
    }
};

bool overlap(const r2d::AtlasRect& a, const r2d::AtlasRect& b) {
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
           b.y < a.y + a.height;
}

} // namespace

TEST_CASE("The glyph atlas renders glyphs once, in jobs, and packs them without overlap") {
    Atlas a({.pageSize = 256});
    const r2d::ShapedLine line = fonts().shape("\u4F60\u597DA gA");
    CHECK(a.frame(line).empty()); // Requested, not ready.
    a.atlas.waitForGlyphs();
    const auto glyphs = a.frame(line);
    REQUIRE(glyphs.size() == 6);
    CHECK(a.atlas.pageCount() == 1);
    CHECK(glyphs[3].rect.width == 0); // The space.
    const std::span<const r2d::AtlasUpload> uploads = a.atlas.uploads();
    REQUIRE(uploads.size() == 4); // 'A' is shared and the space has no image.
    for (std::size_t i = 0; i < uploads.size(); ++i) {
        const r2d::AtlasRect& rect = uploads[i].rect;
        CHECK(rect.x + rect.width <= 256);
        CHECK(rect.y + rect.height <= 256);
        CHECK(uploads[i].rgba.size() == std::size_t{rect.width} * rect.height * 4);
        for (std::size_t j = i + 1; j < uploads.size(); ++j) {
            CHECK_FALSE(overlap(rect, uploads[j].rect));
        }
    }
    // A third frame hits the cache: same places, nothing new to upload.
    a.atlas.clearUploads();
    const auto again = a.frame(line);
    REQUIRE(again.size() == 6);
    CHECK(again[0].rect.x == glyphs[0].rect.x);
    CHECK(again[0].rect.y == glyphs[0].rect.y);
    CHECK(a.atlas.uploads().empty());
}

TEST_CASE("A full glyph atlas evicts its least recently used page, never one still shown") {
    // A page holds one CJK glyph of about 60 x 60 texels.
    Atlas a({.pageSize = 64, .maxPages = 2});
    const r2d::ShapedLine first = fonts().shape("\u5929");
    const r2d::ShapedLine second = fonts().shape("\u5730");
    const r2d::ShapedLine third = fonts().shape("\u7384");
    REQUIRE(a.show(first).size() == 1);
    REQUIRE(a.show(second).size() == 1);
    REQUIRE(a.atlas.pageCount() == 2);
    CHECK(a.atlas.uploads().size() == 2);

    // The page of `first` goes, with its pending upload; the one shown last frame stays.
    const auto shown = a.show(third);
    REQUIRE(shown.size() == 1);
    CHECK(shown.front().page == 0);
    CHECK(a.atlas.uploads().size() == 2);
    CHECK(a.frame(second).size() == 1);

    // While both pages are on screen a new glyph waits; it gets in once one is not shown.
    r2d::ShapedLine all;
    for (const r2d::ShapedLine* line : {&first, &second, &third}) {
        all.glyphs.push_back(line->glyphs.front());
    }
    CHECK(a.show(all).size() == 2);
    CHECK(a.frame(all).size() == 2);
    CHECK(a.frame(first).empty());
    CHECK(a.frame(first).size() == 1);
}
