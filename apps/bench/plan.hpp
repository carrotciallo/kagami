// SPDX-License-Identifier: Apache-2.0
#pragma once

// The tests of a benchmark (docs/bench.md): a JSON file of shots, each a camera over the recorded
// play of a game, with the frames to judge and the limits of their regions.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::bench {

/// What is measured in a region. All are of the luminance as it is displayed (metrics.hpp), in
/// percent; Detail is the only one that is better when higher.
enum class Metric : std::uint8_t {
    Flicker, ///< Change of a pixel from frame to frame.
    Boiling, ///< The same of 8x8 blocks, of the worst hundredth: spots that come and go.
    Blotch,  ///< Distance of 8x8 blocks from the reference, of the worst hundredth.
    Error,   ///< The same, the mean of all blocks.
    Outline, ///< Distance from the reference within two pixels of an edge in depth.
    Trail,   ///< Distance from the reference where something has just moved away.
    Detail,  ///< How much of the gradients of the reference is there, away from those edges.
};
inline constexpr std::size_t kMetricCount = 7;
inline constexpr std::array<std::string_view, kMetricCount> kMetricNames{
    "flicker", "boiling", "blotch", "error", "outline", "trail", "detail"};

/// Frames before a test starts: streaming, histories and the dynamic resolution settle.
inline constexpr std::uint32_t kWarmFrames = 120;

struct Region {
    std::string name;
    std::array<float, 4> rect{}; ///< Left, top, right and bottom, as shares of the image.
    std::array<std::optional<float>, kMetricCount> limits;
};

struct CameraKey {
    std::uint32_t tick = 0;
    Vec3d eye;
    Vec3d target;
};

struct Test {
    std::string name;
    std::string title;
    std::string shows;
    std::string input; ///< An InputTrack, from the start of the game on.
    std::uint32_t start =
        0; ///< Ticks of the game before the first frame that counts, kWarmFrames or more.
    std::uint32_t ticks = 0; ///< Frames that count, one per tick.
    float ev100 = 0.0F;
    float verticalFov = 0.0F;      ///< Radians.
    std::vector<CameraKey> camera; ///< By tick after `start`.
    std::uint32_t imagesFrom = 0;  ///< Ticks after `start`.
    std::uint32_t images = 0;      ///< Consecutive frames to read back.
    std::vector<Region> regions;
    std::string id; ///< Hash of what a reference depends on.
};

struct Plan {
    std::string title;
    std::vector<Test> tests;
};

[[nodiscard]] Result<Plan> parsePlan(std::string_view json);

/// The camera `tick` ticks after the start, which may be negative.
[[nodiscard]] renderer::CameraDesc cameraAt(const Test& test, std::int64_t tick);

} // namespace kagami::bench
