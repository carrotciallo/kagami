// SPDX-License-Identifier: Apache-2.0
// Histogram auto-exposure (docs/rendering.md §11). shaders/exposure.slang bins the native
// radiance before the DRT into a transient device buffer, copied into the frame slot's
// host-readable histogram. When the slot comes around again (beginFrame has waited for it), the
// CPU takes the trimmed mean and adapts the exposure of the frame being declared.

#include "exposure.hpp"

#include "renderer_impl.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace kagami::renderer {
namespace {
constexpr auto kCompute = rg::ShaderStages::Compute;
} // namespace

namespace detail {

std::optional<double> histogramEv(ExposureBins bins) {
    std::uint64_t total = 0;
    for (const std::uint32_t count : bins) {
        total += count;
    }
    if (total == 0) {
        return std::nullopt;
    }
    const double low = kExposureLowTrim * static_cast<double>(total);
    const double high = kExposureHighTrim * static_cast<double>(total);
    constexpr double kBinEv = (gpu::kExposureMaxEv - gpu::kExposureMinEv) / gpu::kExposureBins;
    double begin = 0.0;
    double weighted = 0.0;
    double kept = 0.0;
    for (std::size_t i = 0; i < bins.size(); ++i) {
        const double end = begin + static_cast<double>(bins[i]);
        // The part of this bin inside [low, high] of the cumulative weight.
        const double overlap = std::max(std::min(end, high) - std::max(begin, low), 0.0);
        weighted += overlap * (gpu::kExposureMinEv + ((static_cast<double>(i) + 0.5) * kBinEv));
        kept += overlap;
        begin = end;
    }
    return weighted / kept;
}

double adaptEv(double current, double target, double seconds) {
    const double tau = target < current ? kBrightenSeconds : kDarkenSeconds;
    return target + ((current - target) * std::exp(-seconds / tau));
}

} // namespace detail

void Renderer::Impl::updateExposure(const FrameDesc& frame, std::uint32_t slotIndex) {
    detail::ExposureState& e = autoExposure;
    if (frame.camera.exposure == ExposureMode::Manual) {
        // Switching back to Auto starts again from the camera's EV100.
        e.ev100.reset();
        e.written.fill(0);
        e.frameEv100 = frame.camera.ev100;
        return;
    }
    if (frame.resetHistory) {
        ++e.generation;
    }
    const std::uint64_t written = std::exchange(e.written[slotIndex], 0);
    // Histograms of frames before the latest reset describe a scene that is gone.
    if (written == e.generation) {
        std::array<std::uint32_t, gpu::kExposureBins> bins{};
        std::memcpy(bins.data(), device->mappedBytes(e.histograms[slotIndex]).data(), sizeof(bins));
        if (const auto target = detail::histogramEv(bins)) {
            constexpr double kExposureDeadband = 0.035;
            const bool snap = !e.ev100 || e.applied != written;
            if (snap) {
                e.ev100 = target;
            } else if (std::abs(*target - *e.ev100) > kExposureDeadband) {
                // Adapt toward the near edge of the deadband so static-shot histogram jitter
                // does not breathe globally and crossing the threshold never steps.
                const double goal =
                    *target + (*target > *e.ev100 ? -kExposureDeadband : kExposureDeadband);
                e.ev100 = detail::adaptEv(*e.ev100, goal, frame.deltaSeconds);
            }
            e.applied = written;
        }
    }
    e.frameEv100 = static_cast<float>(e.ev100.value_or(frame.camera.ev100));
}

void Renderer::Impl::declareExposure(const FrameDesc& frame, std::uint32_t slotIndex) {
    if (frame.camera.exposure == ExposureMode::Manual) {
        return;
    }
    detail::ExposureState& e = autoExposure;
    rg::BufferId bins = graph.createBuffer(
        rhi::BufferDesc{.size = detail::kExposureHistogramBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                 rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "exposure_bins"});
    {
        auto pass =
            graph.addPass("exposure_clear", rhi::QueueType::Graphics, [bins](rg::PassContext& c) {
                c.commands().fillBuffer(c.buffer(bins), 0, detail::kExposureHistogramBytes, 0);
            });
        bins = pass.write(bins, rg::Access::TransferDst);
    }
    {
        auto pass = graph.addPass(
            "exposure_histogram", rhi::QueueType::Graphics, [this, bins](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.exposure);
                c.commands().pushConstants(
                    gpu::ExposureParams{.frame = frameAddress,
                                        .histogram = device->bufferAddress(c.buffer(bins)),
                                        .radiance = storageSlot(c, ids.output),
                                        .padding = 0});
                // 16 x 16 threads per group, each metering one pixel of a 4 x 4 block
                // (shaders/exposure.slang).
                constexpr std::uint32_t kGroupPixels = 16 * 4;
                c.commands().dispatch((nativeExtent.width + kGroupPixels - 1) / kGroupPixels,
                                      (nativeExtent.height + kGroupPixels - 1) / kGroupPixels, 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.output, rg::Access::StorageRead, kCompute);
        bins = pass.write(bins, rg::Access::StorageWrite, kCompute);
    }
    rg::BufferId histogram =
        graph.importBuffer(e.histograms[slotIndex], rg::ImportDesc{.name = "exposure_histogram"});
    {
        auto pass = graph.addPass(
            "exposure_readback", rhi::QueueType::Graphics, [bins, histogram](rg::PassContext& c) {
                c.commands().copyBuffer(c.buffer(bins), 0, c.buffer(histogram), 0,
                                        detail::kExposureHistogramBytes);
            });
        pass.read(bins, rg::Access::TransferSrc);
        histogram = pass.write(histogram, rg::Access::TransferDst);
    }
    graph.exportBuffer(histogram, rg::ResourceState{.access = rg::Access::HostRead});
    ids.exposureHistogram = histogram;
}

} // namespace kagami::renderer
