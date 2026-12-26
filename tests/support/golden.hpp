// SPDX-License-Identifier: Apache-2.0
#pragma once

// Pictures of tests/data/goldens. KAGAMI_UPDATE_GOLDENS=1 rewrites them after a deliberate change.

#include "gpu_test_support.hpp"
#include "ldr_flip_rgba.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/renderer/renderer.hpp>

#include <doctest/doctest.h>
#include <stb_image.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace kagami::test {

/// RGBA8 of the SDR display image.
[[nodiscard]] inline std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(frame.display.size() * 4);
    for (const std::uint32_t word : frame.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return bytes;
}

/// LDR-FLIP of the display image against a golden; without any error if that was rewritten.
[[nodiscard]] inline ldr_flip::Comparison compareGolden(const std::string& name,
                                                        const renderer::FrameReadback& frame) {
    const std::vector<std::uint8_t> rgba = displayBytes(frame);
    const std::string path = std::format("{}/{}.png", KAGAMI_GOLDEN_DIR, name);
    if (environmentValue("KAGAMI_UPDATE_GOLDENS") == "1") {
        const auto png = value(agent_mcp::encodePng(frame.width, frame.height, rgba), "encodePng");
        unwrap(platform::writeFileAtomic(path, png), "writeFileAtomic");
        return {};
    }
    const auto file = value(platform::readFile(path), "readFile golden");
    std::vector<stbi_uc> bytes(file.size());
    std::memcpy(bytes.data(), file.data(), file.size());
    int w = 0;
    int h = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> golden(
        stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4),
        &stbi_image_free);
    REQUIRE(golden != nullptr);
    REQUIRE(w == static_cast<int>(frame.width));
    REQUIRE(h == static_cast<int>(frame.height));
    return compareRgba(std::span(golden.get(), rgba.size()), rgba, frame.width, frame.height);
}

} // namespace kagami::test
