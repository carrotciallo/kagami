// SPDX-License-Identifier: Apache-2.0
// On-demand MSDF glyph atlas (Charter §14.3): glyphs are rendered from their HarfBuzz outlines
// with msdfgen the first time they are looked up and packed into one RGBA8 page. Static atlases
// do not scale to CJK, so nothing is baked offline.

#pragma once

#include <kagami/core/error.hpp>
#include <kagami/render_2d/text.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace kagami::render_2d {

struct AtlasRect {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// An MSDF glyph image, rows top to bottom, RGB distances with 0.5 on the outline (inside > 0.5).
struct GlyphMsdf {
    std::uint32_t width = 0; ///< 0 for a glyph without outline (a space).
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba; ///< width * height * 4 bytes; alpha is 255.
    /// Top-left corner of the image relative to the pen position on the baseline, in pixels at
    /// the em size the glyph was rendered at.
    float left = 0.0F;
    float top = 0.0F;
};

/// Renders `glyph` of `font` at `emSize` pixels per em with a distance range of `pixelRange`
/// pixels, padded by that range on every side.
Result<GlyphMsdf> renderGlyphMsdf(const FontLibrary& fonts, FontId font, std::uint32_t glyph,
                                  float emSize, float pixelRange);

/// A glyph in the atlas page.
struct AtlasGlyph {
    AtlasRect rect;    ///< Empty for a glyph without outline.
    float left = 0.0F; ///< As GlyphMsdf, at the atlas em size.
    float top = 0.0F;
};

struct GlyphAtlasDesc {
    std::uint32_t width = 2048;
    std::uint32_t height = 2048;
    float emSize = 32.0F;    ///< Pixels per em of every glyph in the page.
    float pixelRange = 4.0F; ///< Distance range in page pixels; text scales well up to ~8x emSize.
};

class GlyphAtlas {
public:
    explicit GlyphAtlas(const GlyphAtlasDesc& desc);
    ~GlyphAtlas();
    GlyphAtlas(GlyphAtlas&&) noexcept;
    GlyphAtlas& operator=(GlyphAtlas&&) noexcept;
    GlyphAtlas(const GlyphAtlas&) = delete;
    GlyphAtlas& operator=(const GlyphAtlas&) = delete;

    /// The glyph's place in the page, rendered and packed on first use. OutOfMemory when the page
    /// is full.
    Result<AtlasGlyph> glyph(const FontLibrary& fonts, FontId font, std::uint32_t glyph);

    [[nodiscard]] const GlyphAtlasDesc& desc() const noexcept;
    /// The page, width * height RGBA8 texels, rows top to bottom.
    [[nodiscard]] std::span<const std::uint8_t> pixels() const noexcept;
    /// The union of the rectangles written since the last takeDirty(), for the GPU upload; empty
    /// when nothing changed.
    AtlasRect takeDirty() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d
