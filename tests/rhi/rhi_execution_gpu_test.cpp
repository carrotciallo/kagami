// SPDX-License-Identifier: Apache-2.0
// Headless RHI execution GPU tests: transfer-queue upload and pass timings, abandoned command
// lists, device-lost fault injection with breadcrumb reports, and the hang timeout.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::PipelineStage;
using rhi::QueueType;

TEST_CASE("resetting inactive ray reconstruction preserves frame recording") {
    auto device = test::createDevice();
    test::unwrap(device->resetRayReconstruction(), "resetRayReconstruction");
    test::unwrap(device->beginFrame(), "beginFrame");
    auto list = test::value(device->beginCommandList(QueueType::Graphics), "list");
    const rhi::CommandList::RayReconstruction frame{};
    if (device->adapter().vendorId != 0x10deU) {
        CHECK_FALSE(list.tryRayReconstruction(frame));
    }
}

TEST_CASE("ray reconstruction rejects invalid exposure before accessing textures") {
    auto device = test::createDevice();
    test::unwrap(device->beginFrame(), "beginFrame");
    auto list = test::value(device->beginCommandList(QueueType::Graphics), "list");
    rhi::CommandList::RayReconstruction frame{};
    frame.preExposure = 0.0F;
    CHECK_FALSE(list.tryRayReconstruction(frame));
}

TEST_CASE("buffer upload on the transfer queue is visible to the graphics queue") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = test::checksumPipeline(*device, spirv);
    MESSAGE("graphics family " << device->queueInfo(QueueType::Graphics).family
                               << ", transfer family "
                               << device->queueInfo(QueueType::Transfer).family);

    constexpr std::uint32_t kCount = 1024;
    std::vector<std::uint32_t> data(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        data[i] = (i * 7U) + 3U;
    }
    const auto staging =
        test::hostBuffer(*device, kCount * sizeof(std::uint32_t), rhi::MemoryLocation::Upload,
                         rhi::BufferUsage::TransferSrc, "upload_staging");
    test::upload(*device, staging, std::span<const std::uint32_t>(data));
    const auto gpuBuffer =
        test::value(device->createBuffer(rhi::BufferDesc{.size = kCount * sizeof(std::uint32_t),
                                                         .usage = rhi::BufferUsage::TransferDst |
                                                                  rhi::BufferUsage::Storage,
                                                         .debugName = "uploaded"}),
                    "gpuBuffer");
    const auto output =
        test::hostBuffer(*device, kCount * sizeof(std::uint32_t), rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::Storage, "checksum");
    const test::BufferChecksumParams checksumParams{.input = device->bufferAddress(gpuBuffer),
                                                    .output = device->bufferAddress(output),
                                                    .count = kCount,
                                                    .padding = 0};
    // The graph releases the buffer on the transfer queue, acquires it on the graphics queue
    // and makes the graphics submission wait for the transfer submission.
    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = test::importBuffer(g, staging, "upload_staging");
        auto uploaded = test::importBuffer(g, gpuBuffer, "uploaded");
        auto out = test::importBuffer(g, output, "checksum");
        {
            auto pass = g.addPass("upload", QueueType::Transfer,
                                  [stagingId, uploaded](rg::PassContext& context) {
                                      context.commands().copyBuffer(context.buffer(stagingId), 0,
                                                                    context.buffer(uploaded), 0,
                                                                    kCount * sizeof(std::uint32_t));
                                  });
            pass.read(stagingId, rg::Access::TransferSrc);
            uploaded = pass.write(uploaded, rg::Access::TransferDst);
        }
        {
            auto pass = g.addPass("checksum", QueueType::Graphics,
                                  [pipeline, checksumParams](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(checksumParams);
                                      context.commands().dispatch(kCount / 64, 1, 1);
                                  });
            pass.read(uploaded, rg::Access::StorageRead, rg::ShaderStages::Compute);
            out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        test::exportToHost(g, out);
        return out;
    });

    const auto result = test::readback<std::uint32_t>(*device, output);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        wrong += result[i] == (data[i] * 3U) + 1U ? 0U : 1U;
    }
    CHECK(wrong == 0);

    // Pass timings resolve when the frame's slot is recycled kFramesInFlight frames later; the
    // graph publishes them on its next execute() in that frame.
    if (device->queueInfo(QueueType::Graphics).timed) {
        for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
            test::runFrame(*device, graph, [](rg::RenderGraph&) { return rg::BufferId{}; });
        }
        const auto timings = graph.passTimings();
        const auto checksum = std::ranges::find(timings, "checksum", &rg::PassTiming::name);
        REQUIRE(checksum != timings.end());
        CHECK((checksum->queue == QueueType::Graphics));
        CHECK(checksum->begin != 0);
        CHECK(checksum->end >= checksum->begin);
    }

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("abandoned command lists neither block frame recycling nor leak into later frames") {
    auto device = test::createDevice();
    test::unwrap(device->beginFrame(), "beginFrame");
    auto abandoned = test::value(device->beginCommandList(QueueType::Graphics), "list");
    abandoned.beginPass("abandoned");
    const auto query = abandoned.writeTimestamp(PipelineStage::AllCommands);
    abandoned.endPass();
    // Never submitted. Recycling its frame slot must not wait for the unwritten query.
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        test::unwrap(device->beginFrame(), "beginFrame");
    }
    if (query.has_value()) {
        const auto ticks = device->resolvedTimestamps(QueueType::Graphics);
        REQUIRE(ticks.size() > *query);
        CHECK(ticks[*query] == 0); // unavailable, reported as 0
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("device-lost fault injection produces a breadcrumb report") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = test::checksumPipeline(*device, spirv);
    const auto buffer =
        test::value(device->createBuffer(rhi::BufferDesc{.size = 256,
                                                         .usage = rhi::BufferUsage::Storage |
                                                                  rhi::BufferUsage::TransferDst,
                                                         .debugName = "lost_buffer"}),
                    "buffer");

    const test::BufferChecksumParams params{.input = device->bufferAddress(buffer),
                                            .output = device->bufferAddress(buffer) + 128,
                                            .count = 32,
                                            .padding = 0};
    {
        rg::RenderGraph graph(device.get());
        test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
            auto id = test::importBuffer(g, buffer, "lost_buffer");
            {
                auto pass = g.addPass("clear", QueueType::Graphics, [id](rg::PassContext& context) {
                    context.commands().fillBuffer(context.buffer(id), 0, 128, 1);
                });
                id = pass.write(id, rg::Access::TransferDst);
            }
            auto pass = g.addPass("shade", QueueType::Graphics,
                                  [pipeline, params](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(params);
                                      context.commands().dispatch(1, 1, 1);
                                  });
            id = pass.write(id, rg::Access::StorageWrite, rg::ShaderStages::Compute);
            g.exportBuffer(id, rg::ResourceState{.access = rg::Access::StorageRead,
                                                 .stages = rg::ShaderStages::Compute});
            return id;
        });
    }
    test::requireCleanValidation(*device);

    device->injectDeviceLost(rhi::InjectedFault{.description = "mock page fault",
                                                .details = {"read-invalid address 0xdead0000"}});
    const rhi::DeviceLostReport* report = device->deviceLostReport();
    REQUIRE(report != nullptr);
    CHECK((report->cause == rhi::DeviceLostCause::Injected));
    REQUIRE(report->lastCompleted.size() == 1);
    CHECK((report->lastCompleted[0].queue == QueueType::Graphics));
    CHECK(report->lastCompleted[0].name == "shade");
    CHECK(report->lastCompleted[0].frame == device->frameIndex());
    CHECK(report->inFlight.empty());
    CHECK(report->faultDescription == "mock page fault");
    const std::string text = report->format();
    CHECK(text.find("pass 'shade'") != std::string::npos);
    CHECK(text.find("read-invalid address 0xdead0000") != std::string::npos);

    const auto frame = device->beginFrame();
    REQUIRE_FALSE(frame.has_value());
    CHECK((frame.error().code == kagami::ErrorCode::DeviceLost));
    const auto created = device->createBuffer(rhi::BufferDesc{.size = 16});
    REQUIRE_FALSE(created.has_value());
    CHECK((created.error().code == kagami::ErrorCode::DeviceLost));
}

TEST_CASE("a wait that outlives the hang timeout enters device lost") {
    // A timeline value nothing will signal stands in for a hung submission that the driver never
    // reports as VK_ERROR_DEVICE_LOST (#155).
    auto device = test::createDevice(rhi::DeviceDesc{.hangTimeoutNs = 50'000'000});
    const rhi::SyncPoint never{.queue = QueueType::Graphics, .value = std::uint64_t{1} << 40U};

    const auto bounded = device->wait(never, 1'000'000);
    REQUIRE_FALSE(bounded.has_value());
    CHECK((bounded.error().code == kagami::ErrorCode::Timeout));
    CHECK(device->deviceLostReport() == nullptr);

    const auto waited = device->wait(never);
    REQUIRE_FALSE(waited.has_value());
    CHECK((waited.error().code == kagami::ErrorCode::DeviceLost));
    const rhi::DeviceLostReport* report = device->deviceLostReport();
    REQUIRE(report != nullptr);
    CHECK((report->cause == rhi::DeviceLostCause::HangTimeout));
    CHECK(report->format().find("GPU hang suspected") != std::string::npos);
    test::requireCleanValidation(*device);

    const auto frame = device->beginFrame();
    REQUIRE_FALSE(frame.has_value());
    CHECK((frame.error().code == kagami::ErrorCode::DeviceLost));
}
