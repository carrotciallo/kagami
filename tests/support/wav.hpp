// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/binary_io.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {

/// A 32-bit float WAV file; `sample` gives the value of a channel at a time in seconds.
[[nodiscard]] inline std::vector<std::byte>
wavFile(std::uint32_t rate, std::uint32_t channels, std::uint32_t frames,
        const std::function<double(double, std::uint32_t)>& sample) {
    BinaryWriter out;
    const auto tag = [&](std::string_view name) {
        out.bytes(std::as_bytes(std::span(name.data(), name.size())));
    };
    const std::uint32_t frameBytes = channels * 4;
    tag("RIFF");
    out.u32(36 + (frames * frameBytes));
    tag("WAVEfmt ");
    out.u32(16);
    out.u32(3U | (channels << 16U)); // IEEE float
    out.u32(rate);
    out.u32(rate * frameBytes);
    out.u32(frameBytes | (32U << 16U));
    tag("data");
    out.u32(frames * frameBytes);
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        for (std::uint32_t channel = 0; channel < channels; ++channel) {
            out.f32(static_cast<float>(sample(static_cast<double>(frame) / rate, channel)));
        }
    }
    return out.take();
}

} // namespace kagami::test
