// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/renderer/renderer.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kagami::diorama {

/// The frame times of a run (--perf).
class FrameTimes {
public:
    /// `cpuMs` is the time that the CPU worked on the frame, without waiting for the GPU.
    void record(const renderer::GpuStats& stats, double timestampPeriodNs, double cpuMs);
    /// Logs the medians and percentiles, and the median of every pass above 0.05 ms.
    void report(platform::Extent extent) const;

private:
    std::map<std::string, std::vector<double>, std::less<>> passes_;
    std::vector<double> gpu_; ///< From the end of the last frame to the end of this one.
    std::vector<double> cpu_;
    std::vector<double> scale_;
    std::uint64_t previousEnd_ = 0;
};

} // namespace kagami::diorama
