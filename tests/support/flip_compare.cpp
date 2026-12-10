// SPDX-License-Identifier: Apache-2.0
// The only translation unit including FLIP.h: clang-analyzer reports a malloc path inside the
// vendored header, so this file is excluded from clang-tidy (tests/CMakeLists.txt).
#include "flip_compare.hpp"

#include <FLIP.h>

#include <cmath>
#include <vector>

namespace kagami::test {
namespace {

/// sRGB-encoded RGBA8 bytes into FLIP's linear RGB image (FLIP images do not copy).
void fill(FLIP::image<FLIP::color3>& image, std::span<const std::uint8_t> rgba, int width,
          int height) {
    std::vector<float> rgb;
    rgb.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3);
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            const float v = static_cast<float>(rgba[i + c]) / 255.0F;
            rgb.push_back(v <= 0.04045F ? v / 12.92F : std::pow((v + 0.055F) / 1.055F, 2.4F));
        }
    }
    image.setPixels(rgb.data(), width, height);
}

} // namespace

std::vector<float> flipMap(std::span<const std::uint8_t> reference,
                           std::span<const std::uint8_t> test, std::uint32_t width,
                           std::uint32_t height) {
    const auto w = static_cast<int>(width);
    const auto h = static_cast<int>(height);
    // Default-construct: setPixels() allocates via init() without freeing an existing buffer.
    FLIP::image<FLIP::color3> ref;
    FLIP::image<FLIP::color3> tst;
    fill(ref, reference, w, h);
    fill(tst, test, w, h);
    FLIP::Parameters parameters;
    FLIP::image<float> error(w, h, 0.0F);
    FLIP::evaluate(ref, tst, false, parameters, error);
    std::vector<float> map(static_cast<std::size_t>(width) * height);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            map[(static_cast<std::size_t>(y) * width) + static_cast<std::size_t>(x)] =
                error.get(x, y);
        }
    }
    return map;
}

float meanFlip(std::span<const std::uint8_t> reference, std::span<const std::uint8_t> test,
               std::uint32_t width, std::uint32_t height) {
    const std::vector<float> map = flipMap(reference, test, width, height);
    double sum = 0.0;
    for (const float e : map) {
        sum += e;
    }
    return static_cast<float>(sum / static_cast<double>(map.size()));
}

} // namespace kagami::test
