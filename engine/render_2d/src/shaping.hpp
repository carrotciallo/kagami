// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/text.hpp>

#include <SheenBidi/SheenBidi.h>
#include <hb.h>

#include <memory>
#include <type_traits>

namespace kagami::render_2d::detail {

struct Codepoint {
    std::uint32_t offset = 0;
    char32_t value = 0;
};

std::optional<std::vector<Codepoint>> decodeUtf8(std::string_view text);

struct SbDeleter {
    void operator()(SBAlgorithmRef p) const noexcept { SBAlgorithmRelease(p); }
    void operator()(SBParagraphRef p) const noexcept { SBParagraphRelease(p); }
    void operator()(SBLineRef p) const noexcept { SBLineRelease(p); }
};

struct HbBufferDeleter {
    void operator()(hb_buffer_t* buffer) const noexcept { hb_buffer_destroy(buffer); }
};

using BidiAlgorithm = std::unique_ptr<std::remove_pointer_t<SBAlgorithmRef>, SbDeleter>;
using BidiParagraph = std::unique_ptr<std::remove_pointer_t<SBParagraphRef>, SbDeleter>;
using BidiLine = std::unique_ptr<std::remove_pointer_t<SBLineRef>, SbDeleter>;
using ShapingBuffer = std::unique_ptr<hb_buffer_t, HbBufferDeleter>;

struct TextItem {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    FontId font{};
    hb_script_t script = HB_SCRIPT_COMMON;
    SBLevel level = 0;
    TextStyle style;
    std::size_t styleIndex = 0;
};

struct ItemGlyph {
    ShapedGlyph glyph;
    bool unsafeToBreak = false;
};

/// Items are ordered by source bytes. Each item shapes to glyphs in its own visual order.
std::vector<TextItem> itemize(const FontLibrary& fonts, std::span<const FontId> fallback,
                              std::span<const TextStyleRun> styles, TextStyle baseStyle,
                              std::span<const Codepoint> codepoints,
                              const SBCodepointSequence& sequence, SBParagraphRef paragraph);

std::vector<ItemGlyph> shapeItem(const FontLibrary& fonts, const TextItem& item,
                                 std::string_view text, std::uint32_t contextBegin,
                                 std::uint32_t contextEnd, hb_buffer_t* buffer);

} // namespace kagami::render_2d::detail
