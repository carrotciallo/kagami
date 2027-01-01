// SPDX-License-Identifier: Apache-2.0
// Dynamic resolution (docs/rendering.md §7.3): the scale, the GI block and the extent of the
// network that hold a frame budget.
#pragma once

#include <kagami/rhi/device.hpp>

#include <array>
#include <cstdint>

namespace kagami::renderer {

inline constexpr std::uint32_t kMostGiBlock = 4;

/// The controller's scale and the operating point it serves (nominal scale, budget, native extent),
/// its integral term (log-scale units) and the frame timings of its open window.
struct DynamicResolution {
    static constexpr std::uint32_t kSamples = 8;
    float scale = 1.0F;
    float nominal = 0.0F;
    float network = 0.0F; ///< The widest input that the network is built for, at most nominal.
    std::uint32_t networkWindows = 0; ///< Consecutive windows asking for the same direction.
    bool growing = false;
    float budget = 0.0F;
    std::uint32_t samples = 0;
    platform::Extent native;
    std::uint32_t giBlock = kMostGiBlock;
    std::uint32_t finestGiBlock = kMostGiBlock;
    double integral = 0.0;
    double sumMs = 0.0;
    double giMs = 0.0; ///< Of gi_trace, likewise.
    /// Device frames whose timings are in the window (#96 A28).
    std::array<std::uint64_t, kSamples> sampleFrames{};
    /// Internal extent and GI block of each recent frame rendered at this operating point, by
    /// device frame; `frame` is the device frame + 1 (0: none). Timings arrive kFramesInFlight
    /// + 1 frames late and count only when their frame's tag matches the current extent.
    struct Tag {
        std::uint64_t frame = 0;
        platform::Extent extent;
        std::uint32_t giBlock = 0;
    };
    std::array<Tag, rhi::kFramesInFlight + 2> rendered{};
};

/// Per-axis internal size: `native * scale` rounded to a multiple of 8 px, and at least the third
/// that the network upscales from (§7.3).
[[nodiscard]] std::uint32_t internalSize(std::uint32_t native, float scale);

/// Closes a window whose frames took `ms` on the average, `giMs` of it for gi_trace.
void decide(DynamicResolution& state, double ms, double giMs);

} // namespace kagami::renderer
