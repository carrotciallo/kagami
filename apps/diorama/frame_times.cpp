// SPDX-License-Identifier: Apache-2.0
#include "frame_times.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <functional>
#include <limits>
#include <utility>

namespace kagami::diorama {
namespace {

[[nodiscard]] double percentile(std::vector<double> values, double p) {
    if (values.empty()) {
        return 0.0;
    }
    const auto rank = static_cast<std::ptrdiff_t>(p * static_cast<double>(values.size() - 1));
    std::ranges::nth_element(values, values.begin() + rank);
    return values[static_cast<std::size_t>(rank)];
}

} // namespace

void FrameTimes::record(const renderer::GpuStats& stats, double timestampPeriodNs, double cpuMs) {
    cpu_.push_back(cpuMs);
    if (stats.passes.empty()) {
        return;
    }
    std::uint64_t begin = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t end = 0;
    for (const rg::PassTiming& pass : stats.passes) {
        begin = std::min(begin, pass.begin);
        end = std::max(end, pass.end);
        passes_[std::string(pass.name)].push_back(static_cast<double>(pass.end - pass.begin) *
                                                  timestampPeriodNs * 1e-6);
    }
    // Frames overlap on the async queue; a frame that waited for the CPU starts late instead.
    const std::uint64_t start = std::max(begin, std::exchange(previousEnd_, end));
    if (end > start) {
        gpu_.push_back(static_cast<double>(end - start) * timestampPeriodNs * 1e-6);
        scale_.push_back(static_cast<double>(stats.internalExtent.height));
    }
}

void FrameTimes::report(platform::Extent extent) const {
    logInfo("{}x{}: {} frames; GPU median {:.2f} ms, p95 {:.2f} ms, p99 {:.2f} ms; "
            "CPU median {:.2f} ms, p95 {:.2f} ms, p99 {:.2f} ms",
            extent.width, extent.height, gpu_.size(), percentile(gpu_, 0.5), percentile(gpu_, 0.95),
            percentile(gpu_, 0.99), percentile(cpu_, 0.5), percentile(cpu_, 0.95),
            percentile(cpu_, 0.99));
    logInfo("internal height: median {}, p5 {}", percentile(scale_, 0.5), percentile(scale_, 0.05));
    std::vector<std::pair<double, std::string_view>> passes;
    passes.reserve(passes_.size());
    for (const auto& [name, times] : passes_) {
        passes.emplace_back(percentile(times, 0.5), name);
    }
    std::ranges::sort(passes, std::greater{});
    for (const auto& [ms, name] : passes) {
        if (ms >= 0.05) {
            logInfo("  {:<24} {:.2f} ms", name, ms);
        }
    }
}

} // namespace kagami::diorama
