// SPDX-License-Identifier: Apache-2.0
// Histogram auto-exposure (docs/rendering.md §11): the CPU side of shaders/exposure.slang.

#pragma once

#include <kagami/rhi/types.hpp>
#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace kagami::renderer::detail {

/// The trimmed mean ignores the darkest 50 % and the brightest 2 % of the weighted pixels.
inline constexpr double kExposureLowTrim = 0.5;
inline constexpr double kExposureHighTrim = 0.98;
/// Adaptation time constants: the image brightens (EV100 falls) faster than it darkens.
inline constexpr double kBrightenSeconds = 0.3;
inline constexpr double kDarkenSeconds = 1.0;

inline constexpr std::uint64_t kExposureHistogramBytes =
    std::uint64_t{gpu::kExposureBins} * sizeof(std::uint32_t);

using ExposureBins = std::span<const std::uint32_t, gpu::kExposureBins>;

/// Trimmed weighted mean EV100 of the bin centers; null for an empty histogram.
[[nodiscard]] std::optional<double> histogramEv(ExposureBins bins);

/// `current` moved toward `target` over `seconds` with the time constant of its direction.
[[nodiscard]] double adaptEv(double current, double target, double seconds);

struct ExposureState {
    /// Per frame slot: host-readable kExposureBins counts, written by the frame in that slot.
    std::array<rhi::BufferHandle, rhi::kFramesInFlight> histograms{};
    /// Reset generation of the frame that wrote each slot's histogram; 0: none pending.
    std::array<std::uint64_t, rhi::kFramesInFlight> written{};
    std::uint64_t generation = 1;  ///< Incremented by resetHistory.
    std::uint64_t applied = 0;     ///< Generation of the histograms `ev100` follows.
    std::optional<double> ev100;   ///< Adapted EV100; null until the first histogram.
    float frameEv100 = 0.0F;       ///< EV100 of the frame being declared.
    float previousExposure = 0.0F; ///< FrameConstants::exposure of the last frame; 0: none.
};

} // namespace kagami::renderer::detail
