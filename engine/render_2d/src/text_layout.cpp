// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/render_2d/text.hpp>

#include <algorithm>
#include <cmath>

namespace kagami::render_2d {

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
