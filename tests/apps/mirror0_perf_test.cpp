// SPDX-License-Identifier: Apache-2.0
// CPU-only report checks: overlapping GPU frames, missing samples, warmup and budget semantics.
#include "perf.hpp"

#include <kagami/core/log.hpp>

#include <cstdint>
#include <span>
#include <string_view>

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates this test process.
int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const auto args = std::span<const char* const>(argv, static_cast<std::size_t>(argc));
    const std::string_view scenario(args[1]);
    if (scenario != "overlap" && scenario != "gap" && scenario != "single" &&
        scenario != "reference" && scenario != "slow" && scenario != "floor") {
        return 2;
    }
    kagami::mirror0::PerfRecorder recorder;
    // A large epoch and a non-unit clock period catch subtraction after conversion to double.
    constexpr std::uint64_t kEpoch = std::uint64_t{1} << 60U;
    constexpr double kPeriodNs = 1000.0;
    // At the lowest render scale, a missed frame budget is out of the adapter's reach; "slow"
    // misses it although dynamic resolution had room left.
    kagami::renderer::GpuStats stats{
        .triangles = 1'500'000,
        .internalExtent = {.width = scenario == "slow" || scenario == "reference" ? 1920U : 1280U,
                           .height = 720}};
    stats.passes = {{.name = "upload_instances", .queue = kagami::rhi::QueueType::Transfer},
                    {.name = "encode", .queue = kagami::rhi::QueueType::Graphics}};
    const auto sample = [&](std::uint64_t offset) {
        stats.passes[0].begin = kEpoch + offset;
        stats.passes[0].end = kEpoch + offset + 1000;
        stats.passes[1].begin = kEpoch + offset + 29'000;
        stats.passes[1].end = kEpoch + offset + 30'000;
        recorder.record(stats, kPeriodNs);
    };
    for (std::uint64_t frame = 0; frame < 60; ++frame) {
        sample(frame * 100'000);
    }
    sample(0);
    if (scenario == "gap") {
        recorder.record({}, kPeriodNs);
        sample(30'000);
        sample(45'000);
    } else if (scenario == "overlap") {
        sample(15'000);
        sample(30'000);
    } else if (scenario == "reference") {
        sample(4000);
        sample(8000);
    }
    kagami::rhi::AdapterInfo adapter{.name = "synthetic GPU"};
    kagami::mirror0::PerfGate gate = kagami::mirror0::kA4Gate;
    if (scenario == "reference" || scenario == "floor") {
        adapter.vendorId = kagami::mirror0::kAmd;
        adapter.deviceId = kagami::mirror0::kNavi31;
    }
    if (scenario == "floor") {
        gate.frameBudgetMs = 40.0; // held, but at too low a render scale for this adapter
    }
    const auto result = recorder.report(stats, adapter, gate);
    if (!result) {
        kagami::logError("{}", result.error().message);
    }
    // "reference" holds the budget: its 30 ms spans are mostly the frames before.
    const bool fails = scenario == "slow" || scenario == "floor";
    if (result.has_value() == fails) {
        kagami::logError("unexpected A4 budget result");
        return 1;
    }
    return 0;
}
