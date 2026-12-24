// SPDX-License-Identifier: Apache-2.0
// The R-DI / R-GI gate method (docs/rendering.md §4.2): the real-time path averaged over frames
// 64-1087 of a static camera (Accumulation::Mean, denoiser off) against Converge at 4096 frames.
#pragma once

#include "gpu_test_support.hpp"
#include "ldr_flip_rgba.hpp"
#include "reference_cache.hpp"

#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <source_location>
#include <vector>

namespace kagami::test {

inline constexpr platform::Extent kGateExtent{.width = 480, .height = 270};
inline constexpr std::uint32_t kGateWarmupFrames = 64; ///< Temporal, reservoirs warming up.
inline constexpr std::uint32_t kGateMeanFrames = 1024; ///< Frames 64-1087, averaged.
inline constexpr std::uint32_t kGateReferenceFrames = 4096;

/// Renders `frame` `frames` times from a reset history, with `accumulation` switching to
/// `after` from frame `switchAt` on; reads back radiance and display on the last frame.
inline renderer::FrameReadback
renderGateFrames(rhi::Device& device, renderer::Renderer& r, renderer::FrameDesc frame,
                 renderer::FrameTarget target, std::uint32_t frames, renderer::Accumulation before,
                 std::uint32_t switchAt, renderer::Accumulation after) {
    for (std::uint32_t i = 0; i < frames; ++i) {
        unwrap(device.beginFrame(), "beginFrame");
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        frame.accumulation = i < switchAt ? before : after;
        renderer::FrameTarget t = target;
        t.readbacks = i + 1 == frames ? renderer::Readback::Radiance | renderer::Readback::Display
                                      : renderer::Readback::None;
        unwrap(r.renderFrame(frame, t), "renderFrame");
    }
    return value(r.readback(), "readback");
}

/// The real-time side of the gate: Temporal warm-up, then the Mean average.
inline renderer::FrameReadback renderRealtime(rhi::Device& device, renderer::Renderer& r,
                                              const renderer::FrameDesc& frame,
                                              const renderer::FrameTarget& target) {
    return renderGateFrames(device, r, frame, target, kGateWarmupFrames + kGateMeanFrames,
                            renderer::Accumulation::Temporal, kGateWarmupFrames,
                            renderer::Accumulation::Mean);
}

/// Converge over `frames` frames; cached on disk (reference_cache.hpp), keyed by the call site.
inline renderer::FrameReadback
renderConverge(ReferenceScene scene, rhi::Device& device, renderer::Renderer& r,
               const renderer::FrameDesc& frame, const renderer::FrameTarget& target,
               std::uint32_t frames, std::source_location where = std::source_location::current()) {
    return cachedReference(scene, device, frame, target, frames, where, [&] {
        return renderGateFrames(device, r, frame, target, frames, renderer::Accumulation::Converge,
                                0, renderer::Accumulation::Converge);
    });
}

inline renderer::FrameReadback
renderReference(ReferenceScene scene, rhi::Device& device, renderer::Renderer& r,
                const renderer::FrameDesc& frame, const renderer::FrameTarget& target,
                std::source_location where = std::source_location::current()) {
    return renderConverge(scene, device, r, frame, target, kGateReferenceFrames, where);
}

struct GateMetrics {
    double meanError = 0.0; ///< |mean L - mean L_ref| / mean L_ref.
    double p95Error = 0.0;  ///< 95th percentile of the per-pixel relative luminance error.
    float flip = 0.0F;      ///< Mean LDR-FLIP of the SDR display output.
    std::size_t nonFinite = 0;
};

/// Compares a real-time readback with the reference. The per-pixel error is relative to the
/// reference luminance, floored at 10 % of its mean so that near-black pixels (deep shadow,
/// background) count by absolute error instead of dividing by noise.
inline GateMetrics compareToReference(const renderer::FrameReadback& reference,
                                      const renderer::FrameReadback& test) {
    const auto luminance = [](const std::vector<float>& rgba, std::size_t pixel) {
        return (0.2627 * rgba[pixel * 4]) + (0.6780 * rgba[(pixel * 4) + 1]) +
               (0.0593 * rgba[(pixel * 4) + 2]);
    };
    const std::size_t pixels = std::size_t{reference.width} * reference.height;
    GateMetrics m;
    double sumReference = 0.0;
    double sumTest = 0.0;
    for (std::size_t i = 0; i < pixels; ++i) {
        for (std::size_t c = 0; c < 4; ++c) {
            m.nonFinite += std::isfinite(test.radiance[(i * 4) + c]) ? 0U : 1U;
        }
        sumReference += luminance(reference.radiance, i);
        sumTest += luminance(test.radiance, i);
    }
    const double meanReference = sumReference / static_cast<double>(pixels);
    m.meanError = std::abs(sumTest - sumReference) / sumReference;
    std::vector<double> errors(pixels);
    for (std::size_t i = 0; i < pixels; ++i) {
        const double ref = luminance(reference.radiance, i);
        errors[i] =
            std::abs(luminance(test.radiance, i) - ref) / std::max(ref, 0.1 * meanReference);
    }
    const auto p95 = errors.begin() + static_cast<std::ptrdiff_t>((pixels * 95) / 100);
    std::nth_element(errors.begin(), p95, errors.end());
    m.p95Error = *p95;
    const auto bytes = [](const renderer::FrameReadback& frame) {
        std::vector<std::uint8_t> out;
        out.reserve(frame.display.size() * 4);
        for (const std::uint32_t w : frame.display) {
            for (unsigned shift = 0; shift < 32U; shift += 8U) {
                out.push_back(static_cast<std::uint8_t>(w >> shift));
            }
        }
        return out;
    };
    m.flip = static_cast<float>(
        meanFlip(bytes(reference), bytes(test), reference.width, reference.height));
    return m;
}

} // namespace kagami::test
