// SPDX-License-Identifier: Apache-2.0

#include "glyph_raster.hpp"

#include <hb.h>

#include <algorithm>
#include <cmath>
#include <memory>

namespace kagami::test {
namespace {

constexpr int kSamples = 16; // Per pixel and axis.

struct Point {
    double x = 0.0;
    double y = 0.0;
};
struct Segment {
    Point from;
    Point to;
};

/// Curves flattened to segments in font units, y up.
struct Outline {
    std::vector<Segment> segments;
    Point pen;

    void lineTo(Point to) {
        segments.push_back({pen, to});
        pen = to;
    }
    void cubicTo(Point a, Point b, Point to) {
        constexpr int kSteps = 24;
        const Point from = pen;
        for (int i = 1; i <= kSteps; ++i) {
            const double t = static_cast<double>(i) / kSteps;
            const double s = 1.0 - t;
            const auto at = [&](double p0, double p1, double p2, double p3) {
                return (s * s * s * p0) + (3 * s * s * t * p1) + (3 * s * t * t * p2) +
                       (t * t * t * p3);
            };
            lineTo({at(from.x, a.x, b.x, to.x), at(from.y, a.y, b.y, to.y)});
        }
    }
};

Outline& outline(void* data) {
    return *static_cast<Outline*>(data);
}

Outline glyphOutline(hb_font_t* font, std::uint32_t glyph) {
    const std::unique_ptr<hb_draw_funcs_t, decltype(&hb_draw_funcs_destroy)> funcs(
        hb_draw_funcs_create(), &hb_draw_funcs_destroy);
    hb_draw_funcs_set_move_to_func(
        funcs.get(),
        [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
            outline(data).pen = {x, y};
        },
        nullptr, nullptr);
    hb_draw_funcs_set_line_to_func(
        funcs.get(),
        [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
            outline(data).lineTo({x, y});
        },
        nullptr, nullptr);
    // HarfBuzz turns quadratic curves into cubic ones when only that callback is set.
    hb_draw_funcs_set_cubic_to_func(
        funcs.get(),
        [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float ax, float ay, float bx, float by,
           float x, float y, void*) { outline(data).cubicTo({ax, ay}, {bx, by}, {x, y}); },
        nullptr, nullptr);
    Outline out;
    hb_font_draw_glyph(font, glyph, funcs.get(), &out);
    return out;
}

struct Crossing {
    double x = 0.0;
    int winding = 0;
};

/// Nonzero-fill coverage of `segments` (pixels, y down) over the image.
std::vector<double> fill(std::span<const Segment> segments, std::uint32_t width,
                         std::uint32_t height) {
    std::vector<double> coverage(std::size_t{width} * height);
    std::vector<Crossing> crossings;
    for (std::uint32_t row = 0; row < height * kSamples; ++row) {
        const double y = (row + 0.5) / kSamples;
        crossings.clear();
        for (const Segment& s : segments) {
            if ((s.from.y <= y) != (s.to.y <= y)) {
                const double t = (y - s.from.y) / (s.to.y - s.from.y);
                crossings.push_back({std::lerp(s.from.x, s.to.x, t), s.from.y < s.to.y ? 1 : -1});
            }
        }
        std::ranges::sort(crossings, {}, &Crossing::x);
        int winding = 0;
        for (std::size_t i = 0; i + 1 < crossings.size(); ++i) {
            winding += crossings[i].winding;
            if (winding == 0) {
                continue;
            }
            // Samples with crossings[i].x <= x < crossings[i + 1].x.
            const auto sampleAt = [&](double x) {
                return static_cast<std::uint32_t>(std::clamp(
                    std::ceil((x * kSamples) - 0.5), 0.0, static_cast<double>(width) * kSamples));
            };
            const std::uint32_t end = sampleAt(crossings[i + 1].x);
            for (std::uint32_t x = sampleAt(crossings[i].x); x < end; ++x) {
                coverage[(std::size_t{row / kSamples} * width) + (x / kSamples)] +=
                    1.0 / (kSamples * kSamples);
            }
        }
    }
    return coverage;
}

} // namespace

std::vector<double> rasterizeText(std::span<const std::vector<std::byte>> fonts,
                                  const render_2d::TextLayout& layout, double x, double y,
                                  std::uint32_t width, std::uint32_t height) {
    using FontPtr = std::unique_ptr<hb_font_t, decltype(&hb_font_destroy)>;
    std::vector<FontPtr> loaded;
    for (const std::vector<std::byte>& bytes : fonts) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): a byte view for HarfBuzz.
        const auto* data = reinterpret_cast<const char*>(bytes.data());
        hb_blob_t* blob = hb_blob_create(data, static_cast<unsigned int>(bytes.size()),
                                         HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        loaded.emplace_back(hb_font_create(face), &hb_font_destroy); // Scaled to units per em.
        hb_face_destroy(face);
        hb_blob_destroy(blob);
    }
    std::vector<double> image(std::size_t{width} * height);
    for (const render_2d::TextLayoutLine& line : layout.lines) {
        const double baseline = std::round(y + line.baselineY);
        for (const render_2d::LayoutGlyph& g : line.glyphs) {
            hb_font_t* font = loaded.at(static_cast<std::size_t>(g.glyph.font)).get();
            const double scale =
                static_cast<double>(g.style.pixelSize) / hb_face_get_upem(hb_font_get_face(font));
            const auto toPixels = [&](Point p) {
                return Point{x + g.glyph.x + (p.x * scale), baseline + g.glyph.y - (p.y * scale)};
            };
            Outline shape = glyphOutline(font, g.glyph.glyph);
            for (Segment& s : shape.segments) {
                s = {toPixels(s.from), toPixels(s.to)};
            }
            const std::vector<double> coverage = fill(shape.segments, width, height);
            for (std::size_t i = 0; i < image.size(); ++i) {
                image[i] += coverage[i] * (1.0 - image[i]);
            }
        }
    }
    return image;
}

} // namespace kagami::test
