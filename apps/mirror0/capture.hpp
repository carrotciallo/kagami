// SPDX-License-Identifier: Apache-2.0
#pragma once

// Optical gallery captures (docs/rendering.md §15): one scene view as a Converge reference and
// as the Temporal frame 64 frames after a camera cut, each as an SDR display PNG, a false-color
// luminance PNG and luminance telemetry.

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace kagami::mirror0 {

inline constexpr platform::Extent kCaptureExtent{.width = 1920, .height = 1080};
inline constexpr std::uint32_t kGalleryConvergeFrames = 4096;
/// The Temporal capture is this many frames after the cut, the cut frame being the first.
inline constexpr std::uint32_t kGalleryTemporalFrames = 64;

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
[[nodiscard]] Result<void> captureGallery(agent_mcp::Session& session, runtime::World& world,
                                          const std::string& dir, std::string_view scene,
                                          std::uint32_t convergeFrames, CaptureMotion motion);

} // namespace kagami::mirror0
