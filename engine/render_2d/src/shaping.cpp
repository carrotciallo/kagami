// SPDX-License-Identifier: Apache-2.0
// Shared logical text itemization and HarfBuzz shaping; visual single-line API.

#include "shaping.hpp"

#include "font_library.hpp"

#include <kagami/core/assert.hpp>

#include <SheenBidi/SheenBidi.h>
#include <hb.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kagami::render_2d {
namespace detail {

// Decodes UTF-8, rejecting overlong forms, surrogates and values above U+10FFFF.
std::optional<std::vector<Codepoint>> decodeUtf8(std::string_view text) {
    // HarfBuzz accepts source lengths in int even on 64-bit hosts.
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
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

namespace {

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

FontId chooseFont(const FontLibrary& fonts, std::span<const FontId> fallback, char32_t cp,
                  std::optional<FontId> previous) {
    if (previous && attachesToPrevious(cp)) {
        return *previous;
    }
    const auto found =
        std::ranges::find_if(fallback, [&](FontId f) { return fonts.hasGlyph(f, cp); });
    return found != fallback.end() ? *found : previous.value_or(fallback.front());
}

std::size_t styleAt(std::span<const TextStyleRun> styles, std::uint32_t byte) {
    const auto it = std::ranges::upper_bound(styles, byte, {}, &TextStyleRun::endByte);
    return it != styles.end() && it->beginByte <= byte
               ? static_cast<std::size_t>(it - styles.begin()) + 1
               : 0;
}

bool sameItem(const TextItem& a, const TextItem& b) {
    return a.font == b.font && a.script == b.script && a.level == b.level &&
           a.styleIndex == b.styleIndex;
}

} // namespace

std::vector<TextItem> itemize(const FontLibrary& fonts, std::span<const FontId> fallback,
                              std::span<const TextStyleRun> styles, TextStyle baseStyle,
                              std::span<const Codepoint> codepoints,
                              const SBCodepointSequence& sequence, SBParagraphRef paragraph) {
    const auto begin = static_cast<std::uint32_t>(SBParagraphGetOffset(paragraph));
    const auto end = begin + static_cast<std::uint32_t>(SBParagraphGetLength(paragraph));
    const std::span levels(SBParagraphGetLevelsPtr(paragraph), end - begin);
    const auto source =
        std::string_view(static_cast<const char*>(sequence.stringBuffer), sequence.stringLength);
    const auto paragraphText = source.substr(begin, end - begin);
    const SBCodepointSequence paragraphSequence{.stringEncoding = SBStringEncodingUTF8,
                                                .stringBuffer = paragraphText.data(),
                                                .stringLength = paragraphText.size()};
    const std::vector<ScriptRun> scripts = scriptRuns(paragraphSequence);
    std::size_t script = 0;
    std::vector<TextItem> items;
    const auto first = std::ranges::lower_bound(codepoints, begin, {}, &Codepoint::offset);
    for (auto it = first; it != codepoints.end() && it->offset < end; ++it) {
        const std::uint32_t at = it->offset;
        while (script + 1 < scripts.size() && scripts[script].end <= at - begin) {
            ++script;
        }
        const std::size_t index = styleAt(styles, at);
        const TextStyleRun* style = index != 0 ? &styles[index - 1] : nullptr;
        const auto chain =
            style != nullptr && !style->fallback.empty() ? style->fallback : fallback;
        const auto previous = !items.empty() && items.back().styleIndex == index
                                  ? std::optional(items.back().font)
                                  : std::nullopt;
        const TextItem next{.begin = at,
                            .end = end,
                            .font = chooseFont(fonts, chain, it->value, previous),
                            .script = scripts.empty() ? HB_SCRIPT_COMMON : scripts[script].script,
                            .level = levels[at - begin],
                            .style = style != nullptr ? style->style : baseStyle,
                            .styleIndex = index};
        if (!items.empty()) {
            if (sameItem(items.back(), next)) {
                continue;
            }
            items.back().end = at;
        }
        items.push_back(next);
    }
    return items;
}

std::vector<ItemGlyph> shapeItem(const FontLibrary& fonts, const TextItem& item,
                                 std::string_view text, std::uint32_t contextBegin,
                                 std::uint32_t contextEnd, hb_buffer_t* buffer) {
    const LoadedFont& font = fonts.impl().font(item.font);
    const float scale = item.style.pixelSize / static_cast<float>(font.unitsPerEm);
    hb_buffer_clear_contents(buffer);
    const auto context = text.substr(contextBegin, contextEnd - contextBegin);
    hb_buffer_add_utf8(buffer, context.data(), static_cast<int>(context.size()),
                       item.begin - contextBegin, static_cast<int>(item.end - item.begin));
    hb_buffer_set_direction(buffer, (item.level & 1U) != 0 ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_script(buffer, item.script);
    hb_buffer_guess_segment_properties(buffer);
    hb_shape(font.font.get(), buffer, nullptr, 0);

    unsigned int count = 0;
    const hb_glyph_info_t* infoData = hb_buffer_get_glyph_infos(buffer, &count);
    const std::span infos(infoData, count);
    const std::span positions(hb_buffer_get_glyph_positions(buffer, nullptr), count);
    std::vector<ItemGlyph> glyphs;
    glyphs.reserve(count);
    for (std::size_t index = 0; index < infos.size(); ++index) {
        glyphs.push_back(ItemGlyph{
            .glyph = ShapedGlyph{.font = item.font,
                                 .glyph = infos[index].codepoint,
                                 .cluster = contextBegin + infos[index].cluster,
                                 .x = static_cast<float>(positions[index].x_offset) * scale,
                                 .y = -static_cast<float>(positions[index].y_offset) * scale,
                                 .advance = static_cast<float>(positions[index].x_advance) * scale},
            .unsafeToBreak = (hb_glyph_info_get_glyph_flags(&infos[index]) &
                              HB_GLYPH_FLAG_UNSAFE_TO_BREAK) != 0});
    }
    return glyphs;
}

} // namespace detail

Result<ShapedLine> shapeLine(const FontLibrary& fonts, std::span<const FontId> fallback,
                             std::string_view text, float pixelSize) {
    KAGAMI_ASSERT(!fallback.empty(), "shapeLine needs at least one font");
    ShapedLine line;
    line.metrics = fonts.metrics(fallback.front(), pixelSize);
    const auto codepoints = detail::decodeUtf8(text);
    if (!codepoints) {
        return makeError(ErrorCode::InvalidArgument, "text is not valid UTF-8 or is too large");
    }
    if (codepoints->empty()) {
        return line;
    }
    const SBCodepointSequence sequence{.stringEncoding = SBStringEncodingUTF8,
                                       .stringBuffer = text.data(),
                                       .stringLength = text.size()};
    const detail::BidiAlgorithm algorithm(SBAlgorithmCreate(&sequence));
    const detail::BidiParagraph paragraph(
        SBAlgorithmCreateParagraph(algorithm.get(), 0, text.size(), SBLevelDefaultLTR));
    if (SBParagraphGetLength(paragraph.get()) != text.size()) {
        return makeError(ErrorCode::InvalidArgument, "shapeLine takes one line: the text has a "
                                                     "paragraph separator");
    }
    const auto items = detail::itemize(fonts, fallback, {}, TextStyle{.pixelSize = pixelSize},
                                       *codepoints, sequence, paragraph.get());
    const detail::BidiLine bidiLine(SBParagraphCreateLine(paragraph.get(), 0, text.size()));
    const detail::ShapingBuffer buffer(hb_buffer_create());
    const std::span runs(SBLineGetRunsPtr(bidiLine.get()), SBLineGetRunCount(bidiLine.get()));
    for (const SBRun& run : runs) {
        const auto append = [&](const detail::TextItem& source) {
            if (source.end <= run.offset || source.begin >= run.offset + run.length) {
                return;
            }
            auto item = source;
            item.begin = std::max(item.begin, static_cast<std::uint32_t>(run.offset));
            item.end = std::min(item.end, static_cast<std::uint32_t>(run.offset + run.length));
            item.level = run.level;
            for (auto& shaped : detail::shapeItem(
                     fonts, item, text, 0, static_cast<std::uint32_t>(text.size()), buffer.get())) {
                shaped.glyph.x += line.width;
                line.width += shaped.glyph.advance;
                line.glyphs.push_back(shaped.glyph);
            }
        };
        if ((run.level & 1U) != 0) {
            std::ranges::for_each(items | std::views::reverse, append);
        } else {
            std::ranges::for_each(items, append);
        }
    }
    return line;
}

} // namespace kagami::render_2d
