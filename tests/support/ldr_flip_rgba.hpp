// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "gpu_test_support.hpp"
#include "ldr_flip.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {

// Strip alpha once at the test boundary; the renderer/readback formats stay unchanged.
inline std::vector<std::uint8_t> flipRgbBytes(std::span<const std::uint8_t> rgba) {
    std::vector<std::uint8_t> rgb((rgba.size() / 4) * 3);
    for (std::size_t pixel = 0; pixel < rgba.size() / 4; ++pixel) {
        for (std::size_t channel = 0; channel < 3; ++channel) {
            rgb[(pixel * 3) + channel] = rgba[(pixel * 4) + channel];
        }
    }
    return rgb;
}

inline ldr_flip::Comparison compareRgba(std::span<const std::uint8_t> reference,
                                        std::span<const std::uint8_t> candidate,
                                        std::uint32_t width, std::uint32_t height) {
    const auto referenceRgb = flipRgbBytes(reference);
    const auto candidateRgb = flipRgbBytes(candidate);
    return value(ldr_flip::compare({width, height, std::span<const std::uint8_t>(referenceRgb)},
                                   {width, height, std::span<const std::uint8_t>(candidateRgb)}),
                 "LDR-FLIP comparison");
}

inline double meanFlip(std::span<const std::uint8_t> reference,
                       std::span<const std::uint8_t> candidate, std::uint32_t width,
                       std::uint32_t height) {
    return compareRgba(reference, candidate, width, height).mean;
}

// Per-pixel LDR-FLIP error, row-major.
inline std::vector<float> flipMap(std::span<const std::uint8_t> reference,
                                  std::span<const std::uint8_t> candidate, std::uint32_t width,
                                  std::uint32_t height) {
    return compareRgba(reference, candidate, width, height).error;
}

} // namespace kagami::test
