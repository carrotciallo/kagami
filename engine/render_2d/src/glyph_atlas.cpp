// SPDX-License-Identifier: Apache-2.0
// Glyph outlines from HarfBuzz hb-draw into an msdfgen Shape, MTSDF rendering on the job system,
// and shelf-packed RGBA8 atlas pages.

#include "font_library.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <hb.h>
#include <msdfgen.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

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
        if (contour == nullptr) {
            return;
        }
        const msdfgen::Point2 to(x, y);
        contour->addEdge(msdfgen::EdgeHolder(pen, to));
        pen = to;
    }
    void quadraticTo(float cx, float cy, float x, float y) {
        if (contour == nullptr) {
            return;
        }
        const msdfgen::Point2 to(x, y);
        contour->addEdge(msdfgen::EdgeHolder(pen, msdfgen::Point2(cx, cy), to));
        pen = to;
    }
    void cubicTo(float c1x, float c1y, float c2x, float c2y, float x, float y) {
        if (contour == nullptr) {
            return;
        }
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

GlyphMsdf renderGlyph(const LoadedFont& font, std::uint32_t glyph, float emSize) {
    OutlineBuilder outline;
    hb_font_draw_glyph(font.font.get(), glyph, outlineFuncs(), &outline);
    GlyphMsdf out;
    if (outline.shape.contours.empty()) {
        return out;
    }
    outline.shape.normalize();
    // Corners sharper than 3 radians keep distinct channels (msdfgen's recommended threshold).
    msdfgen::edgeColoringSimple(outline.shape, 3.0);
    const msdfgen::Shape::Bounds bounds = outline.shape.getBounds();
    if (bounds.l > bounds.r) {
        return out; // Contours without edges.
    }

    const double scale = static_cast<double>(emSize) / font.unitsPerEm;
    constexpr double kRange = gpu::kUiGlyphRange;
    constexpr double kPadding = kRange / 2.0; // The field reaches zero there.
    out.width =
        static_cast<std::uint32_t>(std::ceil(((bounds.r - bounds.l) * scale) + (2.0 * kPadding)));
    out.height =
        static_cast<std::uint32_t>(std::ceil(((bounds.t - bounds.b) * scale) + (2.0 * kPadding)));
    // Font units to bitmap pixels: the outline's lower-left corner lands `kPadding` pixels in.
    const msdfgen::Vector2 translate((kPadding / scale) - bounds.l, (kPadding / scale) - bounds.b);
    msdfgen::Bitmap<float, 4> field(static_cast<int>(out.width), static_cast<int>(out.height));
    const msdfgen::SDFTransformation transformation(
        msdfgen::Projection(msdfgen::Vector2(scale), translate), msdfgen::Range(kRange / scale));
    // TrueType and CFF outlines wind in opposite directions, and contours may overlap. The scanline
    // pass takes the signs from the nonzero fill rule instead of the winding; error correction then
    // has to follow it, without the distance check that assumes the uncorrected signs.
    msdfgen::MSDFGeneratorConfig config;
    config.errorCorrection.mode = msdfgen::ErrorCorrectionConfig::DISABLED;
    msdfgen::generateMTSDF(field, outline.shape, transformation, config);
    msdfgen::distanceSignCorrection(field, outline.shape, transformation, msdfgen::FILL_NONZERO);
    config = msdfgen::MSDFGeneratorConfig();
    config.errorCorrection.distanceCheckMode =
        msdfgen::ErrorCorrectionConfig::DO_NOT_CHECK_DISTANCE;
    msdfgen::msdfErrorCorrection(field, outline.shape, transformation, config);

    // msdfgen's rows run bottom to top (y up); the image runs top to bottom.
    out.rgba.reserve(std::size_t{out.width} * out.height * 4);
    for (std::uint32_t y = 0; y < out.height; ++y) {
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::span<const float, 4> texel(
                field(static_cast<int>(x), static_cast<int>(out.height - 1 - y)), 4);
            for (const float channel : texel) {
                out.rgba.push_back(toUnorm8(channel));
            }
        }
    }
    out.left = static_cast<float>(-translate.x * scale);
    out.top = static_cast<float>(translate.y * scale) - static_cast<float>(out.height);
    return out;
}

/// Glyph images packed per frame; the rest wait, so new text does not stall one frame's upload.
constexpr std::size_t kUploadBudgetBytes = std::size_t{4} << 20U;

struct Shelf {
    std::uint32_t y = 0;
    std::uint32_t height = 0;
    std::uint32_t used = 0; ///< Filled width.
};

struct Page {
    std::vector<Shelf> shelves;
    std::uint64_t lastUse = 0; ///< UI frame that last packed or looked up one of its glyphs.
};

/// Best-fit shelf packing: the lowest shelf tall enough with room left.
std::optional<AtlasRect> allocate(Page& page, std::uint32_t pageSize, std::uint32_t width,
                                  std::uint32_t height) {
    Shelf* best = nullptr;
    for (Shelf& shelf : page.shelves) {
        if (shelf.height >= height && pageSize - shelf.used >= width &&
            (best == nullptr || shelf.height < best->height)) {
            best = &shelf;
        }
    }
    if (best == nullptr) {
        const std::uint32_t top =
            page.shelves.empty() ? 0 : page.shelves.back().y + page.shelves.back().height;
        if (top + height > pageSize) {
            return std::nullopt;
        }
        best = &page.shelves.emplace_back(Shelf{.y = top, .height = height});
    }
    const AtlasRect rect{.x = best->used, .y = best->y, .width = width, .height = height};
    best->used += width;
    return rect;
}

/// One glyph image being rendered by a job.
struct Generation {
    const LoadedFont* font = nullptr;
    std::uint64_t key = 0;
    std::uint32_t glyph = 0;
    float emSize = 0.0F;
    GlyphMsdf image; ///< Written by the job.
    JobCounter counter;
};

struct Place {
    std::uint32_t page = 0;
    AtlasRect rect;
};

} // namespace

Result<GlyphMsdf> renderGlyphMsdf(const FontLibrary& fonts, FontId font, std::uint32_t glyph,
                                  float emSize) {
    const LoadedFont& loaded = fonts.impl().font(font);
    if (glyph >= hb_face_get_glyph_count(loaded.face.get())) {
        return makeError(ErrorCode::InvalidArgument, "glyph index outside the font");
    }
    return renderGlyph(loaded, glyph, emSize);
}

// --- GlyphAtlas ----------------------------------------------------------------------------------

struct GlyphAtlas::Impl {
    const FontLibrary* fonts = nullptr;
    JobSystem* jobs = nullptr;
    GlyphAtlasDesc desc;
    std::uint64_t frame = 0;
    std::vector<Page> pages;
    std::unordered_map<std::uint64_t, std::optional<AtlasGlyph>> glyphs; ///< nullopt: generating.
    std::vector<std::unique_ptr<Generation>> generations;                ///< In request order.
    std::vector<AtlasUpload> uploads;

    void evict(std::uint32_t page) {
        std::erase_if(glyphs, [&](const auto& entry) {
            return entry.second && entry.second->page == page && entry.second->rect.width > 0;
        });
        std::erase_if(uploads, [&](const AtlasUpload& upload) { return upload.page == page; });
        pages[page].shelves.clear();
    }

    /// Room for an image no larger than a page: on a page in use, on a new one, or on the least
    /// recently used one after emptying it. nullopt when the last UI frame drew from every page.
    std::optional<Place> place(std::uint32_t width, std::uint32_t height) {
        for (std::uint32_t i = 0; i < pages.size(); ++i) {
            if (const auto rect = allocate(pages[i], desc.pageSize, width, height)) {
                return Place{.page = i, .rect = *rect};
            }
        }
        auto page = static_cast<std::uint32_t>(pages.size());
        if (page < desc.maxPages) {
            pages.emplace_back();
        } else {
            const auto oldest = std::ranges::min_element(pages, {}, &Page::lastUse);
            if (oldest->lastUse + 1 >= frame) {
                return std::nullopt;
            }
            page = static_cast<std::uint32_t>(std::distance(pages.begin(), oldest));
            evict(page);
        }
        const auto rect = allocate(pages[page], desc.pageSize, width, height);
        KAGAMI_ASSERT(rect.has_value(), "glyph image larger than an atlas page");
        return Place{.page = page, .rect = *rect};
    }

    /// Moves a finished image into the atlas; false when it has to wait for room.
    bool pack(Generation& done) {
        GlyphMsdf& image = done.image;
        AtlasGlyph entry{.left = image.left, .top = image.top};
        // A glyph too large for a page draws nothing, like one without outline.
        if (image.width > 0 && image.width <= desc.pageSize && image.height <= desc.pageSize) {
            const auto spot = place(image.width, image.height);
            if (!spot) {
                return false;
            }
            pages[spot->page].lastUse = frame;
            entry.page = spot->page;
            entry.rect = spot->rect;
            uploads.push_back(
                {.page = spot->page, .rect = spot->rect, .rgba = std::move(image.rgba)});
        }
        glyphs[done.key] = entry;
        return true;
    }
};

GlyphAtlas::GlyphAtlas(const FontLibrary& fonts, JobSystem& jobs, const GlyphAtlasDesc& desc)
    : impl_(std::make_unique<Impl>()) {
    KAGAMI_ASSERT(desc.maxPages > 0 && desc.emSize > 0.0F, "invalid glyph atlas description");
    impl_->fonts = &fonts;
    impl_->jobs = &jobs;
    impl_->desc = desc;
}

GlyphAtlas::~GlyphAtlas() {
    waitForGlyphs();
}

void GlyphAtlas::beginFrame() {
    ++impl_->frame;
    std::size_t bytes = 0;
    std::erase_if(impl_->generations, [&](const std::unique_ptr<Generation>& generation) {
        if (bytes >= kUploadBudgetBytes || !generation->counter.isDone()) {
            return false;
        }
        const std::size_t size = generation->image.rgba.size();
        if (!impl_->pack(*generation)) {
            return false;
        }
        bytes += size;
        return true;
    });
}

const AtlasGlyph* GlyphAtlas::find(FontId font, std::uint32_t glyph) {
    const std::uint64_t key = (std::uint64_t{static_cast<std::uint32_t>(font)} << 32U) | glyph;
    const auto [found, added] = impl_->glyphs.try_emplace(key);
    if (added) {
        auto& generation = impl_->generations.emplace_back(std::make_unique<Generation>());
        generation->font = &impl_->fonts->impl().font(font);
        generation->key = key;
        generation->glyph = glyph;
        generation->emSize = impl_->desc.emSize;
        const Job job{.function =
                          [](void* data) {
                              auto& g = *static_cast<Generation*>(data);
                              g.image = renderGlyph(*g.font, g.glyph, g.emSize);
                          },
                      .userData = generation.get()};
        impl_->jobs->submitBackground(job, generation->counter);
    }
    if (!found->second) {
        return nullptr;
    }
    const AtlasGlyph& entry = *found->second;
    if (entry.rect.width > 0) {
        impl_->pages[entry.page].lastUse = impl_->frame;
    }
    return &entry;
}

void GlyphAtlas::waitForGlyphs() {
    for (const auto& generation : impl_->generations) {
        impl_->jobs->wait(generation->counter);
    }
}

const GlyphAtlasDesc& GlyphAtlas::desc() const noexcept {
    return impl_->desc;
}

std::uint32_t GlyphAtlas::pageCount() const noexcept {
    return static_cast<std::uint32_t>(impl_->pages.size());
}

std::span<const AtlasUpload> GlyphAtlas::uploads() const noexcept {
    return impl_->uploads;
}

void GlyphAtlas::clearUploads() noexcept {
    impl_->uploads.clear();
}

} // namespace kagami::render_2d
