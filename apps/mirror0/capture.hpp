// SPDX-License-Identifier: Apache-2.0
#pragma once

// Optical gallery captures (docs/rendering.md §15): one scene view as a Converge reference and
// as the Temporal frame 64 frames after a camera cut, each as an SDR display PNG, a false-color
// luminance PNG and luminance telemetry.

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::mirror0 {

inline constexpr platform::Extent kCaptureExtent{.width = 1920, .height = 1080};
inline constexpr std::uint32_t kGalleryConvergeFrames = 4096;
/// The Temporal capture is this many frames after the cut, the cut frame being the first.
inline constexpr std::uint32_t kGalleryTemporalFrames = 64;

/// The device budgets of a capture. The Converge reference samples every mip and traces LOD0
/// everywhere, so nothing streams: Stress-7b then holds 3.2 GiB of textures and builds 1.8 GiB of
/// acceleration structures, more than any runtime tier allows. What a frame allocates still has
/// to fit `tier`.
[[nodiscard]] constexpr std::array<std::uint64_t, rhi::kMemoryCategoryCount>
captureBudgets(std::array<std::uint64_t, rhi::kMemoryCategoryCount> tier) {
    const auto raise = [&tier](rhi::MemoryCategory category, std::uint64_t mib) {
        std::uint64_t& budget = tier.at(static_cast<std::size_t>(category));
        budget = std::max(budget, mib << 20U);
    };
    raise(rhi::MemoryCategory::Geometry, 2048);
    raise(rhi::MemoryCategory::Textures, 4096);
    raise(rhi::MemoryCategory::AccelerationStructures, 2048);
    return tier;
}

/// What moves during the Temporal capture frames; the Converge frames always see a frozen world.
struct CaptureMotion {
    bool animate = false; ///< Each Temporal frame runs one simulation tick first.
    /// Camera yaw rate about +Y, radians per second at World::kTicksPerSecond frames per second.
    /// The path ends at the scene camera, so the last Temporal frame shares the Converge view but
    /// still moves (motion blur).
    float panRate = 0.0F;
};

/// Writes `<dir>/<scene>.{converge,temporal64}.{sdr,false_color}.png` and `<dir>/<scene>.json`
/// (luminance per capture). Renders at kCaptureExtent; Temporal frames use TAA at native scale.
/// With `denoiserSeed`, also writes the denoiser dataset dump to `<dir>/<scene>.dn/`
/// (denoiser_dump.hpp), its crops placed by the seed.
[[nodiscard]] Result<void> captureGallery(agent_mcp::Session& session, runtime::World& world,
                                          const std::string& dir, std::string_view scene,
                                          std::uint32_t convergeFrames, CaptureMotion motion,
                                          std::optional<std::uint32_t> denoiserSeed);

} // namespace kagami::mirror0
