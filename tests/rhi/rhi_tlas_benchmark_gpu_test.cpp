// SPDX-License-Identifier: Apache-2.0
// TLAS rebuild benchmark (RFC 0001 §4.3): full async-compute TLAS builds over 1k and 10k
// instances of one BLAS, timed with render-graph pass timestamps. The timing is reported, not
// asserted, so a slow or loaded GPU never fails CI; the build itself must stay validation-clean.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

constexpr std::uint32_t kWarmupFrames = 8;
constexpr std::uint32_t kTimedFrames = 32;

// A unit cube as 12 triangles of unindexed positions.
std::vector<float> cubePositions() {
    constexpr std::array<std::array<float, 3>, 8> kCorners{{{-0.5F, -0.5F, -0.5F},
                                                            {0.5F, -0.5F, -0.5F},
                                                            {0.5F, 0.5F, -0.5F},
                                                            {-0.5F, 0.5F, -0.5F},
                                                            {-0.5F, -0.5F, 0.5F},
                                                            {0.5F, -0.5F, 0.5F},
                                                            {0.5F, 0.5F, 0.5F},
                                                            {-0.5F, 0.5F, 0.5F}}};
    constexpr std::array<std::uint32_t, 36> kIndices{0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7,
                                                     0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
                                                     0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5};
    std::vector<float> positions;
    positions.reserve(kIndices.size() * 3);
    for (const std::uint32_t index : kIndices) {
        positions.insert(positions.end(), kCorners[index].begin(), kCorners[index].end());
    }
    return positions;
}

// Instances on a square grid with 2 m spacing, so the TLAS has realistic non-overlapping bounds.
std::vector<rhi::AccelerationStructureInstance> gridInstances(std::uint32_t count,
                                                              std::uint64_t blasAddress) {
    std::uint32_t side = 1;
    while (side * side < count) {
        ++side;
    }
    std::vector<rhi::AccelerationStructureInstance> instances;
    instances.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto column = static_cast<float>(i % side);
        const std::uint32_t rowIndex = i / side;
        const auto row = static_cast<float>(rowIndex);
        kagami::gpu::Float3x4 transform{};
        transform.rows[0] = {.x = 1.0F, .y = 0.0F, .z = 0.0F, .w = 2.0F * column};
        transform.rows[1] = {.x = 0.0F, .y = 1.0F, .z = 0.0F, .w = 0.0F};
        transform.rows[2] = {.x = 0.0F, .y = 0.0F, .z = 1.0F, .w = -2.0F * row};
        instances.push_back(
            rhi::makeInstance(transform, blasAddress, i, 0xFF, rhi::kInstanceForceOpaque));
    }
    return instances;
}

// Median GPU time of the TLAS build in milliseconds, or nothing when async compute is untimed.
std::optional<double> medianBuildMilliseconds(rhi::Device& device, std::uint32_t count) {
    const std::vector<float> positions = cubePositions();
    const auto vertices = test::value(
        device.createBuffer(rhi::BufferDesc{.size = positions.size() * sizeof(float),
                                            .usage = rhi::BufferUsage::AccelerationStructureInput,
                                            .location = rhi::MemoryLocation::Upload,
                                            .debugName = "cube_vertices"}),
        "vertices");
    test::upload(device, vertices, std::span<const float>(positions));
    const std::array triangles{
        rhi::BlasTriangles{.vertexBuffer = vertices,
                           .vertexCount = static_cast<std::uint32_t>(positions.size() / 3),
                           .triangleCount = static_cast<std::uint32_t>(positions.size() / 9)}};
    const auto blas = test::value(
        device.createBlas(rhi::BlasDesc{.geometries = triangles, .debugName = "cube_blas"}),
        "createBlas");
    const auto tlas = test::value(
        device.createTlas(rhi::TlasDesc{.maxInstances = count, .debugName = "bench_tlas"}),
        "createTlas");

    const auto instanceData = gridInstances(count, device.accelerationStructureAddress(blas));
    const auto instances =
        test::value(device.createBuffer(rhi::BufferDesc{
                        .size = instanceData.size() * sizeof(rhi::AccelerationStructureInstance),
                        .usage = rhi::BufferUsage::AccelerationStructureInput,
                        .location = rhi::MemoryLocation::Upload,
                        .debugName = "bench_instances"}),
                    "instances");
    test::upload(device, instances,
                 std::span<const rhi::AccelerationStructureInstance>(instanceData));
    const auto scratchBuffer = [&](rhi::AccelerationStructureHandle structure, const char* name) {
        return test::value(device.createBuffer(rhi::BufferDesc{
                               .size = device.accelerationStructureSizes(structure).buildScratch,
                               .usage = rhi::BufferUsage::AccelerationStructureScratch,
                               .category = rhi::MemoryCategory::AccelerationStructures,
                               .debugName = name}),
                           "scratch");
    };
    const auto blasScratch = scratchBuffer(blas, "blas_scratch");
    const auto tlasScratch = scratchBuffer(tlas, "tlas_scratch");

    rg::RenderGraph graph(&device);
    const rg::ResourceState asyncBuildRead{.access = rg::Access::AccelerationStructureBuildRead,
                                           .queue = QueueType::AsyncCompute};
    const rg::ResourceState asyncRead{.access = rg::Access::AccelerationStructureRead,
                                      .stages = rg::ShaderStages::Compute,
                                      .queue = QueueType::AsyncCompute};
    test::runFrame(device, graph, [&](rg::RenderGraph& g) {
        const auto verticesId = test::importBuffer(g, vertices, "vertices");
        auto scratchId = test::importBuffer(g, blasScratch, "blas_scratch");
        auto blasId = g.importAccelerationStructure(blas, rg::ImportDesc{.name = "blas"});
        const rhi::BlasTriangles* geometry = triangles.data();
        auto pass = g.addPass("build_blas", QueueType::AsyncCompute,
                              [blasId, scratchId, geometry](rg::PassContext& context) {
                                  context.commands().buildBlas(
                                      context.accelerationStructure(blasId), std::span(geometry, 1),
                                      rhi::BuildMode::Build, context.buffer(scratchId), 0);
                              });
        pass.read(verticesId, rg::Access::AccelerationStructureBuildInput);
        scratchId = pass.write(scratchId, rg::Access::AccelerationStructureScratch);
        blasId = pass.write(blasId, rg::Access::AccelerationStructureWrite);
        g.exportAccelerationStructure(blasId, asyncBuildRead);
        return rg::BufferId{};
    });
    test::unwrap(device.waitIdle(), "waitIdle");

    // Every frame is waited on, so imports only need to name their last queue and access.
    std::vector<double> milliseconds;
    for (std::uint32_t frame = 0; frame < kWarmupFrames + kTimedFrames; ++frame) {
        test::runFrame(device, graph, [&](rg::RenderGraph& g) {
            const auto blasId = g.importAccelerationStructure(
                blas, rg::ImportDesc{.state = asyncBuildRead, .name = "blas"});
            const auto instancesId = test::importBuffer(g, instances, "instances");
            auto scratchId = test::importBuffer(g, tlasScratch, "tlas_scratch");
            auto tlasId = g.importAccelerationStructure(
                tlas, rg::ImportDesc{.state = frame == 0 ? rg::ResourceState{} : asyncRead,
                                     .name = "tlas"});
            auto pass =
                g.addPass("build_tlas", QueueType::AsyncCompute,
                          [tlasId, instancesId, scratchId, count](rg::PassContext& context) {
                              context.commands().buildTlas(context.accelerationStructure(tlasId),
                                                           context.buffer(instancesId), 0, count,
                                                           rhi::BuildMode::Build,
                                                           context.buffer(scratchId), 0);
                          });
            pass.read(blasId, rg::Access::AccelerationStructureBuildRead);
            pass.read(instancesId, rg::Access::AccelerationStructureBuildInput);
            scratchId = pass.write(scratchId, rg::Access::AccelerationStructureScratch);
            tlasId = pass.write(tlasId, rg::Access::AccelerationStructureWrite);
            g.exportAccelerationStructure(tlasId, asyncRead);
            return rg::BufferId{};
        });
        test::unwrap(device.waitIdle(), "waitIdle");
        if (frame < kWarmupFrames) {
            continue;
        }
        // Timings published by this execute() belong to a frame kFramesInFlight earlier.
        for (const rg::PassTiming& timing : graph.passTimings()) {
            if (timing.name == "build_tlas" && timing.end > timing.begin) {
                milliseconds.push_back(static_cast<double>(timing.end - timing.begin) *
                                       device.timestampPeriod() * 1e-6);
            }
        }
    }
    test::unwrap(device.waitIdle(), "waitIdle");
    if (milliseconds.empty()) {
        return std::nullopt;
    }
    std::ranges::sort(milliseconds);
    return milliseconds[milliseconds.size() / 2];
}

} // namespace

TEST_CASE("TLAS full rebuild over 1k and 10k instances on async compute (RFC 0001 §4.3)") {
    auto device = test::createDevice();
    for (const std::uint32_t count : {1000U, 10000U}) {
        const std::optional<double> ms = medianBuildMilliseconds(*device, count);
        if (!device->queueInfo(QueueType::AsyncCompute).timed) {
            MESSAGE("async compute queue reports no timestamps; TLAS benchmark not timed");
            break;
        }
        if (!ms.has_value()) {
            FAIL_CHECK("async compute is timed but no build_tlas timing was published");
            continue;
        }
        MESSAGE("TLAS build, " << count << " instances: median " << *ms << " ms over "
                               << kTimedFrames << " frames");
    }
    test::requireCleanValidation(*device);
}
