// SPDX-License-Identifier: Apache-2.0
// One line of text: UTF-8 validation, bidi runs (SheenBidi), script runs, per-character font
// fallback, then one HarfBuzz call per (bidi run x script run x font run) segment.

#include "font_library.hpp"

#include <kagami/core/assert.hpp>

#include <SheenBidi/SheenBidi.h>
#include <hb.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kagami::render_2d {
namespace {

struct Codepoint {
    std::uint32_t offset = 0; ///< Byte offset in the text.
    char32_t value = 0;
};

// Decodes UTF-8, rejecting overlong forms, surrogates and values above U+10FFFF.
std::optional<std::vector<Codepoint>> decodeUtf8(std::string_view text) {
    std::vector<Codepoint> out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<std::uint8_t>(text[i]);
        std::size_t length = 0;
        char32_t value = 0;
        char32_t minimum = 0;
        if (lead < 0x80U) {
            length = 1;
            value = lead;
        } else if ((lead & 0xE0U) == 0xC0U) {
            length = 2;
            value = lead & 0x1FU;
            minimum = 0x80;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length = 3;
            value = lead & 0x0FU;
            minimum = 0x800;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length = 4;
            value = lead & 0x07U;
            minimum = 0x10000;
        } else {
            return std::nullopt;
        }
        if (i + length > text.size()) {
            return std::nullopt;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<std::uint8_t>(text[i + k]);
            if ((next & 0xC0U) != 0x80U) {
                return std::nullopt;
            }
            value = (value << 6U) | (next & 0x3FU);
        }
        if (value < minimum || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
            return std::nullopt;
        }
        out.push_back(Codepoint{.offset = static_cast<std::uint32_t>(i), .value = value});
        i += length;
    }
    return out;
}

// Characters that render as part of the character before them.
bool attachesToPrevious(char32_t c) {
    if (c == 0x200C || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F) ||
        (c >= 0xE0100 && c <= 0xE01EF)) {
        return true; // ZWNJ, ZWJ and variation selectors.
    }
    const hb_unicode_general_category_t category =
        hb_unicode_general_category(hb_unicode_funcs_get_default(), c);
    return category == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
           category == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
           category == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
}

// The font of every codepoint: the first in `fallback` with a glyph, else the previous
// character's font, else the first font (.notdef).
std::vector<FontId> chooseFonts(const FontLibrary& fonts, std::span<const FontId> fallback,
                                std::span<const Codepoint> codepoints) {
    std::vector<FontId> chosen(codepoints.size(), fallback.front());
    for (std::size_t i = 0; i < codepoints.size(); ++i) {
        const char32_t c = codepoints[i].value;
        if (i > 0 && attachesToPrevious(c)) {
            chosen[i] = chosen[i - 1];
            continue;
        }
        const auto found =
            std::ranges::find_if(fallback, [&](FontId f) { return fonts.hasGlyph(f, c); });
        if (found != fallback.end()) {
            chosen[i] = *found;
        } else if (i > 0) {
            chosen[i] = chosen[i - 1];
        }
    }
    return chosen;
}

struct ScriptRun {
    std::uint32_t offset = 0;
    std::uint32_t end = 0;
    hb_script_t script = HB_SCRIPT_COMMON;
};

std::vector<ScriptRun> scriptRuns(const SBCodepointSequence& sequence) {
    std::vector<ScriptRun> runs;
    SBScriptLocatorRef locator = SBScriptLocatorCreate();
    SBScriptLocatorLoadCodepoints(locator, &sequence);
    while (SBScriptLocatorMoveNext(locator) != 0) {
        const SBScriptAgent* agent = SBScriptLocatorGetAgent(locator);
        runs.push_back(
            ScriptRun{.offset = static_cast<std::uint32_t>(agent->offset),
                      .end = static_cast<std::uint32_t>(agent->offset + agent->length),
                      .script = hb_script_from_iso15924_tag(SBScriptGetUnicodeTag(agent->script))});
    }
    SBScriptLocatorRelease(locator);
    return runs;
}

struct Segment {
    std::uint32_t offset = 0;
    std::uint32_t end = 0;
    FontId font{};
    hb_script_t script = HB_SCRIPT_COMMON;
};

// Splits the bidi run [offset, end) where the script or the font changes, in logical order.
std::vector<Segment> splitRun(std::uint32_t offset, std::uint32_t end,
                              std::span<const Codepoint> codepoints, std::span<const FontId> chosen,
                              std::span<const ScriptRun> scripts) {
    std::vector<Segment> segments;
    std::size_t script = 0;
    for (std::size_t i = 0; i < codepoints.size(); ++i) {
        const std::uint32_t at = codepoints[i].offset;
        if (at < offset || at >= end) {
            continue;
        }
        while (script + 1 < scripts.size() && scripts[script].end <= at) {
            ++script;
        }
        const hb_script_t s = scripts.empty() ? HB_SCRIPT_COMMON : scripts[script].script;
        if (segments.empty() || segments.back().font != chosen[i] || segments.back().script != s) {
            if (!segments.empty()) {
                segments.back().end = at;
            }
            segments.push_back(Segment{.offset = at, .end = end, .font = chosen[i], .script = s});
        }
    }
    return segments;
}

struct SbDeleter {
    void operator()(SBAlgorithmRef p) const noexcept { SBAlgorithmRelease(p); }
    void operator()(SBParagraphRef p) const noexcept { SBParagraphRelease(p); }
    void operator()(SBLineRef p) const noexcept { SBLineRelease(p); }
};

struct HbBufferDeleter {
    void operator()(hb_buffer_t* buffer) const noexcept { hb_buffer_destroy(buffer); }
};

} // namespace

Result<ShapedLine> shapeLine(const FontLibrary& fonts, std::span<const FontId> fallback,
                             std::string_view text, float pixelSize) {
    KAGAMI_ASSERT(!fallback.empty(), "shapeLine needs at least one font");
    ShapedLine line;
    line.metrics = fonts.metrics(fallback.front(), pixelSize);
    const auto codepoints = decodeUtf8(text);
    if (!codepoints) {
        return makeError(ErrorCode::InvalidArgument, "text is not valid UTF-8");
    }
    if (codepoints->empty()) {
        return line;
    }
    const std::vector<FontId> chosen = chooseFonts(fonts, fallback, *codepoints);

    const SBCodepointSequence sequence{.stringEncoding = SBStringEncodingUTF8,
                                       .stringBuffer = text.data(),
                                       .stringLength = text.size()};
    const std::unique_ptr<std::remove_pointer_t<SBAlgorithmRef>, SbDeleter> algorithm(
        SBAlgorithmCreate(&sequence));
    const std::unique_ptr<std::remove_pointer_t<SBParagraphRef>, SbDeleter> paragraph(
        SBAlgorithmCreateParagraph(algorithm.get(), 0, text.size(), SBLevelDefaultLTR));
    if (SBParagraphGetLength(paragraph.get()) != text.size()) {
        return makeError(ErrorCode::InvalidArgument, "shapeLine takes one line: the text has a "
                                                     "paragraph separator");
    }
    const std::unique_ptr<std::remove_pointer_t<SBLineRef>, SbDeleter> bidiLine(
        SBParagraphCreateLine(paragraph.get(), 0, text.size()));
    const std::vector<ScriptRun> scripts = scriptRuns(sequence);

    const std::unique_ptr<hb_buffer_t, HbBufferDeleter> buffer(hb_buffer_create());
    float pen = 0.0F;
    const std::span runs(SBLineGetRunsPtr(bidiLine.get()), SBLineGetRunCount(bidiLine.get()));
    for (const SBRun& run : runs) { // Visual order.
        const bool rtl = (run.level & 1U) != 0;
        std::vector<Segment> segments = splitRun(
            static_cast<std::uint32_t>(run.offset),
            static_cast<std::uint32_t>(run.offset + run.length), *codepoints, chosen, scripts);
        if (rtl) {
            std::ranges::reverse(segments);
        }
        for (const Segment& segment : segments) {
            const LoadedFont& font = fonts.impl().font(segment.font);
            const float scale = pixelSize / static_cast<float>(font.unitsPerEm);
            hb_buffer_clear_contents(buffer.get());
            // The whole text is context, so shaping across segment edges stays correct.
            hb_buffer_add_utf8(buffer.get(), text.data(), static_cast<int>(text.size()),
                               segment.offset, static_cast<int>(segment.end - segment.offset));
            hb_buffer_set_direction(buffer.get(), rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
            hb_buffer_set_script(buffer.get(), segment.script);
            hb_buffer_guess_segment_properties(buffer.get());
            hb_shape(font.font.get(), buffer.get(), nullptr, 0);

            // Separate statements: argument evaluation order is unspecified, so `count` must be
            // set by the call before it sizes the span.
            unsigned int count = 0;
            const hb_glyph_info_t* infoData = hb_buffer_get_glyph_infos(buffer.get(), &count);
            const std::span infos(infoData, count);
            const std::span positions(hb_buffer_get_glyph_positions(buffer.get(), nullptr), count);
            for (std::size_t g = 0; g < infos.size(); ++g) {
                const float advance = static_cast<float>(positions[g].x_advance) * scale;
                line.glyphs.push_back(
                    ShapedGlyph{.font = segment.font,
                                .glyph = infos[g].codepoint,
                                .cluster = infos[g].cluster,
                                .x = pen + (static_cast<float>(positions[g].x_offset) * scale),
                                .y = -static_cast<float>(positions[g].y_offset) * scale,
                                .advance = advance});
                pen += advance;
            }
        }
    }
    line.width = pen;
    return line;
}

} // namespace kagami::render_2d
