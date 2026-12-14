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

/// Writes `<dir>/<scene>.{converge,temporal64}.{sdr,false_color}.png` and `<dir>/<scene>.json`
/// (luminance per capture). Renders at kCaptureExtent; Temporal frames use TAA at native scale.
/// The Converge frames see a frozen world; with a non-null `animated` world, each Temporal frame
/// runs one simulation tick first (particles, moving bodies).
[[nodiscard]] Result<void> captureGallery(agent_mcp::Session& session, float ev100,
                                          const std::string& dir, std::string_view scene,
                                          std::uint32_t convergeFrames, runtime::World* animated);

} // namespace kagami::mirror0
