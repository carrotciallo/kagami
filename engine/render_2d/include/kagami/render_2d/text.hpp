// SPDX-License-Identifier: Apache-2.0
// Text shaping (Charter §14.3): fonts loaded from memory, one line of UTF-8 split into bidi, script
// and font-fallback runs and shaped with HarfBuzz into positioned glyphs. Screen space: top-left
// origin, +X right, +Y down (Charter §4), with the baseline at y = 0.

#pragma once

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

/// A font added to a FontLibrary; valid for the library's lifetime (fonts are never removed).
enum class FontId : std::uint32_t {};

/// Vertical metrics of a font at one pixel size, in pixels below (+) or above (-) the baseline.
struct LineMetrics {
    float ascent = 0.0F;  ///< Distance from the baseline up to the top of the line, positive.
    float descent = 0.0F; ///< Distance from the baseline down to the bottom of the line, positive.
    float lineGap = 0.0F;
};

class FontLibrary {
public:
    FontLibrary();
    ~FontLibrary();
    FontLibrary(FontLibrary&&) noexcept;
    FontLibrary& operator=(FontLibrary&&) noexcept;
    FontLibrary(const FontLibrary&) = delete;
    FontLibrary& operator=(const FontLibrary&) = delete;

    /// Adds the first face of an OpenType/TrueType file. The bytes are copied.
    Result<FontId> addFont(std::span<const std::byte> data);
    [[nodiscard]] std::uint32_t unitsPerEm(FontId font) const;
    /// True when the font maps `codepoint` to a glyph other than .notdef.
    [[nodiscard]] bool hasGlyph(FontId font, char32_t codepoint) const;
    [[nodiscard]] LineMetrics metrics(FontId font, float pixelSize) const;

    struct Impl;
    /// For the render_2d sources only.
    [[nodiscard]] const Impl& impl() const { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

struct ShapedGlyph {
    FontId font{};
    std::uint32_t glyph = 0;   ///< Glyph index in `font`.
    std::uint32_t cluster = 0; ///< Byte offset in the UTF-8 text of the cluster's first character.
    float x = 0.0F;            ///< Pen position of the glyph origin, in pixels.
    float y = 0.0F;
    float advance = 0.0F;
};

/// One shaped line, glyphs in visual order (left to right).
struct ShapedLine {
    std::vector<ShapedGlyph> glyphs;
    float width = 0.0F;  ///< Sum of the advances.
    LineMetrics metrics; ///< Of the first font in the fallback chain.
};

/// Shapes `text`, one line of UTF-8 without paragraph separators, at `pixelSize` pixels per em.
/// Each character takes the first font in `fallback` that has a glyph for it; combining marks,
/// joiners and variation selectors stay with the font of the character before them. The base
/// direction follows the first strong character (left to right when there is none).
Result<ShapedLine> shapeLine(const FontLibrary& fonts, std::span<const FontId> fallback,
                             std::string_view text, float pixelSize);

enum class TextAlign : std::uint8_t { Start, End, Center };

/// Straight RGBA multiplier (0xRRGGBBAA); size is in pixels per em.
struct TextStyle {
    std::uint32_t color = 0xFFFFFFFFU;
    float pixelSize = 16.0F;
    bool underline = false;
};

/// Sorted, non-overlapping UTF-8 byte range [beginByte, endByte).
/// Unstyled ranges use TextStyle{}; an empty override uses the paragraph font chain.
struct TextStyleRun {
    std::uint32_t beginByte = 0;
    std::uint32_t endByte = 0;
    TextStyle style;
    std::span<const FontId> fallback;
};

struct LayoutGlyph {
    ShapedGlyph glyph;
    TextStyle style;
};

/// At a wrap or bidi boundary the same byte can have two visual positions.
enum class CaretAffinity : std::uint8_t { Upstream, Downstream };

struct CaretStop {
    std::uint32_t byteOffset = 0;
    float x = 0.0F;
    CaretAffinity affinity = CaretAffinity::Downstream;
};

struct TextCaret {
    std::size_t line = 0;
    CaretStop stop;
};

struct TextLayoutLine {
    std::vector<LayoutGlyph> glyphs; ///< Visual order, y relative to baselineY.
    std::vector<CaretStop> carets;   ///< Ordered visually, left to right.
    LineMetrics metrics;
    float baselineY = 0.0F;
    float width = 0.0F;
    std::uint32_t beginByte = 0; ///< Inclusive; a hard line separator is not drawn.
    std::uint32_t endByte = 0;   ///< Exclusive.
};

struct TextLayout {
    std::vector<TextLayoutLine> lines;

    /// Closest visual stop; coordinates are relative to the layout's top-left.
    /// Equal-distance stops are resolved by visual order.
    [[nodiscard]] TextCaret hitTest(float x, float y) const;
    /// Returns nullopt for a byte inside a grapheme. Prefers the requested affinity.
    [[nodiscard]] std::optional<TextCaret>
    caretAt(std::uint32_t byteOffset, CaretAffinity affinity = CaretAffinity::Downstream) const;
};

/// Lay out UTF-8 into lines in a box of maxWidth pixels. A single oversized grapheme is
/// allowed to overflow. Explicit separators are honored; trailing separators yield an empty line.
/// Text of more than `maxLines` lines (0: any number) ends in an ellipsis on the last of them, in
/// the font before the cut.
Result<TextLayout> layoutParagraph(const FontLibrary& fonts, std::span<const FontId> fallback,
                                   std::span<const TextStyleRun> styleRuns, std::string_view text,
                                   float maxWidth, TextAlign align, std::size_t maxLines = 0);

} // namespace kagami::render_2d
