// SPDX-License-Identifier: Apache-2.0
// Glyph outlines from HarfBuzz hb-draw into an msdfgen Shape, MSDF rendering, and a shelf-packed
// RGBA8 atlas page.

#include "font_library.hpp"

#include <kagami/render_2d/glyph_atlas.hpp>

#include <hb.h>
#include <msdfgen.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

namespace kagami::render_2d {
namespace {

// hb-draw callbacks building an msdfgen Shape in font units (y up).
struct OutlineBuilder {
    msdfgen::Shape shape;
    msdfgen::Contour* contour = nullptr;
    msdfgen::Point2 pen;

    void moveTo(float x, float y) {
        contour = &shape.addContour();
        pen = msdfgen::Point2(x, y);
    }
    void lineTo(float x, float y) {
        const msdfgen::Point2 to(x, y);
        contour->addEdge(msdfgen::EdgeHolder(pen, to));
        pen = to;
    }
    void quadraticTo(float cx, float cy, float x, float y) {
        const msdfgen::Point2 to(x, y);
        contour->addEdge(msdfgen::EdgeHolder(pen, msdfgen::Point2(cx, cy), to));
        pen = to;
    }
    void cubicTo(float c1x, float c1y, float c2x, float c2y, float x, float y) {
        const msdfgen::Point2 to(x, y);
        contour->addEdge(
            msdfgen::EdgeHolder(pen, msdfgen::Point2(c1x, c1y), msdfgen::Point2(c2x, c2y), to));
        pen = to;
    }
};

OutlineBuilder& builder(void* data) {
    return *static_cast<OutlineBuilder*>(data);
}

hb_draw_funcs_t* outlineFuncs() {
    static hb_draw_funcs_t* const funcs = [] {
        hb_draw_funcs_t* f = hb_draw_funcs_create();
        hb_draw_funcs_set_move_to_func(
            f,
            [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
                builder(data).moveTo(x, y);
            },
            nullptr, nullptr);
        hb_draw_funcs_set_line_to_func(
            f,
            [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
                builder(data).lineTo(x, y);
            },
            nullptr, nullptr);
        hb_draw_funcs_set_quadratic_to_func(
            f,
            [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float cx, float cy, float x, float y,
               void*) { builder(data).quadraticTo(cx, cy, x, y); },
            nullptr, nullptr);
        hb_draw_funcs_set_cubic_to_func(
            f,
            [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float c1x, float c1y, float c2x,
               float c2y, float x, float y,
               void*) { builder(data).cubicTo(c1x, c1y, c2x, c2y, x, y); },
            nullptr, nullptr);
        // Contours close implicitly: hb-draw emits the closing line itself.
        hb_draw_funcs_make_immutable(f);
        return f;
    }();
    return funcs;
}

std::uint8_t toUnorm8(float v) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
}

} // namespace

Result<GlyphMsdf> renderGlyphMsdf(const FontLibrary& fonts, FontId font, std::uint32_t glyph,
                                  float emSize, float pixelRange) {
    const LoadedFont& loaded = fonts.impl().font(font);
    if (glyph >= hb_face_get_glyph_count(loaded.face.get())) {
        return makeError(ErrorCode::InvalidArgument, "glyph index outside the font");
    }
    OutlineBuilder outline;
    hb_font_draw_glyph(loaded.font.get(), glyph, outlineFuncs(), &outline);
    GlyphMsdf out;
    if (outline.shape.contours.empty()) {
        return out;
    }
    outline.shape.normalize();
    // Corners sharper than 3 radians keep distinct channels (msdfgen's recommended threshold).
    msdfgen::edgeColoringSimple(outline.shape, 3.0);
    const msdfgen::Shape::Bounds bounds = outline.shape.getBounds();

    const double scale = static_cast<double>(emSize) / loaded.unitsPerEm;
    const auto range = static_cast<double>(pixelRange);
    out.width =
        static_cast<std::uint32_t>(std::ceil(((bounds.r - bounds.l) * scale) + (2.0 * range)));
    out.height =
        static_cast<std::uint32_t>(std::ceil(((bounds.t - bounds.b) * scale) + (2.0 * range)));
    // Font units to bitmap pixels: the outline's lower-left corner lands `range` pixels in.
    const msdfgen::Vector2 translate((range / scale) - bounds.l, (range / scale) - bounds.b);
    msdfgen::Bitmap<float, 3> msdf(static_cast<int>(out.width), static_cast<int>(out.height));
    const msdfgen::SDFTransformation transformation(
        msdfgen::Projection(msdfgen::Vector2(scale), translate), msdfgen::Range(range / scale));
    msdfgen::generateMSDF(msdf, outline.shape, transformation);

    // msdfgen's rows run bottom to top (y up); the image runs top to bottom.
    out.rgba.resize(std::size_t{out.width} * out.height * 4);
    for (std::uint32_t y = 0; y < out.height; ++y) {
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::span<const float, 3> texel(
                msdf(static_cast<int>(x), static_cast<int>(out.height - 1 - y)), 3);
            const auto dst = std::span(out.rgba).subspan(((std::size_t{y} * out.width) + x) * 4, 4);
            dst[0] = toUnorm8(texel[0]);
            dst[1] = toUnorm8(texel[1]);
            dst[2] = toUnorm8(texel[2]);
            dst[3] = 255;
        }
    }
    out.left = static_cast<float>(-translate.x * scale);
    out.top = static_cast<float>(translate.y * scale) - static_cast<float>(out.height);
    return out;
}

// --- GlyphAtlas ----------------------------------------------------------------------------------

struct GlyphAtlas::Impl {
    struct Shelf {
        std::uint32_t y = 0;
        std::uint32_t height = 0;
        std::uint32_t used = 0; ///< Filled width.
    };

    GlyphAtlasDesc desc;
    std::vector<std::uint8_t> pixels;
    std::vector<Shelf> shelves;
    std::unordered_map<std::uint64_t, AtlasGlyph> glyphs;
    std::uint32_t dirtyMinX = 0;
    std::uint32_t dirtyMinY = 0;
    std::uint32_t dirtyMaxX = 0; ///< Exclusive; equal to dirtyMinX when nothing is dirty.
    std::uint32_t dirtyMaxY = 0;

    // Shelf packing with a 1-texel gutter, so bilinear taps never read a neighbor.
    std::optional<AtlasRect> allocate(std::uint32_t width, std::uint32_t height) {
        const std::uint32_t w = width + 1;
        const std::uint32_t h = height + 1;
        if (w > desc.width) {
            return std::nullopt;
        }
        // Best fit: the lowest shelf tall enough with room left.
        Shelf* best = nullptr;
        for (Shelf& shelf : shelves) {
            if (shelf.height >= h && desc.width - shelf.used >= w &&
                (best == nullptr || shelf.height < best->height)) {
                best = &shelf;
            }
        }
        if (best == nullptr) {
            const std::uint32_t top =
                shelves.empty() ? 0 : shelves.back().y + shelves.back().height;
            if (top + h > desc.height) {
                return std::nullopt;
            }
            best = &shelves.emplace_back(Shelf{.y = top, .height = h, .used = 0});
        }
        const AtlasRect rect{.x = best->used, .y = best->y, .width = width, .height = height};
        best->used += w;
        return rect;
    }

    void write(const AtlasRect& rect, std::span<const std::uint8_t> rgba) {
        for (std::uint32_t row = 0; row < rect.height; ++row) {
            const auto src =
                rgba.subspan(std::size_t{row} * rect.width * 4, std::size_t{rect.width} * 4);
            const std::size_t at = ((std::size_t{rect.y + row} * desc.width) + rect.x) * 4;
            std::ranges::copy(src, pixels.begin() + static_cast<std::ptrdiff_t>(at));
        }
        if (dirtyMaxX == dirtyMinX) {
            dirtyMinX = rect.x;
            dirtyMinY = rect.y;
            dirtyMaxX = rect.x + rect.width;
            dirtyMaxY = rect.y + rect.height;
            return;
        }
        dirtyMinX = std::min(dirtyMinX, rect.x);
        dirtyMinY = std::min(dirtyMinY, rect.y);
        dirtyMaxX = std::max(dirtyMaxX, rect.x + rect.width);
        dirtyMaxY = std::max(dirtyMaxY, rect.y + rect.height);
    }
};

GlyphAtlas::GlyphAtlas(const GlyphAtlasDesc& desc) : impl_(std::make_unique<Impl>()) {
    impl_->desc = desc;
    impl_->pixels.assign(std::size_t{desc.width} * desc.height * 4, 0);
}
GlyphAtlas::~GlyphAtlas() = default;
GlyphAtlas::GlyphAtlas(GlyphAtlas&&) noexcept = default;
GlyphAtlas& GlyphAtlas::operator=(GlyphAtlas&&) noexcept = default;

Result<AtlasGlyph> GlyphAtlas::glyph(const FontLibrary& fonts, FontId font, std::uint32_t glyph) {
    const std::uint64_t key = (std::uint64_t{static_cast<std::uint32_t>(font)} << 32U) | glyph;
    if (const auto found = impl_->glyphs.find(key); found != impl_->glyphs.end()) {
        return found->second;
    }
    auto msdf = renderGlyphMsdf(fonts, font, glyph, impl_->desc.emSize, impl_->desc.pixelRange);
    if (!msdf) {
        return std::unexpected(msdf.error());
    }
    AtlasGlyph entry{.left = msdf->left, .top = msdf->top};
    if (msdf->width > 0) {
        const auto rect = impl_->allocate(msdf->width, msdf->height);
        if (!rect) {
            return makeError(ErrorCode::OutOfMemory, "glyph atlas page is full");
        }
        impl_->write(*rect, msdf->rgba);
        entry.rect = *rect;
    }
    impl_->glyphs.emplace(key, entry);
    return entry;
}

const GlyphAtlasDesc& GlyphAtlas::desc() const noexcept {
    return impl_->desc;
}

std::span<const std::uint8_t> GlyphAtlas::pixels() const noexcept {
    return impl_->pixels;
}

AtlasRect GlyphAtlas::takeDirty() noexcept {
    const AtlasRect dirty{.x = impl_->dirtyMinX,
                          .y = impl_->dirtyMinY,
                          .width = impl_->dirtyMaxX - impl_->dirtyMinX,
                          .height = impl_->dirtyMaxY - impl_->dirtyMinY};
    impl_->dirtyMinX = impl_->dirtyMaxX = 0;
    impl_->dirtyMinY = impl_->dirtyMaxY = 0;
    return dirty;
}

} // namespace kagami::render_2d
