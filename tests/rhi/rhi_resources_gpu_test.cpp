// SPDX-License-Identifier: Apache-2.0
// Headless RHI resource & pipeline GPU tests: asynchronous pipeline creation with pipeline-cache
// persistence, memory budgets, deferred retirement and memory blocks.

#include "gpu_test_support.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

void waitReady(rhi::Device& device, rhi::PipelineHandle pipeline) {
    test::unwrap(device.waitPipeline(pipeline), "waitPipeline");
    REQUIRE((device.pipelineStatus(pipeline) == rhi::PipelineStatus::Ready));
}

} // namespace

TEST_CASE("async pipeline creation on the job system, persisted through the pipeline cache") {
    auto jobs = kagami::JobSystem::create(kagami::JobSystemDesc{.workerCount = 2});
    REQUIRE(jobs.has_value());
    const std::filesystem::path cachePath =
        std::filesystem::temp_directory_path() /
        ("kagami-rhi-pipeline-cache-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string cacheString = cachePath.string();
    {
        auto device = test::createDevice(
            rhi::DeviceDesc{.jobs = jobs->get(), .pipelineCachePath = cacheString});
        const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
        const auto pipeline =
            test::value(device->createComputePipelineAsync(rhi::ComputePipelineDesc{
                            .compute = {spirv, "computeMain"}, .debugName = "async_checksum"}),
                        "createComputePipelineAsync");
        waitReady(*device, pipeline);

        constexpr std::uint32_t kCount = 64;
        std::array<std::uint32_t, kCount> data{};
        for (std::uint32_t i = 0; i < kCount; ++i) {
            data[i] = i;
        }
        const auto input = test::hostBuffer(*device, sizeof(data), rhi::MemoryLocation::Upload,
                                            rhi::BufferUsage::Storage);
        test::upload(*device, input, std::span<const std::uint32_t>(data));
        const auto output = test::hostBuffer(*device, sizeof(data), rhi::MemoryLocation::Readback,
                                             rhi::BufferUsage::Storage);
        const test::BufferChecksumParams params{.input = device->bufferAddress(input),
                                                .output = device->bufferAddress(output),
                                                .count = kCount,
                                                .padding = 0};
        {
            rg::RenderGraph graph(device.get());
            test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
                const auto inputId = test::importBuffer(g, input, "input");
                auto out = test::importBuffer(g, output, "output");
                auto pass = g.addPass("async_checksum", QueueType::AsyncCompute,
                                      [pipeline, params](rg::PassContext& context) {
                                          context.commands().bindPipeline(pipeline);
                                          context.commands().pushConstants(params);
                                          context.commands().dispatch(1, 1, 1);
                                      });
                pass.read(inputId, rg::Access::StorageRead, rg::ShaderStages::Compute);
                out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
                test::exportToHost(g, out, QueueType::AsyncCompute);
                return out;
            });
        }
        const auto result = test::readback<std::uint32_t>(*device, output);
        CHECK(result[0] == 1U);
        CHECK(result[kCount - 1] == ((kCount - 1) * 3U) + 1U);
        CHECK(device->pipelineCacheStats().built == 1);
        CHECK(device->pipelineCacheStats().hits == 0);
        test::unwrap(device->savePipelineCache(), "savePipelineCache");
        device->destroyPipeline(pipeline);
        test::unwrap(device->waitIdle(), "waitIdle");
        test::requireCleanValidation(*device);
    }
    std::error_code error;
    const std::uintmax_t cacheSize = std::filesystem::file_size(cachePath, error);
    REQUIRE_FALSE(error);
    CHECK(cacheSize > 0);
    {
        // A second device starts from the saved cache; async mesh pipelines build from it.
        auto device = test::createDevice(
            rhi::DeviceDesc{.jobs = jobs->get(), .pipelineCachePath = cacheString});
        const auto compute = test::loadSpirv("rhi/shaders/buffer_checksum");
        const auto mesh = test::loadSpirv("rhi/shaders/mesh_triangle_meshMain");
        const auto fragment = test::loadSpirv("rhi/shaders/mesh_triangle_fragmentMain");
        const std::array formats{rhi::Format::Rgba8Unorm};
        const auto computePipeline =
            test::value(device->createComputePipelineAsync(rhi::ComputePipelineDesc{
                            .compute = {compute, "computeMain"}, .debugName = "cached_checksum"}),
                        "createComputePipelineAsync");
        const auto meshPipeline = test::value(device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
                                                  .mesh = {mesh, "meshMain"},
                                                  .fragment = {fragment, "fragmentMain"},
                                                  .colorFormats = formats,
                                                  .debugName = "cached_triangle"}),
                                              "createMeshPipelineAsync");
        // Rejected before reaching the driver, so the job fails without a validation message.
        const auto empty = test::value(device->createComputePipelineAsync(rhi::ComputePipelineDesc{
                                           .compute = {{}, "computeMain"}, .debugName = "empty"}),
                                       "createComputePipelineAsync");
        waitReady(*device, computePipeline);
        waitReady(*device, meshPipeline);
        const auto failed = device->waitPipeline(empty);
        REQUIRE_FALSE(failed.has_value());
        CHECK((failed.error().code == kagami::ErrorCode::InvalidArgument));
        CHECK(failed.error().message.contains("pipeline 'empty'"));
        CHECK((device->pipelineStatus(empty) == rhi::PipelineStatus::Failed));
        test::unwrap(device->beginFrame(), "beginFrame"); // reaps the finished build jobs
        device->destroyPipeline(computePipeline);
        device->destroyPipeline(meshPipeline);
        device->destroyPipeline(empty);
        test::unwrap(device->waitIdle(), "waitIdle");
        test::requireCleanValidation(*device);
    }
    std::filesystem::remove(cachePath, error);
}

TEST_CASE("memory budgets refuse over-budget allocations and retirement refunds them") {
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets[static_cast<std::size_t>(rhi::MemoryCategory::Staging)] = std::uint64_t{1} << 20U;
    auto device = test::createDevice(rhi::DeviceDesc{.memoryBudgets = budgets});
    const auto staging = [&] {
        return device->memoryStats()
            .categories[static_cast<std::size_t>(rhi::MemoryCategory::Staging)];
    };
    const auto stagingUsed = [&] { return staging().used; };
    const std::uint64_t baseline = stagingUsed();

    const auto tooBig =
        device->createBuffer(rhi::BufferDesc{.size = std::uint64_t{2} << 20U,
                                             .usage = rhi::BufferUsage::TransferSrc,
                                             .location = rhi::MemoryLocation::Upload,
                                             .category = rhi::MemoryCategory::Staging});
    REQUIRE_FALSE(tooBig.has_value());
    CHECK((tooBig.error().code == kagami::ErrorCode::OutOfMemory));

    constexpr std::uint64_t kSize = std::uint64_t{256} << 10U;
    const auto buffer = test::hostBuffer(*device, kSize, rhi::MemoryLocation::Upload,
                                         rhi::BufferUsage::TransferDst);
    CHECK(stagingUsed() >= baseline + kSize);

    // Destroy the buffer while a submission that writes it may still be in flight: it must
    // stay allocated (and charged) until a later beginFrame() observes that submission done.
    test::unwrap(device->beginFrame(), "beginFrame");
    auto list = test::value(device->beginCommandList(QueueType::Graphics), "list");
    list.fillBuffer(buffer, 0, kSize, 0xA5A5A5A5U);
    const auto submitted =
        test::value(device->submit(rhi::SubmitDesc{.queue = QueueType::Graphics,
                                                   .commandLists = std::span(&list, 1)}),
                    "submit");
    device->destroyBuffer(buffer);
    CHECK(stagingUsed() >= baseline + kSize); // retired, not yet destroyed
    CHECK(staging().retiring == stagingUsed() - baseline);
    test::unwrap(device->wait(submitted), "wait");
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        test::unwrap(device->beginFrame(), "beginFrame");
    }
    CHECK(stagingUsed() == baseline);
    CHECK(staging().retiring == 0);
    const rhi::MemoryStats stats = device->memoryStats();
    CHECK(stats.deviceLocalBudget > 0);
    test::requireCleanValidation(*device);
}

TEST_CASE("memory blocks are charged to their category and refunded after retirement") {
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)] = std::uint64_t{1}
                                                                               << 20U;
    auto device = test::createDevice(rhi::DeviceDesc{.memoryBudgets = budgets});
    const auto transientUsed = [&] {
        return device->memoryStats()
            .categories[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)]
            .used;
    };
    const std::uint64_t baseline = transientUsed();
    const auto requirements = test::value(device->memoryRequirements(rhi::BufferDesc{
                                              .size = 4096,
                                              .usage = rhi::BufferUsage::Storage,
                                              .category = rhi::MemoryCategory::TransientTargets}),
                                          "memoryRequirements");

    const auto tooBig = device->createMemoryBlock(rhi::MemoryBlockDesc{
        .size = std::uint64_t{2} << 20U, .memoryTypeBits = requirements.memoryTypeBits});
    REQUIRE_FALSE(tooBig.has_value());
    CHECK((tooBig.error().code == kagami::ErrorCode::OutOfMemory));
    CHECK(transientUsed() == baseline);

    constexpr std::uint64_t kSize = std::uint64_t{256} << 10U;
    const auto block =
        test::value(device->createMemoryBlock(rhi::MemoryBlockDesc{
                        .size = kSize, .memoryTypeBits = requirements.memoryTypeBits}),
                    "createMemoryBlock");
    CHECK(transientUsed() >= baseline + kSize);
    device->destroyMemoryBlock(block);
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        test::unwrap(device->beginFrame(), "beginFrame");
    }
    CHECK(transientUsed() == baseline);
    test::requireCleanValidation(*device);
}
