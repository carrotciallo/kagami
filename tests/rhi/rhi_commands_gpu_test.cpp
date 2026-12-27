// SPDX-License-Identifier: Apache-2.0
// Headless RHI command GPU tests for Phase 7b prerequisites (docs/geometry.md §10): indirect
// dispatch, count-limited indirect mesh draws with GPU-written arguments, mip-to-mip texture
// copies between images, and BLAS compaction.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

// Push-constant mirrors of tests/rhi/shaders/{indirect,ray_query}.slang (scalar layout).
struct RayQueryParams {
    std::uint64_t output = 0;
    std::uint64_t accelerationStructure = 0;
    std::uint32_t gridSize = 0;
    std::uint32_t padding = 0;
};
static_assert(sizeof(RayQueryParams) == 24);

struct IndirectParams {
    std::uint64_t args;
    std::uint64_t groups;
};

constexpr std::uint32_t kArgWords = 10;

} // namespace

TEST_CASE("indirect dispatch and count-limited mesh draws read GPU-written arguments") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/indirect");
    const auto compute = [&](const char* entry) {
        return test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                               .compute = {spirv, entry}, .debugName = entry}),
                           "createComputePipeline");
    };
    const auto writeArgs = compute("writeArgs");
    const auto markGroups = compute("markGroups");
    const auto mesh = test::loadSpirv("rhi/shaders/indirect_meshMain");
    const auto fragment = test::loadSpirv("rhi/shaders/indirect_fragmentMain");
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto draw = test::value(
        device->createMeshPipeline(rhi::MeshPipelineDesc{.mesh = {mesh, "meshMain"},
                                                         .fragment = {fragment, "fragmentMain"},
                                                         .colorFormats = formats,
                                                         .debugName = "indirect_columns"}),
        "createMeshPipeline");

    constexpr std::uint32_t kWidth = 64;
    constexpr std::uint32_t kHeight = 8;
    constexpr std::uint32_t kGroupSlots = 8;
    const auto args =
        test::value(device->createBuffer(rhi::BufferDesc{.size = kArgWords * sizeof(std::uint32_t),
                                                         .usage = rhi::BufferUsage::Storage |
                                                                  rhi::BufferUsage::Indirect,
                                                         .debugName = "indirect_args"}),
                    "createBuffer");
    const auto groups = test::hostBuffer(*device, kGroupSlots * sizeof(std::uint32_t),
                                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage,
                                         "indirect_groups");
    std::fill_n(device->mappedBytes(groups).begin(), kGroupSlots * sizeof(std::uint32_t),
                std::byte{0});
    const auto pixels = test::hostBuffer(*device, std::uint64_t{kWidth} * kHeight * 4,
                                         rhi::MemoryLocation::Readback,
                                         rhi::BufferUsage::TransferDst, "indirect_pixels");
    const IndirectParams params{.args = device->bufferAddress(args),
                                .groups = device->bufferAddress(groups)};

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto argsId = test::importBuffer(g, args, "indirect_args");
        auto groupsId = test::importBuffer(g, groups, "indirect_groups");
        auto out = test::importBuffer(g, pixels, "indirect_pixels");
        auto target = g.createTexture(rhi::TextureDesc{.width = kWidth,
                                                       .height = kHeight,
                                                       .format = rhi::Format::Rgba8Unorm,
                                                       .usage = rhi::TextureUsage::ColorAttachment |
                                                                rhi::TextureUsage::TransferSrc,
                                                       .debugName = "indirect_target"});
        {
            auto pass = g.addPass("write_args", QueueType::Graphics, [&](rg::PassContext& c) {
                c.commands().bindPipeline(writeArgs);
                c.commands().pushConstants(params);
                c.commands().dispatch(1, 1, 1);
            });
            argsId = pass.write(argsId, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        {
            auto pass =
                g.addPass("mark_groups", QueueType::Graphics, [&, argsId](rg::PassContext& c) {
                    c.commands().bindPipeline(markGroups);
                    c.commands().pushConstants(params);
                    c.commands().dispatchIndirect(c.buffer(argsId), 0);
                });
            pass.read(argsId, rg::Access::IndirectRead);
            groupsId = pass.write(groupsId, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        {
            auto pass = g.addPass(
                "draw_columns", QueueType::Graphics, [&, argsId, target](rg::PassContext& c) {
                    const std::array colors{rhi::ColorAttachment{
                        .texture = c.texture(target), .clearColor = {0.0F, 0.0F, 0.0F, 1.0F}}};
                    c.commands().beginRendering(rhi::RenderingDesc{.colors = colors});
                    c.commands().bindPipeline(draw);
                    // Two records are available; the GPU-written count limits it to one.
                    c.commands().drawMeshTasksIndirectCount(
                        c.buffer(argsId), 3 * sizeof(std::uint32_t), c.buffer(argsId),
                        9 * sizeof(std::uint32_t), 2);
                    c.commands().endRendering();
                });
            pass.read(argsId, rg::Access::IndirectRead);
            target = pass.write(target, rg::Access::ColorAttachmentWrite);
        }
        {
            auto pass =
                g.addPass("readback", QueueType::Graphics, [target, out](rg::PassContext& c) {
                    c.commands().copyTextureToBuffer(c.texture(target), 0, c.buffer(out), 0);
                });
            pass.read(target, rg::Access::TransferSrc);
            out = pass.write(out, rg::Access::TransferDst);
        }
        test::exportToHost(g, groupsId);
        test::exportToHost(g, out);
        return out;
    });

    const auto marked = test::readback<std::uint32_t>(*device, groups);
    CHECK(marked[0] == 1);
    CHECK(marked[1] == 2);
    CHECK(marked[2] == 3);
    CHECK(marked[3] == 0);

    const auto rgba = test::readback<std::uint8_t>(*device, pixels);
    const auto red = [&](std::uint32_t column) {
        const std::size_t x = (std::size_t{column} * kWidth / 4) + (kWidth / 8);
        const std::size_t i = ((std::size_t{kHeight / 2} * kWidth) + x) * 4;
        return rgba[i];
    };
    CHECK(red(0) == 255);
    CHECK(red(1) == 255);
    CHECK(red(2) == 0); // only draw 1 would reach columns 2 and 3
    CHECK(red(3) == 0);

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("copyTexture copies one mip level into another texture") {
    auto device = test::createDevice();
    constexpr std::uint32_t kSize = 8;
    constexpr std::uint32_t kMip1 = kSize / 2;
    constexpr std::uint64_t kMip0Bytes = std::uint64_t{kSize} * kSize * 4;
    constexpr std::uint64_t kMip1Bytes = std::uint64_t{kMip1} * kMip1 * 4;
    std::vector<std::uint8_t> texels(kMip0Bytes + kMip1Bytes);
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = static_cast<std::uint8_t>((i * 37U) + 11U);
    }
    const auto staging = test::hostBuffer(*device, texels.size(), rhi::MemoryLocation::Upload,
                                          rhi::BufferUsage::TransferSrc, "copy_staging");
    test::upload(*device, staging, std::span<const std::uint8_t>(texels));
    const auto result = test::hostBuffer(*device, kMip1Bytes, rhi::MemoryLocation::Readback,
                                         rhi::BufferUsage::TransferDst, "copy_result");

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = test::importBuffer(g, staging, "copy_staging");
        auto out = test::importBuffer(g, result, "copy_result");
        using U = rhi::TextureUsage;
        auto source =
            g.createTexture(rhi::TextureDesc{.width = kSize,
                                             .height = kSize,
                                             .mipLevels = 2,
                                             .format = rhi::Format::Rgba8Unorm,
                                             .usage = U::Sampled | U::TransferSrc | U::TransferDst,
                                             .debugName = "copy_source"});
        auto target =
            g.createTexture(rhi::TextureDesc{.width = kMip1,
                                             .height = kMip1,
                                             .format = rhi::Format::Rgba8Unorm,
                                             .usage = U::Sampled | U::TransferSrc | U::TransferDst,
                                             .debugName = "copy_target"});
        {
            auto pass =
                g.addPass("upload", QueueType::Graphics, [stagingId, source](rg::PassContext& c) {
                    c.commands().copyBufferToTexture(c.buffer(stagingId), 0, c.texture(source), 0);
                    c.commands().copyBufferToTexture(c.buffer(stagingId), kMip0Bytes,
                                                     c.texture(source), 1);
                });
            pass.read(stagingId, rg::Access::TransferSrc);
            source = pass.write(source, rg::Access::TransferDst);
        }
        {
            auto pass =
                g.addPass("copy", QueueType::Graphics, [source, target](rg::PassContext& c) {
                    c.commands().copyTexture(c.texture(source), 1, c.texture(target), 0);
                });
            pass.read(source, rg::Access::TransferSrc);
            target = pass.write(target, rg::Access::TransferDst);
        }
        {
            auto pass =
                g.addPass("readback", QueueType::Graphics, [target, out](rg::PassContext& c) {
                    c.commands().copyTextureToBuffer(c.texture(target), 0, c.buffer(out), 0);
                });
            pass.read(target, rg::Access::TransferSrc);
            out = pass.write(out, rg::Access::TransferDst);
        }
        test::exportToHost(g, out);
        return out;
    });

    const auto copied = test::readback<std::uint8_t>(*device, result);
    const auto expected = std::span<const std::uint8_t>(texels).subspan(kMip0Bytes, kMip1Bytes);
    CHECK(std::ranges::equal(copied, expected));

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("copyBufferToTextureRegion writes its rectangle and keeps the other texels") {
    auto device = test::createDevice();
    constexpr std::uint32_t kSize = 8;
    constexpr std::uint32_t kX = 3;
    constexpr std::uint32_t kY = 2;
    constexpr std::uint32_t kWidth = 4;
    constexpr std::uint32_t kHeight = 5;
    constexpr std::size_t kPageTexels = std::size_t{kSize} * kSize;
    // The whole texture, then the rectangle.
    std::vector<std::uint32_t> texels(kPageTexels + (std::size_t{kWidth} * kHeight));
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = static_cast<std::uint32_t>(i) * 0x01030507U;
    }
    const auto staging = test::hostBuffer(*device, texels.size() * 4, rhi::MemoryLocation::Upload,
                                          rhi::BufferUsage::TransferSrc, "region_staging");
    test::upload(*device, staging, std::span<const std::uint32_t>(texels));
    const auto result = test::hostBuffer(*device, kPageTexels * 4, rhi::MemoryLocation::Readback,
                                         rhi::BufferUsage::TransferDst, "region_result");

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = test::importBuffer(g, staging, "region_staging");
        auto out = test::importBuffer(g, result, "region_result");
        using U = rhi::TextureUsage;
        auto texture =
            g.createTexture(rhi::TextureDesc{.width = kSize,
                                             .height = kSize,
                                             .format = rhi::Format::Rgba8Unorm,
                                             .usage = U::Sampled | U::TransferSrc | U::TransferDst,
                                             .debugName = "region_texture"});
        for (const bool region : {false, true}) {
            auto pass = g.addPass(region ? "region" : "whole", QueueType::Graphics,
                                  [stagingId, texture, region](rg::PassContext& c) {
                                      if (region) {
                                          c.commands().copyBufferToTextureRegion(
                                              c.buffer(stagingId), kPageTexels * 4,
                                              c.texture(texture), 0, kX, kY, kWidth, kHeight);
                                      } else {
                                          c.commands().copyBufferToTexture(c.buffer(stagingId), 0,
                                                                           c.texture(texture));
                                      }
                                  });
            pass.read(stagingId, rg::Access::TransferSrc);
            texture = pass.write(texture, rg::Access::TransferDst);
        }
        auto pass = g.addPass("readback", QueueType::Graphics, [texture, out](rg::PassContext& c) {
            c.commands().copyTextureToBuffer(c.texture(texture), 0, c.buffer(out), 0);
        });
        pass.read(texture, rg::Access::TransferSrc);
        out = pass.write(out, rg::Access::TransferDst);
        test::exportToHost(g, out);
        return out;
    });

    std::vector<std::uint32_t> expected(texels.begin(), texels.begin() + kPageTexels);
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            expected[(std::size_t{kY + y} * kSize) + kX + x] =
                texels[kPageTexels + (std::size_t{y} * kWidth) + x];
        }
    }
    CHECK(std::ranges::equal(test::readback<std::uint32_t>(*device, result), expected));

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("a compacted BLAS traces exactly like its source") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/ray_query");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "ray_query"}),
                    "createComputePipeline");

    // A 16 x 16 grid of quads over [-0.8, 0.8]^2 at z = 0, every third quad left out, so the
    // hit pattern has structure a broken copy would not reproduce.
    constexpr std::uint32_t kQuads = 16;
    std::vector<float> positions;
    for (std::uint32_t y = 0; y < kQuads; ++y) {
        for (std::uint32_t x = 0; x < kQuads; ++x) {
            if ((x + (y * kQuads)) % 3 == 0) {
                continue;
            }
            const float x0 = -0.8F + (0.1F * static_cast<float>(x));
            const float y0 = -0.8F + (0.1F * static_cast<float>(y));
            const float x1 = x0 + 0.1F;
            const float y1 = y0 + 0.1F;
            positions.insert(positions.end(), {x0, y0, 0.0F, x1, y0, 0.0F, x0, y1, 0.0F, x1, y0,
                                               0.0F, x1, y1, 0.0F, x0, y1, 0.0F});
        }
    }
    const auto vertexCount = static_cast<std::uint32_t>(positions.size() / 3);
    const auto vertices = test::value(
        device->createBuffer(rhi::BufferDesc{.size = positions.size() * sizeof(float),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "grid_vertices"}),
        "vertices");
    test::upload(*device, vertices, std::span<const float>(positions));
    const std::array triangles{rhi::BlasTriangles{
        .vertexBuffer = vertices, .vertexCount = vertexCount, .triangleCount = vertexCount / 3}};
    using F = rhi::AccelerationStructureFlags;
    const auto blas = test::value(
        device->createBlas(rhi::BlasDesc{.geometries = triangles,
                                         .flags = F::PreferFastTrace | F::AllowCompaction,
                                         .debugName = "grid_blas"}),
        "createBlas");
    const auto tlas =
        test::value(device->createTlas(rhi::TlasDesc{.maxInstances = 1, .debugName = "grid_tlas"}),
                    "createTlas");
    const auto scratchFor = [&](rhi::AccelerationStructureHandle structure, const char* name) {
        return test::value(device->createBuffer(rhi::BufferDesc{
                               .size = device->accelerationStructureSizes(structure).buildScratch,
                               .usage = rhi::BufferUsage::AccelerationStructureScratch,
                               .category = rhi::MemoryCategory::AccelerationStructures,
                               .debugName = name}),
                           "scratch");
    };
    const auto blasScratch = scratchFor(blas, "blas_scratch");
    const auto tlasScratch = scratchFor(tlas, "tlas_scratch");
    const auto instances = test::value(
        device->createBuffer(rhi::BufferDesc{.size = sizeof(rhi::AccelerationStructureInstance),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "instances"}),
        "instances");
    kagami::gpu::Float3x4 identity{};
    identity.rows[0] = {.x = 1.0F, .y = 0.0F, .z = 0.0F, .w = 0.0F};
    identity.rows[1] = {.x = 0.0F, .y = 1.0F, .z = 0.0F, .w = 0.0F};
    identity.rows[2] = {.x = 0.0F, .y = 0.0F, .z = 1.0F, .w = 0.0F};
    const auto useBlas = [&](rhi::AccelerationStructureHandle structure) {
        const std::array instance{rhi::makeInstance(identity,
                                                    device->accelerationStructureAddress(structure),
                                                    0, 0xFF, rhi::kInstanceForceOpaque)};
        test::upload(*device, instances,
                     std::span<const rhi::AccelerationStructureInstance>(instance));
    };

    constexpr std::uint32_t kGrid = 64;
    const auto hits =
        test::hostBuffer(*device, std::uint64_t{kGrid} * kGrid * sizeof(std::uint32_t),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "hits");
    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    const RayQueryParams traceParams{.output = device->bufferAddress(hits),
                                     .accelerationStructure =
                                         device->accelerationStructureAddress(tlas),
                                     .gridSize = kGrid};
    // `prepare` adds the passes that produce `traced`; then the TLAS is built over it and traced.
    const auto declare = [&](rg::RenderGraph& g, rhi::AccelerationStructureHandle traced,
                             const auto& prepare) {
        auto tracedId = g.importAccelerationStructure(traced, rg::ImportDesc{.name = "traced"});
        tracedId = prepare(g, tracedId);
        auto tlasId = g.importAccelerationStructure(tlas, rg::ImportDesc{.name = "tlas"});
        auto tlasScratchId = test::importBuffer(g, tlasScratch, "tlas_scratch");
        const auto instancesId = test::importBuffer(g, instances, "instances");
        auto out = test::importBuffer(g, hits, "hits");
        {
            auto pass = g.addPass("build_tlas", QueueType::Graphics,
                                  [tlasId, instancesId, tlasScratchId](rg::PassContext& c) {
                                      c.commands().buildTlas(
                                          c.accelerationStructure(tlasId), c.buffer(instancesId), 0,
                                          1, rhi::BuildMode::Build, c.buffer(tlasScratchId), 0);
                                  });
            pass.read(tracedId, rg::Access::AccelerationStructureBuildRead);
            pass.read(instancesId, rg::Access::AccelerationStructureBuildInput);
            tlasScratchId = pass.write(tlasScratchId, rg::Access::AccelerationStructureScratch);
            tlasId = pass.write(tlasId, rg::Access::AccelerationStructureWrite);
        }
        {
            auto pass = g.addPass("trace", QueueType::Graphics, [&](rg::PassContext& c) {
                c.commands().bindPipeline(pipeline);
                c.commands().pushConstants(traceParams);
                c.commands().dispatch(kGrid / 8, kGrid / 8, 1);
            });
            pass.read(tlasId, rg::Access::AccelerationStructureRead, rg::ShaderStages::Compute);
            out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        test::exportToHost(g, out);
        return out;
    };

    // Frame 1: build the source, record its compacted size, trace it.
    rg::RenderGraph graph(device.get());
    useBlas(blas);
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        return declare(g, blas, [&](rg::RenderGraph& gg, rg::AccelerationStructureId id) {
            const auto verticesId = test::importBuffer(gg, vertices, "vertices");
            auto scratchId = test::importBuffer(gg, blasScratch, "blas_scratch");
            {
                auto pass = gg.addPass(
                    "build_blas", QueueType::Graphics, [&, id, scratchId](rg::PassContext& c) {
                        c.commands().buildBlas(c.accelerationStructure(id), triangles,
                                               rhi::BuildMode::Build, c.buffer(scratchId), 0);
                    });
                pass.read(verticesId, rg::Access::AccelerationStructureBuildInput);
                scratchId = pass.write(scratchId, rg::Access::AccelerationStructureScratch);
                id = pass.write(id, rg::Access::AccelerationStructureWrite);
            }
            auto pass =
                gg.addPass("write_compacted_size", QueueType::Graphics, [id](rg::PassContext& c) {
                    c.commands().writeCompactedSize(c.accelerationStructure(id));
                });
            pass.read(id, rg::Access::AccelerationStructureBuildRead);
            pass.sideEffect(); // the query result is read on the host, not by a later pass
            return id;
        });
    });
    const auto source = test::readback<std::uint32_t>(*device, hits);

    // 0 when the query result is not available.
    const std::uint64_t size = device->compactedSize(blas).value_or(0);
    const std::uint64_t storage = device->accelerationStructureSizes(blas).storage;
    MESSAGE("BLAS storage " << storage << " B, compacted " << size << " B");
    REQUIRE(size > 0);
    CHECK(size <= storage);

    // Frame 2: compact into a new BLAS and trace that instead.
    const auto compacted =
        test::value(device->createCompactedBlas(blas, size, "grid_blas_compacted"), "compacted");
    useBlas(compacted);
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        return declare(g, compacted, [&](rg::RenderGraph& gg, rg::AccelerationStructureId id) {
            const auto sourceId =
                gg.importAccelerationStructure(blas, rg::ImportDesc{.name = "blas"});
            auto pass =
                gg.addPass("compact_blas", QueueType::Graphics, [sourceId, id](rg::PassContext& c) {
                    c.commands().compactBlas(c.accelerationStructure(sourceId),
                                             c.accelerationStructure(id));
                });
            pass.read(sourceId, rg::Access::AccelerationStructureBuildRead);
            return pass.write(id, rg::Access::AccelerationStructureWrite);
        });
    });
    const auto result = test::readback<std::uint32_t>(*device, hits);
    const auto hitCount = std::ranges::count(source, 1U);
    CHECK(hitCount > (kGrid * kGrid) / 4);
    CHECK(hitCount < kGrid * kGrid);
    CHECK(std::ranges::equal(result, source));

    device->destroyAccelerationStructure(blas);
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}
