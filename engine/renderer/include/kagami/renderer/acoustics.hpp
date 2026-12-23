// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the renderer traces for the audio mixer (docs/audio.md §7). Bands: below 800 Hz, to 8 kHz,
// above.

#include <kagami/core/math.hpp>
#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace kagami::renderer {

using BandValues = std::array<float, 3>;

/// AcousticSourceDesc::entity of a source that is no entity.
inline constexpr std::uint32_t kNoAcousticEntity = 0xFFFFFFFFU;

/// A sound source, heard from FrameDesc::camera.
struct AcousticSourceDesc {
    std::uint64_t key = 0; ///< Names the source from frame to frame; unique within one.
    Vec3d position;
    float radius = 0.25F; ///< The smaller, the sharper it disappears behind an edge.
    std::uint32_t entity = kNoAcousticEntity; ///< InstanceDesc::entity that lets its sound pass.
    /// Its share of the common reverb shape. Results are for a gain of 1.
    float gain = 1.0F;
    float minDistance = 1.0F; ///< Above 0. Closer than this it does not get louder.
};

struct AcousticSourceResult {
    std::uint64_t key = 0;
    /// Amplitude the direct path keeps, without its distance attenuation.
    BandValues bandGains{1.0F, 1.0F, 1.0F};
    /// Amplitude of all reflections together, relative to the source at its minDistance.
    float reverbSend = 0.0F;
};

struct Acoustics {
    std::vector<AcousticSourceResult> sources; ///< Of the latest frame that is back.
    /// Reflected energy by the time after the direct sound, in steps of gpu::kAcousticBinSeconds.
    /// None until the first result after a reset.
    std::optional<std::array<BandValues, gpu::kAcousticBins>> reflections;
};

} // namespace kagami::renderer
