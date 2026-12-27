// SPDX-License-Identifier: Apache-2.0
// Headless render-graph aliasing and async-overlap GPU tests: transient memory reuse across
// frames, aliased buffers and textures (including write-only predecessors), pass timestamps, and
// slot reuse keyed on the full texture description (#96 A26).

#include "render_graph_gpu_common.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

struct BusyLoopParams {
    std::uint64_t output;
    std::uint32_t iterations;
    std::uint32_t count;
};

} // namespace

TEST_CASE("#299: an over-budget graph leaves both transient slots unallocated") {
    constexpr auto kCategory = static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets);
    rhi::DeviceDesc desc;
    desc.memoryBudgets[kCategory] = 6U << 20U;
    auto device = test::createDevice(desc);
    const auto before = device->memoryStats().categories[kCategory];
    rg::RenderGraph graph(device.get());

    const auto declareFill = [&](std::uint32_t count) {
        const auto buffer = graph.createBuffer(test::storageBuffer(count, "fill"));
        auto pass = graph.addPass("fill", QueueType::Graphics, [=](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(buffer), 0, std::uint64_t{count} * 4, 1);
        });
        static_cast<void>(pass.write(buffer, rg::Access::TransferDst));
        pass.sideEffect();
    };

    test::unwrap(device->beginFrame(), "beginFrame");
    declareFill(1U << 20U); // One 4 MiB block fits, both slots exceed the budget.
    const auto failed = graph.execute();
    REQUIRE_FALSE(failed.has_value());
    CHECK((failed.error().code == kagami::ErrorCode::OutOfMemory));
    CHECK(graph.plan().blockBytes <= before.budget - before.used);
    CHECK(graph.plan().blockBytes > (before.budget - before.used) / rhi::kFramesInFlight);
    const auto rejected = device->memoryStats().categories[kCategory];
    CHECK(rejected.used == before.used);
    CHECK(rejected.retiring == before.retiring);

    graph.reset();
    declareFill(512U << 10U);
    test::unwrap(graph.execute(), "retry with smaller transients");
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("aliased transients stay isolated with two frames in flight and reuse their slot") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = test::checksumPipeline(*device, spirv);
    const auto busySpirv = test::loadSpirv("render_graph/shaders/busy_loop");
    const auto busyPipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {busySpirv, "computeMain"}, .debugName = "in_flight_work"}),
                    "busy pipeline");
    static constexpr std::uint32_t kCount = 1U << 20U; // 4 MiB per buffer
    static constexpr std::size_t kStages = 6;
    static constexpr std::size_t kFrames = rhi::kFramesInFlight + 1;
    static_assert(rhi::kFramesInFlight == 2);
    std::array<rhi::BufferHandle, kFrames> outputs{};
    for (auto& output : outputs) {
        output = test::hostBuffer(*device, std::uint64_t{kCount} * sizeof(std::uint32_t),
                                  rhi::MemoryLocation::Readback, rhi::BufferUsage::TransferDst,
                                  "chain_out");
    }
    const auto transientUsed = [&] {
        return device->memoryStats()
            .categories[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)]
            .used;
    };
    const std::uint64_t baseline = transientUsed();

    rg::RenderGraph graph(device.get());
    // Record and submit only; each returned point survives the next graph.reset().
    const auto submitFrame = [&](std::size_t frame, std::uint32_t busyIterations,
                                 std::uint64_t& address) {
        const auto seed = static_cast<std::uint32_t>(frame + 1);
        test::unwrap(device->beginFrame(), "beginFrame");
        graph.reset();
        auto& g = graph;
        std::array<rg::BufferId, kStages> chain{};
        for (std::size_t i = 0; i < kStages; ++i) {
            chain[i] = g.createBuffer(test::storageBuffer(kCount, "chain"));
        }
        {
            const rg::BufferId first = chain[0];
            // Bounded GPU work lets the host submit frame B before A completes. This
            // reuses the existing overlap shader; it never polls or waits on the GPU.
            auto pass = g.addPass("in_flight_work", QueueType::Graphics,
                                  [first, busyPipeline, busyIterations](rg::PassContext& c) {
                                      c.commands().bindPipeline(busyPipeline);
                                      c.commands().pushConstants(BusyLoopParams{
                                          .output = c.device().bufferAddress(c.buffer(first)),
                                          .iterations = busyIterations,
                                          .count = 4096});
                                      c.commands().dispatch(4096 / 64, 1, 1);
                                  });
            chain[0] = pass.write(chain[0], rg::Access::StorageWrite, rg::ShaderStages::Compute);
            pass.sideEffect(); // Keep the workload even though seed overwrites it.
        }
        {
            const rg::BufferId first = chain[0];
            auto pass =
                g.addPass("seed", QueueType::Graphics, [first, seed, &address](rg::PassContext& c) {
                    address = c.device().bufferAddress(c.buffer(first));
                    c.commands().fillBuffer(c.buffer(first), 0, std::uint64_t{kCount} * 4, seed);
                });
            chain[0] = pass.write(chain[0], rg::Access::TransferDst);
        }
        for (std::size_t i = 1; i < kStages; ++i) {
            chain[i] = test::addChecksum(g, "step", QueueType::Graphics, pipeline, chain[i - 1],
                                         chain[i], kCount);
        }
        auto out = test::importBuffer(g, outputs[frame], "chain_out");
        const rg::BufferId last = chain[kStages - 1];
        auto pass = g.addPass("copy_out", QueueType::Graphics, [last, out](rg::PassContext& c) {
            c.commands().copyBuffer(c.buffer(last), 0, c.buffer(out), 0, std::uint64_t{kCount} * 4);
        });
        pass.read(last, rg::Access::TransferSrc);
        out = pass.write(out, rg::Access::TransferDst);
        test::exportToHost(g, out);
        test::unwrap(g.execute(), "execute");
        return g.exportSyncPoint(out);
    };
    std::array<std::uint64_t, kFrames> usedAfterFrame{};
    bool observedInFlight = false;
    static constexpr std::uint32_t kAttempts = 4;
    for (std::uint32_t attempt = 0; attempt < kAttempts; ++attempt) {
        std::array<rhi::SyncPoint, kFrames> done{};
        std::array<std::uint64_t, kFrames> addresses{};
        // A fast GPU can finish frame A before a slow host (e.g. under ASan) submits frame B,
        // so each retry makes the in-flight work 4x longer.
        const std::uint32_t busyIterations = 1U << (17U + (2U * attempt));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            done[frame] = submitFrame(frame, busyIterations, addresses[frame]);
            if (attempt == 0) {
                usedAfterFrame[frame] = transientUsed() - baseline;
            }
            if (frame == 1) {
                const auto ready = device->wait(done[0], 0);
                REQUIRE((ready || ready.error().code == kagami::ErrorCode::Timeout));
                observedInFlight = !ready;
            }
        }
        // Only beginFrame's slot-reuse wait may block between the three submissions.
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            test::unwrap(device->wait(done[frame]), "wait readback");
            auto expected = static_cast<std::uint32_t>(frame + 1);
            for (std::size_t i = 1; i < kStages; ++i) {
                expected = test::checksum(expected);
            }
            const auto values = test::readback<std::uint32_t>(*device, outputs[frame]);
            CHECK(std::ranges::all_of(values, [expected](auto v) { return v == expected; }));
        }
        CHECK(addresses[0] != 0);
        CHECK(addresses[0] != addresses[1]);
        CHECK(addresses[2] == addresses[0]);
        test::unwrap(device->waitIdle(), "drain attempt");
        if (observedInFlight) {
            break;
        }
    }
    REQUIRE_MESSAGE(observedInFlight, "never observed frame A pending after frame B submission");

    const rg::Plan& plan = graph.plan();
    // Each buffer is live for two consecutive passes, so two ranges suffice for six buffers.
    CHECK(plan.transientBytes == kStages * plan.transients[0].size);
    CHECK(plan.blockBytes == 2 * plan.transients[0].size);
    MESSAGE(std::format("aliasing: {} transient bytes placed in a {}-byte block ({:.1f}% saved)",
                        plan.transientBytes, plan.blockBytes,
                        100.0 * static_cast<double>(plan.transientBytes - plan.blockBytes) /
                            static_cast<double>(plan.transientBytes)));
    // The first frame allocates one block per frame slot, and later frames only reuse them.
    CHECK(usedAfterFrame[0] >= rhi::kFramesInFlight * plan.blockBytes);
    CHECK(usedAfterFrame[1] == usedAfterFrame[0]);
    CHECK(usedAfterFrame[2] == usedAfterFrame[0]);
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("aliased textures and buffers render exact results, including over a write-only "
          "predecessor") {
    auto device = test::createDevice();
    const auto mesh = test::loadSpirv("rhi/shaders/mesh_triangle_meshMain");
    const auto fragment = test::loadSpirv("rhi/shaders/mesh_triangle_fragmentMain");
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto pipeline = test::value(
        device->createMeshPipeline(rhi::MeshPipelineDesc{.mesh = {mesh, "meshMain"},
                                                         .fragment = {fragment, "fragmentMain"},
                                                         .colorFormats = formats,
                                                         .debugName = "triangle"}),
        "pipeline");
    static constexpr std::uint32_t kSize = 64;
    static constexpr std::uint32_t kFill = 0x5A5A5A5AU;
    const auto pixels =
        test::hostBuffer(*device, std::uint64_t{kSize} * kSize * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::TransferDst, "pixels");
    const auto words = test::hostBuffer(*device, 4096, rhi::MemoryLocation::Readback,
                                        rhi::BufferUsage::TransferDst, "words");
    const auto colorTarget = [](std::string_view name) {
        return rhi::TextureDesc{.width = kSize,
                                .height = kSize,
                                .format = rhi::Format::Rgba8Unorm,
                                .usage = rhi::TextureUsage::ColorAttachment |
                                         rhi::TextureUsage::TransferSrc,
                                .debugName = name};
    };

    rg::RenderGraph graph(device.get());
    for (std::uint32_t frame = 0; frame < 3; ++frame) {
        test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
            // `scratch` is written and never read; `target` takes over its memory.
            auto scratch = g.createTexture(colorTarget("scratch"));
            auto target = g.createTexture(colorTarget("target"));
            auto staging = g.createBuffer(test::storageBuffer(1024, "staging"));
            auto out = test::importBuffer(g, pixels, "pixels");
            auto outWords = test::importBuffer(g, words, "words");
            {
                auto pass = g.addPass(
                    "clear_scratch", QueueType::Graphics, [scratch](rg::PassContext& context) {
                        const std::array colors{
                            rhi::ColorAttachment{.texture = context.texture(scratch),
                                                 .clearColor = {1.0F, 1.0F, 1.0F, 1.0F}}};
                        context.commands().beginRendering(rhi::RenderingDesc{.colors = colors});
                        context.commands().endRendering();
                    });
                scratch = pass.write(scratch, rg::Access::ColorAttachmentWrite);
                pass.sideEffect();
            }
            {
                auto pass = g.addPass(
                    "triangle", QueueType::Graphics, [target, pipeline](rg::PassContext& context) {
                        const std::array colors{
                            rhi::ColorAttachment{.texture = context.texture(target),
                                                 .clearColor = {0.0F, 0.0F, 0.0F, 1.0F}}};
                        context.commands().beginRendering(rhi::RenderingDesc{.colors = colors});
                        context.commands().bindPipeline(pipeline);
                        context.commands().drawMeshTasks(1, 1, 1);
                        context.commands().endRendering();
                    });
                target = pass.write(target, rg::Access::ColorAttachmentWrite);
            }
            {
                auto pass = g.addPass("fill", QueueType::Graphics, [staging](rg::PassContext& c) {
                    c.commands().fillBuffer(c.buffer(staging), 0, 4096, kFill);
                });
                staging = pass.write(staging, rg::Access::TransferDst);
            }
            {
                auto pass = g.addPass(
                    "readback", QueueType::Graphics,
                    [target, staging, out, outWords](rg::PassContext& c) {
                        c.commands().copyTextureToBuffer(c.texture(target), 0, c.buffer(out), 0);
                        c.commands().copyBuffer(c.buffer(staging), 0, c.buffer(outWords), 0, 4096);
                    });
                pass.read(target, rg::Access::TransferSrc);
                pass.read(staging, rg::Access::TransferSrc);
                out = pass.write(out, rg::Access::TransferDst);
                outWords = pass.write(outWords, rg::Access::TransferDst);
            }
            test::exportToHost(g, out);
            test::exportToHost(g, outWords);
            return out;
        });

        const rg::Plan& plan = graph.plan();
        REQUIRE(plan.transients.size() == 3);
        // Resources are numbered in declaration order: scratch, target, staging.
        const auto placed = [&](std::uint32_t resource) {
            const auto it =
                std::ranges::find(plan.transients, resource, &rg::TransientPlacement::resource);
            REQUIRE(it != plan.transients.end());
            return *it;
        };
        const rg::TransientPlacement scratch = placed(0);
        const rg::TransientPlacement target = placed(1);
        const rg::TransientPlacement staging = placed(2);
        CHECK(scratch.offset == target.offset);
        // Buffers and textures never share a range; the texture region follows the buffers.
        CHECK(staging.offset + staging.size <= target.offset);
        CHECK(plan.blockBytes < plan.transientBytes);

        const auto rgba = test::readback<std::uint8_t>(*device, pixels);
        const auto pixel = [&](std::uint32_t x, std::uint32_t y) {
            const std::size_t i = ((std::size_t{y} * kSize) + x) * 4;
            return std::array{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
        };
        using Rgba = std::array<std::uint8_t, 4>;
        CHECK(pixel(32, 32) == Rgba{255, 0, 0, 255});
        CHECK(pixel(2, 32) == Rgba{0, 0, 0, 255}); // not the scratch target's white
        const auto values = test::readback<std::uint32_t>(*device, words);
        CHECK(std::ranges::all_of(values, [](std::uint32_t v) { return v == kFill; }));
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("async compute overlaps graphics according to pass timestamps") {
    auto device = test::createDevice();
    if (!device->queueInfo(QueueType::Graphics).timed ||
        !device->queueInfo(QueueType::AsyncCompute).timed) {
        MESSAGE("skipped: a queue has no timestamp support");
        return;
    }
    const auto spirv = test::loadSpirv("render_graph/shaders/busy_loop");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "busy_loop"}),
                    "pipeline");
    static constexpr std::uint32_t kThreads = 4096;
    static constexpr std::uint32_t kIterations = 1U << 17U; // ~3 ms per queue on an RX 7900 XT
    const auto graphicsOut =
        test::hostBuffer(*device, std::uint64_t{kThreads} * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::Storage, "busy_graphics");
    const auto computeOut =
        test::hostBuffer(*device, std::uint64_t{kThreads} * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::Storage, "busy_compute");

    rg::RenderGraph graph(device.get());
    const auto busyPass = [&](rg::RenderGraph& g, std::string_view name, QueueType queue,
                              rhi::BufferHandle buffer) {
        auto out = test::importBuffer(g, buffer, name);
        const BusyLoopParams params{
            .output = device->bufferAddress(buffer), .iterations = kIterations, .count = kThreads};
        auto pass = g.addPass(name, queue, [pipeline, params](rg::PassContext& context) {
            context.commands().bindPipeline(pipeline);
            context.commands().pushConstants(params);
            context.commands().dispatch(kThreads / 64, 1, 1);
        });
        out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        test::exportToHost(g, out, queue);
        return out;
    };

    static constexpr int kAttempts = 4;
    int overlapped = 0;
    std::optional<rhi::CalibratedTimestamp> calibration;
    if (device->optionalFeatures().calibratedTimestamps) {
        auto sample = device->calibrateTimestamps();
        test::unwrap(sample, "calibrateTimestamps");
        calibration = *sample;
    } else {
        MESSAGE("calibrated timestamps unsupported: overlap measured on device ticks only");
    }
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
            busyPass(g, "busy_graphics", QueueType::Graphics, graphicsOut);
            return busyPass(g, "busy_compute", QueueType::AsyncCompute, computeOut);
        });
        // Two more frames resolve the busy frame's timestamps; the graph publishes them.
        for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
            test::runFrame(*device, graph, [](rg::RenderGraph&) { return rg::BufferId{}; });
        }
        test::unwrap(device->waitIdle(), "waitIdle");
        const auto timings = graph.passTimings();
        const auto graphics = std::ranges::find(timings, "busy_graphics", &rg::PassTiming::name);
        const auto compute = std::ranges::find(timings, "busy_compute", &rg::PassTiming::name);
        REQUIRE(graphics != timings.end());
        REQUIRE(compute != timings.end());
        // Unavailable queries are never published, so both intervals are real.
        REQUIRE(graphics->begin != 0);
        REQUIRE(compute->begin != 0);
        REQUIRE(graphics->end > graphics->begin);
        REQUIRE(compute->end > compute->begin);
        const std::uint64_t start = std::max(graphics->begin, compute->begin);
        const std::uint64_t stop = std::min(graphics->end, compute->end);
        const double period = device->timestampPeriod();
        const auto micros = [&](std::uint64_t ticks) {
            return static_cast<double>(ticks) * period / 1000.0;
        };
        std::string line = std::format(
            "attempt {}: graphics {:.1f} us, compute {:.1f} us, overlap {:.1f} us", attempt,
            micros(graphics->end - graphics->begin), micros(compute->end - compute->begin),
            stop > start ? micros(stop - start) : 0.0);
        if (calibration) {
            // Device ticks mapped onto the host monotonic clock.
            const auto host = [&](std::uint64_t ticks) {
                return static_cast<double>(calibration->hostNanoseconds) +
                       ((static_cast<double>(ticks) -
                         static_cast<double>(calibration->deviceTicks)) *
                        period);
            };
            line += std::format(" (host clock: graphics starts at {:.0f} ns, compute at {:.0f} ns)",
                                host(graphics->begin), host(compute->begin));
        }
        MESSAGE(line);
        if (stop > start) {
            ++overlapped;
            break;
        }
    }
    CHECK(overlapped > 0);
    test::requireCleanValidation(*device);
}

TEST_CASE("a transient is recreated on its slot when only its depth changes") {
    // #96 A26: depth selects both the extent and the 2D/3D bindless namespace, so a slot whose
    // texture differs only in depth must not reuse it. Each frame slot sees 8 -> 4 -> 1 -> 1.
    auto device = test::createDevice();
    rg::RenderGraph graph(device.get());
    static_assert(rhi::kFramesInFlight == 2);
    constexpr std::array<std::uint32_t, 8> kDepths{8, 8, 4, 4, 1, 1, 1, 1};
    std::array<rhi::TextureHandle, kDepths.size()> handles{};
    for (std::size_t f = 0; f < kDepths.size(); ++f) {
        test::unwrap(device->beginFrame(), "beginFrame");
        graph.reset();
        auto volume = graph.createTexture(rhi::TextureDesc{.width = 32,
                                                           .height = 32,
                                                           .depth = kDepths[f],
                                                           .format = rhi::Format::Rgba16Float,
                                                           .usage = rhi::TextureUsage::Storage,
                                                           .debugName = "volume"});
        rhi::TextureHandle* handle = &handles[f];
        auto pass =
            graph.addPass("touch", QueueType::Graphics,
                          [volume, handle](rg::PassContext& c) { *handle = c.texture(volume); });
        pass.sideEffect();
        volume = pass.write(volume, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        test::unwrap(graph.execute(), "execute");
    }
    for (std::size_t f = rhi::kFramesInFlight; f < kDepths.size(); ++f) {
        CAPTURE(f);
        const bool sameDepth = kDepths[f] == kDepths[f - rhi::kFramesInFlight];
        CHECK((handles[f] == handles[f - rhi::kFramesInFlight]) == sameDepth);
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}
