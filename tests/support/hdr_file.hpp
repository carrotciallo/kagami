// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <doctest/doctest.h>
#include <stb_image_write.h>

#include <cstddef>
#include <span>
#include <vector>

namespace kagami::test {

/// A grey Radiance .hdr whose texel (x, y) is `value(x, y)`. The format has 8 bits of mantissa and
/// reads the middle of its step: (n + 0.5) / 256 times a power of two, n >= 128, comes back
/// exactly.
template <typename Value>
[[nodiscard]] std::vector<std::byte> hdrOf(int width, int height, const Value& value) {
    std::vector<float> rgb;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            rgb.insert(rgb.end(), 3, value(x, y));
        }
    }
    std::vector<std::byte> file;
    const auto sink = [](void* context, void* data, int size) {
        const std::span bytes(static_cast<const std::byte*>(data), static_cast<std::size_t>(size));
        auto& out = *static_cast<std::vector<std::byte>*>(context);
        out.insert(out.end(), bytes.begin(), bytes.end());
    };
    REQUIRE(stbi_write_hdr_to_func(sink, &file, width, height, 3, rgb.data()) != 0);
    return file;
}

} // namespace kagami::test
