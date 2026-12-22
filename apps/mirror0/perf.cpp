// SPDX-License-Identifier: Apache-2.0
#include "perf.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <format>
#include <limits>
#include <string>

namespace kagami::mirror0 {
namespace {

constexpr std::uint32_t kWarmupFrames = 60;
constexpr double kMiB = 1024.0 * 1024.0;
/// Dynamic resolution goes no lower (docs/rendering.md §7.3).
constexpr double kMinScale = 0.5;

[[nodiscard]] double percentile(std::vector<double> values, double p) {
    const auto rank = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1));
    std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(rank));
    return values[rank];
}

} // namespace

Result<std::vector<runtime::Camera>> loadCameraPath(const std::filesystem::path& file,
                                                    std::string_view name, const Vec3d& origin) {
    auto bytes = platform::readFile(file);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): UTF-8 bytes viewed as chars.
    const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    auto cameras = runtime::readCameraPath(text, name);
    if (cameras) {
        for (runtime::Camera& camera : *cameras) {
            camera.position = camera.position + origin;
        }
    }
    return cameras;
}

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
    frames_.push_back(
        {.spanMs = static_cast<double>(end - begin) * timestampPeriodNs * 1e-6,
         .end = end,
         .sequence = seen_,
         .scale = static_cast<double>(stats.internalExtent.width) / kPerfExtent.width});
    timestampPeriodNs_ = timestampPeriodNs;
    for (std::size_t c = 0; c < rhi::kMemoryCategoryCount; ++c) {
        std::uint64_t& used = peak_.categories.at(c).used;
        used = std::max(used, stats.memory.categories.at(c).used);
    }
    peak_.deviceLocalUsage = std::max(peak_.deviceLocalUsage, stats.memory.deviceLocalUsage);
}

Result<void> PerfRecorder::report(const renderer::GpuStats& last, const rhi::AdapterInfo& adapter,
                                  const PerfGate& gate, bool dynamic) const {
    if (frames_.empty()) {
        return makeError(ErrorCode::Internal, "no timed frames recorded");
    }
    // Completion statistics are derived once at report time, without another per-frame vector.
    std::vector<double> spans;
    std::vector<double> times; // The spans less their overlap with the previous frame.
    std::vector<double> completions;
    std::vector<double> scales;
    spans.reserve(frames_.size());
    times.reserve(frames_.size());
    scales.reserve(frames_.size());
    double meanScale = 0.0;
    completions.reserve(frames_.size() - 1);
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        const FrameSample& frame = frames_[i];
        spans.push_back(frame.spanMs);
        times.push_back(frame.spanMs);
        scales.push_back(frame.scale);
        meanScale += frame.scale / static_cast<double>(frames_.size());
        if (i == 0 || frame.sequence != frames_[i - 1].sequence + 1) {
            continue;
        }
        // A4 ends with encode on Graphics: final timestamps follow frame submission order.
        const std::uint64_t previous = frames_[i - 1].end;
        KAGAMI_ASSERT(frame.end > previous, "A4 frame completion timestamps must advance");
        completions.push_back(static_cast<double>(frame.end - previous) * timestampPeriodNs_ *
                              1e-6);
        times.back() = std::min(times.back(), completions.back());
    }
    logInfo("{} perf: {} frames at {}x{} (last internal {}x{}), {} triangles submitted", gate.name,
            frames_.size(), kPerfExtent.width, kPerfExtent.height, last.internalExtent.width,
            last.internalExtent.height, last.triangles);
    logInfo("{} GPU frame time: median {:.3f} ms, p95 {:.3f} ms (budget {} ms at p{:.0f})",
            gate.name, percentile(times, 0.5), percentile(times, 0.95), gate.frameBudgetMs,
            gate.framePercentile * 100.0);
    logInfo("{} GPU frame span: median {:.3f} ms, p95 {:.3f} ms", gate.name, percentile(spans, 0.5),
            percentile(spans, 0.95));
    logInfo("{} render scale: mean {:.3f}, p5 {:.3f}", gate.name, meanScale,
            percentile(scales, 0.05));
    if (completions.empty()) {
        logInfo("{} GPU completion interval: unavailable (need two adjacent timed frames)",
                gate.name);
    } else {
        logInfo("{} GPU completion interval: median {:.3f} ms, p95 {:.3f} ms ({} intervals)",
                gate.name, percentile(completions, 0.5), percentile(completions, 0.95),
                completions.size());
    }
    for (const auto& [name, samples] : passMs_) {
        logInfo("  pass {:<18} median {:.3f} ms", name, percentile(samples, 0.5));
    }
    double total = 0.0;
    for (std::size_t c = 0; c < rhi::kMemoryCategoryCount; ++c) {
        const auto used = static_cast<double>(peak_.categories.at(c).used);
        total += used;
        logInfo("  memory {:<24} {:.1f} MiB", rhi::toString(static_cast<rhi::MemoryCategory>(c)),
                used / kMiB);
    }
    logInfo("{} memory: {:.1f} MiB in categories, {:.1f} MiB device-local reported by the driver",
            gate.name, total / kMiB, static_cast<double>(peak_.deviceLocalUsage) / kMiB);
    const std::string exceeded = std::format("{} gate exceeded", gate.name);
    if (last.triangles < gate.minTriangles || total > gate.memoryBudgetBytes ||
        static_cast<double>(peak_.deviceLocalUsage) > gate.memoryBudgetBytes) {
        return makeError(ErrorCode::Internal, exceeded);
    }
    if (!dynamic) {
        logInfo("{} frame budget not gated: fixed render scale", gate.name);
        return {};
    }
    const bool held = percentile(times, gate.framePercentile) <= gate.frameBudgetMs;
    const auto floor = std::ranges::find_if(gate.floors, [&adapter](const ScaleFloor& f) {
        return f.vendorId == adapter.vendorId && f.deviceId == adapter.deviceId;
    });
    if (floor != gate.floors.end()) {
        logInfo("{} render scale floor of '{}': {:.3f}", gate.name, adapter.name, floor->scale);
        return held && meanScale >= floor->scale ? Result<void>{}
                                                 : makeError(ErrorCode::Internal, exceeded);
    }
    // Out of reach: enough frames keep the budget without those that had no scale left to give.
    std::size_t late = 0;
    for (std::size_t i = 0; i < times.size(); ++i) {
        late += scales[i] > kMinScale && times[i] > gate.frameBudgetMs ? 1U : 0U;
    }
    if (!held && static_cast<double>(late) <=
                     (1.0 - gate.framePercentile) * static_cast<double>(times.size())) {
        logInfo("{} frame budget out of reach of '{}', even at render scale {}", gate.name,
                adapter.name, kMinScale);
        return {};
    }
    return held ? Result<void>{} : makeError(ErrorCode::Internal, exceeded);
}

} // namespace kagami::mirror0
