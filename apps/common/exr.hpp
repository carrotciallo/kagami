// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::app {

/// An OpenEXR 2 image of `rgba` (four floats per pixel, linear Rec.2020 nits, rows from the top):
/// uncompressed scanlines of the float channels R, G and B, with their primaries. Alpha is dropped,
/// and values without a finite number become 0.
[[nodiscard]] inline std::vector<std::byte> encodeExr(std::uint32_t width, std::uint32_t height,
                                                      std::span<const float> rgba) {
    KAGAMI_ASSERT(width != 0 && height != 0 && rgba.size() == std::size_t{width} * height * 4,
                  "EXR image size mismatch");
    // File order is alphabetical; the index is into a pixel.
    struct Channel {
        std::string_view name;
        std::size_t index;
    };
    constexpr std::array kChannels{Channel{"B", 2}, Channel{"G", 1}, Channel{"R", 0}};
    constexpr std::int32_t kFloatPixels = 2;
    const auto right = static_cast<std::int32_t>(width) - 1;
    const auto bottom = static_cast<std::int32_t>(height) - 1;

    BinaryWriter out;
    const auto text = [&](std::string_view value) {
        out.bytes(std::as_bytes(std::span(value)));
        out.u8(0);
    };
    const auto attribute = [&](std::string_view name, std::string_view type, std::uint32_t size) {
        text(name);
        text(type);
        out.u32(size);
    };
    out.u32(0x01312F76); // Magic.
    out.u32(2);          // Version 2, one part of scanlines.
    attribute("channels", "chlist", std::uint32_t{(kChannels.size() * 18) + 1});
    for (const Channel& channel : kChannels) {
        text(channel.name);
        out.i32(kFloatPixels);
        out.u32(0); // pLinear and three reserved bytes.
        out.i32(1); // Sampling in x and y.
        out.i32(1);
    }
    out.u8(0);
    attribute("chromaticities", "chromaticities", 32); // Rec.2020 and D65.
    for (const float value : {0.708F, 0.292F, 0.170F, 0.797F, 0.131F, 0.046F, 0.3127F, 0.3290F}) {
        out.f32(value);
    }
    attribute("compression", "compression", 1);
    out.u8(0);
    for (const std::string_view window : {"dataWindow", "displayWindow"}) {
        attribute(window, "box2i", 16);
        for (const std::int32_t value : {0, 0, right, bottom}) {
            out.i32(value);
        }
    }
    attribute("lineOrder", "lineOrder", 1);
    out.u8(0); // Rows from the top.
    attribute("pixelAspectRatio", "float", 4);
    out.f32(1.0F);
    attribute("screenWindowCenter", "v2f", 8);
    out.f32(0.0F);
    out.f32(0.0F);
    attribute("screenWindowWidth", "float", 4);
    out.f32(1.0F);
    attribute("whiteLuminance", "float", 4); // Nits of (1, 1, 1).
    out.f32(1.0F);
    out.u8(0); // End of the header.

    const auto rowBytes = static_cast<std::uint32_t>(width * kChannels.size() * sizeof(float));
    const std::uint64_t rows = out.size() + (std::uint64_t{height} * sizeof(std::uint64_t));
    for (std::uint64_t y = 0; y < height; ++y) {
        out.u64(rows + (y * (rowBytes + 8)));
    }
    std::vector<float> row(width * kChannels.size());
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto pixels = rgba.subspan(std::size_t{y} * width * 4, std::size_t{width} * 4);
        auto written = row.begin();
        for (const Channel& channel : kChannels) {
            for (std::size_t x = 0; x < width; ++x) {
                const float value = pixels[(x * 4) + channel.index];
                *written++ = std::isfinite(value) ? value : 0.0F;
            }
        }
        out.i32(static_cast<std::int32_t>(y));
        out.u32(rowBytes);
        out.bytes(std::as_bytes(std::span(row)));
    }
    return out.take();
}

} // namespace kagami::app
