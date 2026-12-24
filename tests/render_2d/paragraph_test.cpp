// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace r2d = kagami::render_2d;

namespace {

r2d::FontId addFont(r2d::FontLibrary& library, const char* name) {
    std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / name, std::ios::binary);
    REQUIRE_MESSAGE(file.good(), "missing font " << name);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    auto id = library.addFont(std::as_bytes(std::span(bytes)));
    REQUIRE(id.has_value());
    return *id;
}

struct Fonts {
    r2d::FontLibrary library;
    r2d::FontId latin = addFont(library, "NotoSans-Regular.ttf");
    r2d::FontId arabic = addFont(library, "NotoSansArabic-Regular.ttf");
    r2d::FontId hebrew = addFont(library, "NotoSansHebrew-Regular.ttf");
    r2d::FontId chinese = addFont(library, "NotoSansSC-Regular.otf");
    std::array<r2d::FontId, 4> chain{latin, arabic, hebrew, chinese};

    [[nodiscard]] r2d::TextLayout layout(std::string_view text, float width,
                                         r2d::TextAlign align = r2d::TextAlign::Start) const {
        const auto result = r2d::layoutParagraph(library, chain, {}, text, width, align);
        REQUIRE(result.has_value());
        return *result;
    }
};

const Fonts& fonts() {
    static const Fonts instance;
    return instance;
}

r2d::TextCaret requireCaret(const r2d::TextLayout& layout, std::uint32_t byte,
                            r2d::CaretAffinity affinity = r2d::CaretAffinity::Downstream) {
    const auto found = layout.caretAt(byte, affinity);
    if (found.has_value()) {
        return *found;
    }
    FAIL("missing caret at byte " << byte);
    return {};
}

} // namespace

TEST_CASE("Chinese kinsoku keeps closing punctuation with the preceding character") {
    constexpr std::string_view kSource = "甲乙。丙丁";
    const auto result = fonts().layout(kSource, 32.2F); // two full-width characters
    REQUIRE(result.lines.size() == 3);
    CHECK(result.lines[0].endByte == 3);
    CHECK(result.lines[1].beginByte == 3);
    CHECK(result.lines[1].endByte == 9);
    CHECK(result.lines[2].beginByte == 9);
}

TEST_CASE("Arabic forced wraps re-shape the joining forms on both sides") {
    constexpr std::string_view kSource = "سسسس";
    const auto result = fonts().layout(kSource, 1.0F);
    REQUIRE(result.lines.size() == 4);
    const auto isolated = r2d::shapeLine(fonts().library, fonts().chain, "س", 16.0F);
    REQUIRE(isolated.has_value());
    REQUIRE(isolated->glyphs.size() == 1);
    for (std::size_t i = 0; i < result.lines.size(); ++i) {
        REQUIRE(result.lines[i].glyphs.size() == 1);
        CHECK(result.lines[i].glyphs[0].glyph.glyph == isolated->glyphs[0].glyph);
        CHECK(result.lines[i].glyphs[0].glyph.cluster == i * 2);
    }
}

TEST_CASE("Mixed bidi uses line order while aligning to the paragraph direction") {
    const auto result = fonts().layout("abc אבג def", 37.0F);
    REQUIRE(result.lines.size() == 3);
    REQUIRE(result.lines[1].glyphs.size() == 4);
    const auto& rtl = result.lines[1].glyphs;
    CHECK(rtl[0].glyph.cluster == 8);
    CHECK(rtl[1].glyph.cluster == 6);
    CHECK(rtl[2].glyph.cluster == 4);
    CHECK(rtl[3].glyph.cluster == 10); // L1 puts trailing space at the visual right.
    const auto start = fonts().layout("אבג abc", 150.0F, r2d::TextAlign::Start);
    const auto end = fonts().layout("אבג abc", 150.0F, r2d::TextAlign::End);
    const auto center = fonts().layout("אבג abc", 150.0F, r2d::TextAlign::Center);
    CHECK(start.lines[0].carets.front().x == doctest::Approx(150.0F - start.lines[0].width));
    CHECK(end.lines[0].carets.front().x == doctest::Approx(0.0F));
    CHECK(center.lines[0].carets.front().x ==
          doctest::Approx((150.0F - center.lines[0].width) / 2));
}

TEST_CASE("Emergency wrapping never splits combining or emoji graphemes") {
    constexpr std::string_view kSource = "éx👩‍👩‍👧‍👦y";
    const auto result = fonts().layout(kSource, 1.0F);
    REQUIRE(result.lines.size() == 4);
    CHECK(result.lines[0].endByte == 3);
    CHECK(result.lines[1].endByte == 4);
    CHECK(result.lines[2].endByte == kSource.size() - 1);
    CHECK_FALSE(result.caretAt(1).has_value());
    CHECK_FALSE(result.caretAt(8).has_value());
}

TEST_CASE("Caret hit testing round trips and keeps wrap affinity") {
    const auto result = fonts().layout("cat dog", 35.0F);
    REQUIRE(result.lines.size() == 2);
    REQUIRE(result.lines[0].endByte == 4);
    const auto upstream = requireCaret(result, 4, r2d::CaretAffinity::Upstream);
    const auto downstream = requireCaret(result, 4);
    CHECK(upstream.line == 0);
    CHECK(downstream.line == 1);
    for (const auto byte : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U}) {
        const auto caret = requireCaret(result, byte);
        const auto hit = result.hitTest(caret.stop.x, result.lines[caret.line].baselineY);
        CHECK(hit.stop.byteOffset == byte);
        CHECK(hit.line == caret.line);
    }
}

TEST_CASE("Styled graphemes carry their own glyph styling and line metrics") {
    const std::array styles{
        r2d::TextStyleRun{.beginByte = 1,
                          .endByte = 2,
                          .style = {.color = 0x0099FFFFU, .pixelSize = 36.0F, .underline = true},
                          .fallback = {}}};
    const auto result = r2d::layoutParagraph(fonts().library, fonts().chain, styles, "ava", 200.0F,
                                             r2d::TextAlign::Start);
    REQUIRE(result.has_value());
    const auto& line = result->lines[0];
    REQUIRE(line.glyphs.size() == 3);
    CHECK(line.glyphs[1].style.underline);
    CHECK(line.glyphs[1].style.color == 0x0099FFFFU);
    CHECK(line.metrics.ascent ==
          doctest::Approx(fonts().library.metrics(fonts().latin, 36.0F).ascent));
}

TEST_CASE("Hard breaks produce no separator glyph and preserve empty lines") {
    const auto result = fonts().layout("a\r\n\nb\u2028", 90.0F);
    REQUIRE(result.lines.size() == 4);
    CHECK(result.lines[0].endByte == 1);
    CHECK(result.lines[0].glyphs.size() == 1);
    CHECK(result.lines[1].beginByte == 3);
    CHECK(result.lines[1].glyphs.empty());
    CHECK(result.lines[2].beginByte == 4);
    CHECK(result.lines[2].glyphs.size() == 1);
    CHECK(result.lines[3].beginByte == 8);
    CHECK(result.lines[3].glyphs.empty());
    CHECK(fonts().layout("", 90.0F).lines.size() == 1);
}

TEST_CASE("Paragraph rejects invalid UTF-8 and a style split inside a codepoint") {
    const auto bad = r2d::layoutParagraph(fonts().library, fonts().chain, {}, "\xC0\x80", 100.0F,
                                          r2d::TextAlign::Start);
    REQUIRE_FALSE(bad.has_value());
    CHECK((bad.error().code == kagami::ErrorCode::InvalidArgument));
    const std::array styles{
        r2d::TextStyleRun{.beginByte = 1, .endByte = 2, .style = {}, .fallback = {}}};
    CHECK_FALSE(r2d::layoutParagraph(fonts().library, fonts().chain, styles, "é", 100.0F,
                                     r2d::TextAlign::Start)
                    .has_value());
}

TEST_CASE("A cut paragraph ends in an ellipsis that fits") {
    const auto cut = [](std::string_view text, float width, std::size_t lines = 1) {
        auto result = r2d::layoutParagraph(fonts().library, fonts().chain, {}, text, width,
                                           r2d::TextAlign::Start, lines);
        REQUIRE(result.has_value());
        REQUIRE(result->lines.size() <= lines);
        CHECK(result->lines.back().width <= width);
        return *result;
    };
    const auto ellipsis = [](r2d::FontId font) {
        const std::array chain{font};
        const auto shaped = r2d::shapeLine(fonts().library, chain, "\u2026", 16.0F);
        REQUIRE(shaped.has_value());
        return shaped->glyphs[0].glyph;
    };

    SUBCASE("only when the text does not fit") {
        CHECK(cut("cat dog", 200.0F).lines[0].endByte == 7);
        CHECK(cut("cat dog", 200.0F).lines[0].glyphs.size() == 7);
        CHECK(cut("cat\n", 200.0F).lines[0].glyphs.size() == 3);
    }
    SUBCASE("inside a word, at the last cluster that leaves room") {
        const auto line = cut("cat wonderful", 80.0F).lines[0];
        CHECK(line.endByte > 5);
        CHECK(line.endByte < 13);
        CHECK(line.glyphs.back().glyph.glyph == ellipsis(fonts().latin));
        CHECK(line.glyphs.back().glyph.cluster == line.endByte);
        const auto longer = fonts().layout(
            std::string("cat wonderful").substr(0, line.endByte + 1) + "\u2026", 1000.0F);
        CHECK(longer.lines[0].width > 80.0F);
        CHECK(line.carets.back().byteOffset == line.endByte);
    }
    SUBCASE("without the space before the cut") {
        const float width = fonts().layout("cat \u2026", 1000.0F).lines[0].width;
        CHECK(cut("cat wonderful", width).lines[0].endByte == 3);
    }
    SUBCASE("on the last line, and before a hard break") {
        const auto two = cut("cat dog cat dog cat dog", 75.0F, 2);
        REQUIRE(two.lines.size() == 2);
        CHECK(two.lines[0].endByte == 8);
        CHECK(two.lines[1].beginByte == 8);
        CHECK(two.lines[1].glyphs.back().glyph.glyph == ellipsis(fonts().latin));
        const auto hard = cut("cat\ndog", 200.0F).lines[0];
        CHECK(hard.endByte == 3);
        CHECK(hard.glyphs.size() == 4);
    }
    SUBCASE("in the font of the cut") {
        const auto line = cut("训练室训练室训练室", 80.0F).lines[0];
        CHECK(line.glyphs.back().glyph.font == fonts().chinese);
        CHECK(line.glyphs.back().glyph.glyph == ellipsis(fonts().chinese));
    }
    SUBCASE("at the logical end of bidirectional text") {
        constexpr std::string_view kHebrew = "שלום עולם שלום עולם";
        const auto rtl = cut(kHebrew, 80.0F).lines[0];
        CHECK(rtl.glyphs.front().glyph.cluster == rtl.endByte); // Leftmost.
        CHECK((static_cast<unsigned char>(kHebrew[rtl.endByte]) & 0xC0U) != 0x80U);
        const auto ltr = cut("a שלום עולם שלום", 80.0F).lines[0];
        CHECK(ltr.glyphs.back().glyph.cluster == ltr.endByte); // Rightmost, as the text is LTR.
    }
    SUBCASE("alone when nothing else fits") {
        auto result = r2d::layoutParagraph(fonts().library, fonts().chain, {}, "cat dog", 1.0F,
                                           r2d::TextAlign::Start, 1);
        REQUIRE(result.has_value());
        REQUIRE(result->lines.size() == 1);
        CHECK(result->lines[0].endByte == 0);
        CHECK(result->lines[0].glyphs.size() == 1);
    }
}
