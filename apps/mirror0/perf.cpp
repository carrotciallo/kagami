// SPDX-License-Identifier: Apache-2.0
#include "perf.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>

#include <algorithm>
#include <limits>

namespace kagami::mirror0 {
namespace {

constexpr std::uint32_t kWarmupFrames = 60;
constexpr std::uint32_t kMinTriangles = 1'500'000;
// Temporarily relaxed from Phase 7a M3 (ReSTIR GI, 10.5 ms), M4 (denoiser, 11.5 ms) and M4b (back
// to 10.5 ms) until M5 dynamic resolution restores the docs/prototype.md A4 line of 8 ms
// (docs/rendering.md §12).
constexpr double kFrameBudgetMs = 10.5;
constexpr double kMemoryBudgetBytes = 2.0 * 1024.0 * 1024.0 * 1024.0;
constexpr double kMiB = 1024.0 * 1024.0;
// The frame budget is defined on the RDNA 3 reference GPU (docs/prototype.md A4): Navi 31,
// RX 7900 XT / XTX. Other adapters report their timings without gating on them.
constexpr std::uint32_t kReferenceVendorId = 0x1002;
constexpr std::uint32_t kReferenceDeviceId = 0x744C;

[[nodiscard]] double percentile(std::vector<double> values, double p) {
    const auto rank = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1));
    std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(rank));
    return values[rank];
}

} // namespace

Result<void> addPerfField(renderer::Renderer& renderer, runtime::AssetLibrary& assets,
                          runtime::Registry& scene, const Vec3d& origin) {
    auto sphere = assets.addMesh(renderer, "perf_sphere", runtime::makeSphere(0.3F, 128, 256),
                                 renderer::MaterialDesc{.baseColorFactor = {0.7F, 0.7F, 0.7F, 1.0F},
                                                        .metallic = 0.0F,
                                                        .roughness = 0.5F});
    if (!sphere) {
        return std::unexpected(sphere.error());
    }
    // A 6 x 4 grid across the view, between the camera (z = 3.6) and the window wall.
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 6; ++column) {
            const runtime::Transform place{
                .position = origin + Vec3d{-1.75 + (0.7 * column), 0.55 + (0.6 * row), 0.5}};
            const runtime::Entity entity = scene.create();
            scene.set(entity, runtime::Transform{place});
            scene.set(entity, runtime::Model{.asset = assets.at(*sphere).guid});
        }
    }
    return {};
}

void PerfRecorder::record(const renderer::GpuStats& stats, double timestampPeriodNs) {
    if (++seen_ <= kWarmupFrames || stats.passes.empty()) {
        return;
    }
    std::uint64_t begin = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t end = 0;
    for (const rg::PassTiming& pass : stats.passes) {
        begin = std::min(begin, pass.begin);
        end = std::max(end, pass.end);
        const double ms = static_cast<double>(pass.end - pass.begin) * timestampPeriodNs * 1e-6;
        passMs_[std::string(pass.name)].push_back(ms);
    }
    // All queues share the device timestamp domain, so the span covers async work too.
    frames_.push_back({.spanMs = static_cast<double>(end - begin) * timestampPeriodNs * 1e-6,
                       .end = end,
                       .sequence = seen_});
    timestampPeriodNs_ = timestampPeriodNs;
}

Result<void> PerfRecorder::report(const renderer::GpuStats& last,
                                  const rhi::AdapterInfo& adapter) const {
    if (frames_.empty()) {
        return makeError(ErrorCode::Internal, "no timed frames recorded");
    }
    // Completion statistics are derived once at report time, without another per-frame vector.
    std::vector<double> spans;
    std::vector<double> completions;
    spans.reserve(frames_.size());
    completions.reserve(frames_.size() - 1);
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        const FrameSample& frame = frames_[i];
        spans.push_back(frame.spanMs);
        if (i == 0 || frame.sequence != frames_[i - 1].sequence + 1) {
            continue;
        }
        // A4 ends with encode on Graphics: final timestamps follow frame submission order.
        const std::uint64_t previous = frames_[i - 1].end;
        KAGAMI_ASSERT(frame.end > previous, "A4 frame completion timestamps must advance");
        completions.push_back(static_cast<double>(frame.end - previous) * timestampPeriodNs_ *
                              1e-6);
    }
    const double median = percentile(spans, 0.5);
    const double p95 = percentile(spans, 0.95);
    logInfo("A4 perf: {} frames at {}x{}, {} triangles submitted", frames_.size(),
            kPerfExtent.width, kPerfExtent.height, last.triangles);
    logInfo("A4 GPU frame span: median {:.3f} ms, p95 {:.3f} ms (budget {} ms)", median, p95,
            kFrameBudgetMs);
    if (completions.empty()) {
        logInfo("A4 GPU completion interval: unavailable (need two adjacent timed frames)");
    } else {
        logInfo("A4 GPU completion interval: median {:.3f} ms, p95 {:.3f} ms ({} intervals)",
                percentile(completions, 0.5), percentile(completions, 0.95), completions.size());
    }
    for (const auto& [name, samples] : passMs_) {
        logInfo("  pass {:<18} median {:.3f} ms", name, percentile(samples, 0.5));
    }
    double total = 0.0;
    for (std::size_t c = 0; c < rhi::kMemoryCategoryCount; ++c) {
        const auto used = static_cast<double>(last.memory.categories.at(c).used);
        total += used;
        logInfo("  memory {:<24} {:.1f} MiB", rhi::toString(static_cast<rhi::MemoryCategory>(c)),
                used / kMiB);
    }
    logInfo("A4 memory: {:.1f} MiB in categories, {:.1f} MiB device-local reported by the driver",
            total / kMiB, static_cast<double>(last.memory.deviceLocalUsage) / kMiB);
    if (last.triangles < kMinTriangles || total > kMemoryBudgetBytes ||
        static_cast<double>(last.memory.deviceLocalUsage) > kMemoryBudgetBytes) {
        return makeError(ErrorCode::Internal, "A4 budget exceeded");
    }
    if (adapter.vendorId != kReferenceVendorId || adapter.deviceId != kReferenceDeviceId) {
        logInfo("A4 frame budget not gated: '{}' is not the reference GPU", adapter.name);
        return {};
    }
    if (median > kFrameBudgetMs) {
        return makeError(ErrorCode::Internal, "A4 budget exceeded");
    }
    return {};
}

} // namespace kagami::mirror0
