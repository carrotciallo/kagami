// SPDX-License-Identifier: Apache-2.0
// On-demand MSDF glyph atlas (Charter §14.3): glyphs are rendered from their HarfBuzz outlines
// with msdfgen on the job system the first time they are looked up, and packed into RGBA8 pages.
// Static atlases do not scale to CJK, so nothing is baked offline.

#pragma once

#include <kagami/core/error.hpp>
#include <kagami/core/jobs.hpp>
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

/// A glyph image, rows top to bottom: multi-channel distances in RGB, the true distance in alpha,
/// spanning gpu::kUiGlyphRange pixels with 0.5 on the outline (inside > 0.5).
struct GlyphMsdf {
    std::uint32_t width = 0; ///< 0 for a glyph without outline (a space).
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba; ///< width * height * 4 bytes.
    /// Top-left corner of the image relative to the pen position on the baseline, in pixels at
    /// the em size the glyph was rendered at.
    float left = 0.0F;
    float top = 0.0F;
};

/// Renders `glyph` of `font` at `emSize` pixels per em, padded by half the distance range on every
/// side.
Result<GlyphMsdf> renderGlyphMsdf(const FontLibrary& fonts, FontId font, std::uint32_t glyph,
                                  float emSize);

/// A glyph in the atlas.
struct AtlasGlyph {
    std::uint32_t page = 0;
    AtlasRect rect;    ///< Empty for a glyph without outline.
    float left = 0.0F; ///< As GlyphMsdf, at the atlas em size.
    float top = 0.0F;
};

/// Texels to copy into a page.
struct AtlasUpload {
    std::uint32_t page = 0;
    AtlasRect rect;
    std::vector<std::uint8_t> rgba;
};

struct GlyphAtlasDesc {
    std::uint32_t pageSize = 2048; ///< Width and height of a page.
    std::uint32_t maxPages = 8;
    float emSize = 48.0F; ///< Pixels per em of every glyph image.
};

class GlyphAtlas {
public:
    /// `fonts` and `jobs` outlive the atlas and stay in place. Fonts may be added later.
    GlyphAtlas(const FontLibrary& fonts, JobSystem& jobs, const GlyphAtlasDesc& desc = {});
    ~GlyphAtlas();
    GlyphAtlas(const GlyphAtlas&) = delete;
    GlyphAtlas& operator=(const GlyphAtlas&) = delete;
    GlyphAtlas(GlyphAtlas&&) = delete;
    GlyphAtlas& operator=(GlyphAtlas&&) = delete;

    /// Starts a UI frame: packs the glyphs that finished rendering, which invalidates what find()
    /// returned. When every page is full, the least recently used one is emptied, but never one the
    /// previous UI frame drew from: its glyphs would flicker, so the new ones wait instead.
    void beginFrame();
    /// The glyph's place in the atlas, or nullptr while a job renders it (the first call starts
    /// that job). `glyph` comes from shaping with `font`.
    [[nodiscard]] const AtlasGlyph* find(FontId font, std::uint32_t glyph);
    /// Finishes every requested glyph, so the next beginFrame() can pack it: for captures and
    /// loading screens that must not show partial text.
    void waitForGlyphs();

    [[nodiscard]] const GlyphAtlasDesc& desc() const noexcept;
    [[nodiscard]] std::uint32_t pageCount() const noexcept;
    /// Images packed since clearUploads(); their rectangles never overlap.
    [[nodiscard]] std::span<const AtlasUpload> uploads() const noexcept;
    void clearUploads() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d
