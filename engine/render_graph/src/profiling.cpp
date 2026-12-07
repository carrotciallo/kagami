// SPDX-License-Identifier: Apache-2.0
// Forwards resolved pass timings to Tracy as GPU zones, one GPU context per timed logical queue
// (docs/render_graph.md §Timing and Profiling). Compiles to nothing without KAGAMI_ENABLE_TRACY.

#include "graph_impl.hpp"

#ifdef KAGAMI_ENABLE_TRACY
#include <tracy/TracyC.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#endif

namespace kagami::rg {

#ifdef KAGAMI_ENABLE_TRACY

namespace {

constexpr std::uint8_t kTracyVulkanContext = 2; // tracy::GpuContextType::Vulkan
constexpr std::string_view kSourceFile = __FILE__;
constexpr std::string_view kFunction = "RenderGraph::execute";

// Tracy context ids and query ids are process-wide: every graph (and every device a process
// creates in turn) shares one GPU context per logical queue.
std::array<std::atomic<bool>, rhi::kQueueTypeCount> gContextAnnounced{};
std::atomic<std::uint16_t> gNextQuery{0};

} // namespace

void RenderGraph::Impl::emitProfilerZones() {
    if (timings.empty()) {
        return;
    }
    const auto period = static_cast<float>(device->timestampPeriod());
    for (const PassTiming& timing : timings) {
        const auto queue = static_cast<std::size_t>(timing.queue);
        // The engine owns every GPU context in the process, so the queue index is the context
        // id. Contexts start at the current device time: calibrated when the device supports it,
        // otherwise the first published timestamp (then offset by the frames in flight).
        const auto context = static_cast<std::uint8_t>(queue);
        if (!gContextAnnounced[queue].exchange(true)) {
            auto calibrated = device->calibrateTimestamps();
            const std::uint64_t now = calibrated ? calibrated->deviceTicks : timing.begin;
            ___tracy_emit_gpu_new_context_serial(
                ___tracy_gpu_new_context_data{.gpuTime = static_cast<std::int64_t>(now),
                                              .period = period,
                                              .context = context,
                                              .flags = 0,
                                              .type = kTracyVulkanContext});
            const std::string_view name = rhi::toString(timing.queue);
            ___tracy_emit_gpu_context_name_serial(
                ___tracy_gpu_context_name_data{.context = context,
                                               .name = name.data(),
                                               .len = static_cast<std::uint16_t>(name.size())});
        }
        const std::uint64_t location = ___tracy_alloc_srcloc_name(
            __LINE__, kSourceFile.data(), kSourceFile.size(), kFunction.data(), kFunction.size(),
            timing.name.data(), timing.name.size(), 0);
        const auto beginQuery = static_cast<std::uint16_t>(gNextQuery.fetch_add(2));
        const auto endQuery = static_cast<std::uint16_t>(beginQuery + 1);
        ___tracy_emit_gpu_zone_begin_alloc_serial(___tracy_gpu_zone_begin_data{
            .srcloc = location, .queryId = beginQuery, .context = context});
        ___tracy_emit_gpu_zone_end_serial(
            ___tracy_gpu_zone_end_data{.queryId = endQuery, .context = context});
        ___tracy_emit_gpu_time_serial(
            ___tracy_gpu_time_data{.gpuTime = static_cast<std::int64_t>(timing.begin),
                                   .queryId = beginQuery,
                                   .context = context});
        ___tracy_emit_gpu_time_serial(
            ___tracy_gpu_time_data{.gpuTime = static_cast<std::int64_t>(timing.end),
                                   .queryId = endQuery,
                                   .context = context});
    }
}

#else

void RenderGraph::Impl::emitProfilerZones() {}

#endif

} // namespace kagami::rg
