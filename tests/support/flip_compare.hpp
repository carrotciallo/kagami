// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {

/// Per-pixel FLIP error (LDR), row-major, between two sRGB-encoded RGBA8 images of the same size.
[[nodiscard]] std::vector<float> flipMap(std::span<const std::uint8_t> reference,
                                         std::span<const std::uint8_t> test, std::uint32_t width,
                                         std::uint32_t height);

/// Mean FLIP error (LDR) between two sRGB-encoded RGBA8 images of the same size.
[[nodiscard]] float meanFlip(std::span<const std::uint8_t> reference,
                             std::span<const std::uint8_t> test, std::uint32_t width,
                             std::uint32_t height);

} // namespace kagami::test
