// SPDX-License-Identifier: Apache-2.0
// Shared pieces of the denoiser gates D-a, D-b and D-c (docs/rendering.md §6.3): Temporal frame
// sequences with readbacks at chosen frames, luminance and display conversions, and instance
// masks from the VisBuffer readback.
#pragma once

#include "flip_compare.hpp"
#include "gpu_test_support.hpp"
#include "restir_gate.hpp"

#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace kagami::test {

/// Rec.2020 luminance of pixel `i` of an RGBA float readback.
inline double luminanceAt(const std::vector<float>& rgba, std::size_t i) {
    return (0.2627 * rgba[i * 4]) + (0.6780 * rgba[(i * 4) + 1]) + (0.0593 * rgba[(i * 4) + 2]);
}

/// The SDR display readback as RGBA8 bytes.
inline std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> out;
    out.reserve(frame.display.size() * 4);
    for (const std::uint32_t w : frame.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            out.push_back(static_cast<std::uint8_t>(w >> shift));
        }
    }
    return out;
}

/// Linear luminance of the SDR display output, per pixel.
inline std::vector<double> displayLuminance(const renderer::FrameReadback& frame) {
    const auto linear = [](std::uint32_t byte) {
        const double v = static_cast<double>(byte) / 255.0;
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    std::vector<double> out(frame.display.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        const std::uint32_t w = frame.display[i];
        out[i] = (0.2126 * linear(w & 0xFFU)) + (0.7152 * linear((w >> 8U) & 0xFFU)) +
                 (0.0722 * linear((w >> 16U) & 0xFFU));
    }
    return out;
}

/// The VisBuffer instance of each pixel.
inline std::vector<std::uint32_t> pixelInstances(const renderer::FrameReadback& frame) {
    std::vector<std::uint32_t> out(frame.visibility.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = frame.visibility[i * 2];
    }
    return out;
}

/// Mean of `values` over the pixels where `mask` is set.
inline double maskedMean(std::span<const double> values, const std::vector<bool>& mask) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (mask[i]) {
            sum += values[i];
            ++count;
        }
    }
    REQUIRE(count > 0);
    return sum / static_cast<double>(count);
}

/// Per-pixel radiance luminance of a readback.
inline std::vector<double> radianceLuminance(const renderer::FrameReadback& frame) {
    std::vector<double> out(frame.radiance.size() / 4);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = luminanceAt(frame.radiance, i);
    }
    return out;
}

inline renderer::FrameReadback renderConverge(rhi::Device& device, renderer::Renderer& r,
                                              const renderer::FrameDesc& frame,
                                              const renderer::FrameTarget& target,
                                              std::uint32_t frames) {
    return renderGateFrames(device, r, frame, target, frames, renderer::Accumulation::Converge, 0,
                            renderer::Accumulation::Converge);
}

/// Renders `frames` Temporal frames from a reset history. `sceneAt(i)` gives frame i (its spans
/// must stay valid until the next call); frames where `readbacksAt(i)` is not None are read
/// back and handed to `onReadback(i, readback)`.
inline void
runTemporal(rhi::Device& device, renderer::Renderer& r, renderer::FrameTarget target,
            std::uint32_t frames, const std::function<renderer::FrameDesc(std::uint32_t)>& sceneAt,
            const std::function<renderer::Readback(std::uint32_t)>& readbacksAt,
            const std::function<void(std::uint32_t, const renderer::FrameReadback&)>& onReadback) {
    for (std::uint32_t i = 0; i < frames; ++i) {
        unwrap(device.beginFrame(), "beginFrame");
        renderer::FrameDesc frame = sceneAt(i);
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        frame.accumulation = renderer::Accumulation::Temporal;
        target.readbacks = readbacksAt(i);
        unwrap(r.renderFrame(frame, target), "renderFrame");
        if (target.readbacks != renderer::Readback::None) {
            onReadback(i, value(r.readback(), "readback"));
        }
    }
}

/// Number of non-finite radiance components.
inline std::size_t nonFinite(const renderer::FrameReadback& frame) {
    std::size_t count = 0;
    for (const float v : frame.radiance) {
        count += std::isfinite(v) ? 0U : 1U;
    }
    return count;
}

} // namespace kagami::test
