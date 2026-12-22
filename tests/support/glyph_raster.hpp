// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/text.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {

/// Coverage in [0, 1] of the glyphs of `layout` drawn at (x, y), one value per pixel of a
/// width x height image: 16 x 16 samples per pixel of the nonzero-filled HarfBuzz outlines, with
/// baselines on whole pixels as QuadBatcher::text() places them. `fonts` holds the file bytes of
/// each FontId. Where glyphs overlap, their coverages blend like separate layers. No underlines.
[[nodiscard]] std::vector<double> rasterizeText(std::span<const std::vector<std::byte>> fonts,
                                                const render_2d::TextLayout& layout, double x,
                                                double y, std::uint32_t width,
                                                std::uint32_t height);

} // namespace kagami::test
