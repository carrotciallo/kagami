// SPDX-License-Identifier: Apache-2.0
#include "shaping.hpp"

#include <kagami/core/assert.hpp>

#include <graphemebreak.h>
#include <linebreak.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <ranges>
#include <utility>

namespace kagami::render_2d {
namespace {

struct Breaks {
    std::vector<char> line;
    std::vector<std::uint32_t> grapheme;
};

Breaks findBreaks(std::span<const detail::Codepoint> codepoints, std::size_t byteSize) {
    Breaks breaks{.line = std::vector<char>(byteSize), .grapheme = {0}};
    if (codepoints.empty()) {
        return breaks;
    }
    std::vector<utf32_t> unicode;
    unicode.reserve(codepoints.size());
    for (const auto& cp : codepoints) {
        unicode.push_back(static_cast<utf32_t>(cp.value));
    }
    std::vector<char> line(unicode.size());
    std::vector<char> grapheme(unicode.size());
    set_linebreaks_utf32(unicode.data(), unicode.size(), nullptr, line.data());
    set_graphemebreaks_utf32(unicode.data(), unicode.size(), nullptr, grapheme.data());
    for (std::size_t i = 0; i < unicode.size(); ++i) {
        const auto next = i + 1 == unicode.size() ? static_cast<std::uint32_t>(byteSize)
                                                  : codepoints[i + 1].offset;
        breaks.line[next - 1] = line[i];
        if (grapheme[i] == GRAPHEMEBREAK_BREAK) {
            breaks.grapheme.push_back(next);
        }
    }
    if (breaks.grapheme.back() != byteSize) {
        breaks.grapheme.push_back(static_cast<std::uint32_t>(byteSize));
    }
    return breaks;
}

bool hardSeparator(char32_t cp) {
    return (cp >= U'\n' && cp <= U'\r') || cp == U'\u0085' || cp == U'\u2028' ||
           cp == U'\u2029'; // UAX #14: BK, CR, LF, NL.
}

bool byteBoundary(std::string_view text, std::uint32_t offset) {
    return offset == text.size() ||
           (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xC0U) != 0x80U);
}

bool validStyles(std::string_view text, std::span<const TextStyleRun> styles) {
    std::uint32_t previous = 0;
    for (const auto& run : styles) {
        if (run.beginByte < previous || run.endByte <= run.beginByte ||
            !byteBoundary(text, run.beginByte) || !byteBoundary(text, run.endByte) ||
            !std::isfinite(run.style.pixelSize) || run.style.pixelSize <= 0.0F) {
            return false;
        }
        previous = run.endByte;
    }
    return true;
}

struct ByteRange {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
};

struct CachedItem {
    detail::TextItem item;
    std::vector<detail::ItemGlyph> glyphs;
};

struct Context {
    const FontLibrary* fonts = nullptr;
    std::string_view text;
    const Breaks* breaks = nullptr;
    LineMetrics defaultMetrics;
    hb_buffer_t* buffer = nullptr;
};

void appendCarets(TextLayoutLine& line, std::span<const std::uint32_t> graphemes, ByteRange cluster,
                  float x, float advance, bool rtl) {
    const auto first = std::ranges::lower_bound(graphemes, cluster.begin);
    const auto last = std::ranges::upper_bound(graphemes, cluster.end);
    // Divide a ligature's visual advance between the graphemes it covers.
    const auto count = std::max<std::ptrdiff_t>(last - first - 1, 1);
    for (auto it = first; it != last; ++it) {
        const float fraction = static_cast<float>(it - first) / static_cast<float>(count);
        const CaretStop stop{.byteOffset = *it,
                             .x = x + (advance * (rtl ? 1.0F - fraction : fraction)),
                             .affinity = *it == cluster.end ? CaretAffinity::Upstream
                                                            : CaretAffinity::Downstream};
        line.carets.push_back(stop);
    }
}

void appendItem(const Context& ctx, TextLayoutLine& line, const detail::TextItem& item,
                std::span<const detail::ItemGlyph> glyphs) {
    const LineMetrics metrics = ctx.fonts->metrics(item.font, item.style.pixelSize);
    line.metrics.ascent = std::max(line.metrics.ascent, metrics.ascent);
    line.metrics.descent = std::max(line.metrics.descent, metrics.descent);
    line.metrics.lineGap = std::max(line.metrics.lineGap, metrics.lineGap);
    const bool rtl = (item.level & 1U) != 0;
    std::uint32_t higherCluster = item.end;
    for (std::size_t i = 0; i < glyphs.size();) {
        const auto cluster = glyphs[i].glyph.cluster;
        const float x = line.width;
        while (i < glyphs.size() && cluster == glyphs[i].glyph.cluster) {
            auto glyph = glyphs[i].glyph;
            glyph.x += line.width;
            line.width += glyph.advance;
            line.glyphs.push_back(LayoutGlyph{.glyph = glyph, .style = item.style});
            ++i;
        }
        const auto next = i < glyphs.size() ? glyphs[i].glyph.cluster : item.end;
        const auto end = rtl ? higherCluster : next;
        appendCarets(line, ctx.breaks->grapheme, {cluster, end}, x, line.width - x, rtl);
        higherCluster = cluster;
    }
    if (glyphs.empty()) {
        appendCarets(line, ctx.breaks->grapheme, {item.begin, item.end}, line.width, 0.0F, rtl);
    }
}

bool safeBoundary(const CachedItem& cached, std::uint32_t offset) {
    if (offset == cached.item.begin || offset == cached.item.end) {
        return false; // Neighboring font/style runs may have contributed context.
    }
    const bool rtl = (cached.item.level & 1U) != 0;
    const auto cluster = [](const detail::ItemGlyph& glyph) { return glyph.glyph.cluster; };
    const auto compare = [rtl](std::uint32_t a, std::uint32_t b) { return rtl ? a > b : a < b; };
    const auto matches = std::ranges::equal_range(cached.glyphs, offset, compare, cluster);
    // No flag is insufficient if a break cuts inside a ligature.
    return !matches.empty() && std::ranges::none_of(matches, &detail::ItemGlyph::unsafeToBreak);
}

void appendLineItem(const Context& ctx, TextLayoutLine& line, const CachedItem& cached,
                    const detail::TextItem& item, ByteRange visible, ByteRange paragraph) {
    const bool directionMatches = (cached.item.level & 1U) == (item.level & 1U);
    if (directionMatches &&
        (item.begin != visible.begin || visible.begin == paragraph.begin ||
         safeBoundary(cached, item.begin)) &&
        (item.end != visible.end || visible.end == paragraph.end ||
         safeBoundary(cached, item.end)) &&
        (item.begin == cached.item.begin || item.begin == visible.begin) &&
        (item.end == cached.item.end || item.end == visible.end)) {
        auto glyphs = std::span(cached.glyphs);
        if (item.begin != cached.item.begin || item.end != cached.item.end) {
            // Clusters are visually monotone; keep long wrapped items cheap to slice.
            const bool rtl = (item.level & 1U) != 0;
            const auto key = [rtl](const detail::ItemGlyph& glyph) {
                return rtl ? -static_cast<std::int64_t>(glyph.glyph.cluster)
                           : static_cast<std::int64_t>(glyph.glyph.cluster);
            };
            const auto begin = static_cast<std::int64_t>(item.begin);
            const auto end = static_cast<std::int64_t>(item.end);
            const auto first = std::ranges::lower_bound(glyphs, rtl ? 1 - end : begin, {}, key);
            const auto last =
                std::ranges::lower_bound(first, glyphs.end(), rtl ? 1 - begin : end, {}, key);
            glyphs = std::span(first, last);
        }
        appendItem(ctx, line, item, glyphs);
        return;
    }
    // Clipping context here is essential on both sides of an unsafe Arabic or ligature break.
    const auto glyphs =
        detail::shapeItem(*ctx.fonts, item, ctx.text, visible.begin, visible.end, ctx.buffer);
    appendItem(ctx, line, item, glyphs);
}

TextLayoutLine makeLine(const Context& ctx, SBParagraphRef paragraph,
                        std::span<const CachedItem> items, ByteRange visible,
                        std::uint32_t bidiEnd) {
    TextLayoutLine line;
    line.beginByte = visible.begin;
    line.endByte = visible.end;
    if (visible.begin == visible.end) {
        line.metrics = ctx.defaultMetrics;
        line.carets.push_back(CaretStop{.byteOffset = visible.begin});
        return line;
    }
    const detail::BidiLine bidiLine(
        SBParagraphCreateLine(paragraph, visible.begin, bidiEnd - visible.begin));
    const std::span runs(SBLineGetRunsPtr(bidiLine.get()), SBLineGetRunCount(bidiLine.get()));
    const auto paraBegin = static_cast<std::uint32_t>(SBParagraphGetOffset(paragraph));
    const auto paraEnd = paraBegin + static_cast<std::uint32_t>(SBParagraphGetLength(paragraph));
    for (const SBRun& run : runs) {
        const auto begin = static_cast<std::uint32_t>(run.offset);
        const auto end = std::min(visible.end, static_cast<std::uint32_t>(run.offset + run.length));
        if (begin >= end) {
            continue;
        }
        const auto first = std::ranges::upper_bound(
            items, begin, {}, [](const CachedItem& cached) { return cached.item.end; });
        const auto last =
            std::ranges::lower_bound(first, items.end(), end, {},
                                     [](const CachedItem& cached) { return cached.item.begin; });
        const auto append = [&](const CachedItem& cached) {
            auto item = cached.item;
            item.begin = std::max(item.begin, begin);
            item.end = std::min(item.end, end);
            item.level = run.level;
            appendLineItem(ctx, line, cached, item, visible, {paraBegin, paraEnd});
        };
        const std::ranges::subrange intersecting(first, last);
        if ((run.level & 1U) != 0) {
            std::ranges::for_each(intersecting | std::views::reverse, append);
        } else {
            std::ranges::for_each(intersecting, append);
        }
    }
    return line;
}

void placeLine(TextLayout& layout, TextLayoutLine line, bool rtl, float maxWidth, TextAlign align) {
    const float space = std::max(0.0F, maxWidth - line.width);
    float offset = 0.0F;
    switch (align) {
    case TextAlign::Start:
        offset = rtl ? space : 0.0F;
        break;
    case TextAlign::End:
        offset = rtl ? 0.0F : space;
        break;
    case TextAlign::Center:
        offset = space * 0.5F;
        break;
    }
    const float top = layout.lines.empty()
                          ? 0.0F
                          : layout.lines.back().baselineY + layout.lines.back().metrics.descent +
                                layout.lines.back().metrics.lineGap;
    line.baselineY = top + line.metrics.ascent;
    for (auto& glyph : line.glyphs) {
        glyph.glyph.x += offset;
    }
    for (auto& stop : line.carets) {
        stop.x += offset;
    }
    std::ranges::stable_sort(line.carets, {}, &CaretStop::x);
    layout.lines.push_back(std::move(line));
}

struct WidthEstimate {
    std::span<const std::uint32_t> stops;
    std::vector<float> prefix;
};

WidthEstimate measure(const Breaks& breaks, std::span<const CachedItem> items,
                      ByteRange paragraph) {
    const auto first = std::ranges::lower_bound(breaks.grapheme, paragraph.begin);
    const auto last = std::ranges::upper_bound(breaks.grapheme, paragraph.end);
    const std::span stops(first, last);
    WidthEstimate width{.stops = stops, .prefix = std::vector<float>(stops.size())};
    for (const auto& item : items) {
        for (const auto& shaped : item.glyphs) {
            const auto next = std::ranges::upper_bound(stops, shaped.glyph.cluster);
            if (next != stops.end()) {
                width.prefix[static_cast<std::size_t>(next - stops.begin())] +=
                    shaped.glyph.advance;
            }
        }
    }
    for (std::size_t i = 1; i < width.prefix.size(); ++i) {
        width.prefix[i] += width.prefix[i - 1];
    }
    return width;
}

bool legalBreak(const Breaks& breaks, std::uint32_t offset) {
    const char kind = breaks.line[offset - 1];
    return kind == LINEBREAK_ALLOWBREAK || kind == LINEBREAK_MUSTBREAK;
}

std::size_t chooseBreak(const Breaks& breaks, const WidthEstimate& width, std::size_t start,
                        std::size_t limit, float maxWidth) {
    std::size_t lastFit = start + 1; // Oversized indivisible grapheme: make progress anyway.
    std::size_t opportunity = start;
    for (std::size_t end = start + 1; end <= limit; ++end) {
        if (width.prefix[end] - width.prefix[start] > maxWidth) {
            break;
        }
        lastFit = end;
        if (end == limit || legalBreak(breaks, width.stops[end])) {
            opportunity = end;
        }
    }
    return opportunity > start ? opportunity : lastFit;
}

void wrapChunk(TextLayout& layout, const Context& ctx, SBParagraphRef paragraph,
               std::span<const CachedItem> items, const WidthEstimate& width, ByteRange visible,
               std::uint32_t hardEnd, float maxWidth, TextAlign align) {
    const bool rtl = (SBParagraphGetBaseLevel(paragraph) & 1U) != 0;
    if (visible.begin == visible.end) {
        placeLine(layout, makeLine(ctx, paragraph, items, visible, hardEnd), rtl, maxWidth, align);
        return;
    }
    const auto start = std::ranges::lower_bound(width.stops, visible.begin);
    const auto last = std::ranges::lower_bound(width.stops, visible.end);
    const auto limit = static_cast<std::size_t>(last - width.stops.begin());
    for (auto first = static_cast<std::size_t>(start - width.stops.begin()); first < limit;) {
        auto end = chooseBreak(*ctx.breaks, width, first, limit, maxWidth);
        TextLayoutLine line;
        while (true) {
            const ByteRange slice{width.stops[first], width.stops[end]};
            line = makeLine(ctx, paragraph, items, slice, end == limit ? hardEnd : slice.end);
            if (line.width <= maxWidth || end == first + 1) {
                break;
            }
            --end;
            auto preferred = end;
            while (preferred > first && !legalBreak(*ctx.breaks, width.stops[preferred])) {
                --preferred;
            }
            if (preferred > first) {
                end = preferred;
            }
        }
        placeLine(layout, std::move(line), rtl, maxWidth, align);
        first = end;
    }
}

void wrapHardLines(TextLayout& layout, const Context& ctx, SBParagraphRef paragraph,
                   std::span<const CachedItem> items, const WidthEstimate& width,
                   std::span<const detail::Codepoint> codepoints, ByteRange source, float maxWidth,
                   TextAlign align) {
    const auto start = source.begin;
    const auto end = source.end;
    auto cp = std::ranges::lower_bound(codepoints, start, {}, &detail::Codepoint::offset);
    auto chunk = start;
    for (; cp != codepoints.end() && cp->offset < end; ++cp) {
        if (!hardSeparator(cp->value)) {
            continue;
        }
        const auto cut = cp->offset;
        if (cp->value == U'\r' && std::next(cp) != codepoints.end() &&
            std::next(cp)->offset < end && std::next(cp)->value == U'\n') {
            ++cp;
        }
        const auto next = std::next(cp) == codepoints.end()
                              ? static_cast<std::uint32_t>(ctx.text.size())
                              : std::next(cp)->offset;
        wrapChunk(layout, ctx, paragraph, items, width, {chunk, cut}, next, maxWidth, align);
        chunk = next;
    }
    if (chunk < end) {
        wrapChunk(layout, ctx, paragraph, items, width, {chunk, end}, end, maxWidth, align);
    }
}

} // namespace

Result<TextLayout> layoutParagraph(const FontLibrary& fonts, std::span<const FontId> fallback,
                                   std::span<const TextStyleRun> styleRuns, std::string_view text,
                                   float maxWidth, TextAlign align) {
    const auto codepoints = detail::decodeUtf8(text);
    if (!codepoints || fallback.empty() || !validStyles(text, styleRuns) ||
        !std::isfinite(maxWidth) || maxWidth <= 0.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         "invalid paragraph text, styles, font chain, or width");
    }
    const Breaks breaks = findBreaks(*codepoints, text.size());
    const detail::ShapingBuffer buffer(hb_buffer_create());
    const Context ctx{.fonts = &fonts,
                      .text = text,
                      .breaks = &breaks,
                      .defaultMetrics = fonts.metrics(fallback.front(), TextStyle{}.pixelSize),
                      .buffer = buffer.get()};
    const SBCodepointSequence sequence{.stringEncoding = SBStringEncodingUTF8,
                                       .stringBuffer = text.data(),
                                       .stringLength = text.size()};
    TextLayout layout;
    const auto size = static_cast<std::uint32_t>(text.size());
    if (size != 0) {
        const detail::BidiAlgorithm algorithm(SBAlgorithmCreate(&sequence));
        for (std::uint32_t start = 0; start < size;) {
            const detail::BidiParagraph paragraph(SBAlgorithmCreateParagraph(
                algorithm.get(), start, size - start, SBLevelDefaultLTR));
            const auto end =
                start + static_cast<std::uint32_t>(SBParagraphGetLength(paragraph.get()));
            std::vector<CachedItem> items;
            for (const auto& item : detail::itemize(fonts, fallback, styleRuns, {}, *codepoints,
                                                    sequence, paragraph.get())) {
                items.push_back(CachedItem{
                    .item = item,
                    .glyphs = detail::shapeItem(fonts, item, text, start, end, buffer.get())});
            }
            const WidthEstimate width = measure(breaks, items, {start, end});
            wrapHardLines(layout, ctx, paragraph.get(), items, width, *codepoints, {start, end},
                          maxWidth, align);
            start = end;
        }
    }
    if (codepoints->empty() || hardSeparator(codepoints->back().value)) {
        placeLine(layout, makeLine(ctx, nullptr, {}, {size, size}, size), false, maxWidth, align);
    }
    return layout;
}

std::optional<TextCaret> TextLayout::caretAt(std::uint32_t byteOffset,
                                             CaretAffinity affinity) const {
    std::optional<TextCaret> other;
    for (std::size_t line = 0; line < lines.size(); ++line) {
        if (byteOffset < lines[line].beginByte || byteOffset > lines[line].endByte) {
            continue;
        }
        for (const auto& stop : lines[line].carets) {
            if (stop.byteOffset == byteOffset) {
                const TextCaret caret{.line = line, .stop = stop};
                if (stop.affinity == affinity) {
                    return caret;
                }
                other = caret;
            }
        }
    }
    return other;
}

TextCaret TextLayout::hitTest(float x, float y) const {
    KAGAMI_ASSERT(!lines.empty(), "hit testing requires a paragraph layout");
    std::size_t line = 0;
    while (line + 1 < lines.size() &&
           y >= lines[line + 1].baselineY - lines[line + 1].metrics.ascent) {
        ++line;
    }
    const auto& stops = lines[line].carets;
    const auto best = std::ranges::min_element(
        stops, {}, [x](const CaretStop& stop) { return std::abs(stop.x - x); });
    KAGAMI_ASSERT(best != stops.end(), "each layout line has a caret");
    return TextCaret{.line = line, .stop = *best};
}

} // namespace kagami::render_2d
