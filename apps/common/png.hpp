// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/error.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/renderer/renderer.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <vector>

namespace kagami::app {

[[nodiscard]] inline Result<void> writePng(const std::filesystem::path& path, std::uint32_t width,
                                           std::uint32_t height,
                                           std::span<const std::uint8_t> rgba) {
    return agent_mcp::encodePng(width, height, rgba)
        .and_then([&](const std::vector<std::byte>& png) {
            return platform::writeFileAtomic(path, png);
        });
}

/// Writes the SDR display image of `frame` (Readback::Display).
[[nodiscard]] inline Result<void> writeDisplay(const std::filesystem::path& path,
                                               const renderer::FrameReadback& frame) {
    // A display word packs R | G << 8 | B << 16 | A << 24, which is RGBA8 in memory on the
    // little-endian hosts Kagami supports.
    static_assert(std::endian::native == std::endian::little);
    std::vector<std::uint8_t> rgba(frame.display.size() * sizeof(std::uint32_t));
    std::memcpy(rgba.data(), frame.display.data(), rgba.size());
    return writePng(path, frame.width, frame.height, rgba);
}

} // namespace kagami::app
