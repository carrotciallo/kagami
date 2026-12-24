// SPDX-License-Identifier: Apache-2.0
#pragma once

// Ray-traced acoustics (docs/audio.md §7): the CPU side of shaders/acoustics.slang.

#include <kagami/renderer/acoustics.hpp>
#include <kagami/rhi/types.hpp>
#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::renderer::detail {

struct AcousticState {
    struct Slot {
        rhi::BufferHandle sources;              ///< Host-written AcousticSource records.
        rhi::BufferHandle samples;              ///< Host-readable AcousticSample records.
        std::vector<AcousticSourceDesc> traced; ///< What the frame in this slot traces.
        gpu::AcousticsParams params{};
        float seconds = 0.0F;         ///< FrameDesc::deltaSeconds of that frame.
        std::uint64_t generation = 0; ///< Reset generation of the submitted frame; 0: none.
        std::uint64_t frame = 0;      ///< Frame that submitted these samples.
    };
    std::array<Slot, rhi::kFramesInFlight> slots;
    std::uint64_t generation = 1; ///< Incremented by resetHistory.
    std::uint32_t seed = 0;
    rhi::BufferHandle paths;           ///< AcousticPath records, kept from frame to frame.
    std::uint64_t pathsGeneration = 0; ///< Of the last frame that traced them; 0: none did.
    Vec3d pathsOrigin;                 ///< Camera of that frame.

    /// Averages over time. A path takes several frames, so its energy arrives in others than its
    /// start: only the quotient of the two averages means anything.
    struct SourceAverage {
        std::uint64_t key = 0;
        float energy = 0.0F; ///< Mean of the bands.
        float starts = 0.0F; ///< Paths that started per frame.
        std::uint32_t frames = 0;
    };
    std::vector<SourceAverage> sourceAverages;
    std::array<BandValues, gpu::kAcousticBins> reflected{};
    float starts = 0.0F;
    std::uint32_t frames = 0; ///< In `reflected` since the reset.
    Acoustics result;

    void reset();
    /// Adds the records of a frame, traced `seconds` after the one before.
    void accumulate(std::span<const gpu::AcousticSample, gpu::kAcousticSamples> samples,
                    std::span<const AcousticSourceDesc> traced, float seconds);
};

} // namespace kagami::renderer::detail
