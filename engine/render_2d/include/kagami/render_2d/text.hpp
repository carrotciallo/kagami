// SPDX-License-Identifier: Apache-2.0
// Text shaping (Charter §14.3): fonts loaded from memory, one line of UTF-8 split into bidi, script
// and font-fallback runs and shaped with HarfBuzz into positioned glyphs. Screen space: top-left
// origin, +X right, +Y down (Charter §4), with the baseline at y = 0.

#pragma once

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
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

} // namespace kagami::render_2d
