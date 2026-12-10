// SPDX-License-Identifier: Apache-2.0
// Headless RHI rendering GPU tests: mesh-shader triangle, compute RayQuery against a
// one-triangle BLAS/TLAS (with refit), and bindless texture sampling.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

// Push-constant mirror of tests/rhi/shaders/ray_query.slang (scalar layout).
struct RayQueryParams {
    std::uint64_t output;
    std::uint32_t accelerationStructure;
    std::uint32_t gridSize;
};

} // namespace

TEST_CASE("mesh-shader triangle renders the expected pixels") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/mesh_triangle");
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto pipeline = test::value(
        device->createMeshPipeline(rhi::MeshPipelineDesc{.mesh = {spirv, "meshMain"},
                                                         .fragment = {spirv, "fragmentMain"},
                                                         .colorFormats = formats,
                                                         .debugName = "triangle"}),
        "createMeshPipeline");
    constexpr std::uint32_t kSize = 64;
    const auto pixels =
        test::hostBuffer(*device, std::uint64_t{kSize} * kSize * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::TransferDst, "triangle_pixels");

    // The render target is a graph transient, placed in the graph's memory block.
    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto target = g.createTexture(rhi::TextureDesc{.width = kSize,
                                                       .height = kSize,
                                                       .format = rhi::Format::Rgba8Unorm,
                                                       .usage = rhi::TextureUsage::ColorAttachment |
                                                                rhi::TextureUsage::TransferSrc,
                                                       .debugName = "triangle_target"});
        auto out = test::importBuffer(g, pixels, "triangle_pixels");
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
            auto pass =
                g.addPass("readback", QueueType::Graphics, [target, out](rg::PassContext& context) {
                    context.commands().copyTextureToBuffer(context.texture(target), 0,
                                                           context.buffer(out), 0);
                });
            pass.read(target, rg::Access::TransferSrc);
            out = pass.write(out, rg::Access::TransferDst);
        }
        test::exportToHost(g, out);
        return out;
    });

    const auto rgba = test::readback<std::uint8_t>(*device, pixels);
    const auto pixel = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t i = ((std::size_t{y} * kSize) + x) * 4;
        return std::array{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    };
    using Rgba = std::array<std::uint8_t, 4>;
    constexpr Rgba kRed{255, 0, 0, 255};
    constexpr Rgba kBlack{0, 0, 0, 255};
    CHECK(pixel(32, 32) == kRed);
    // Near the bottom-left corner of the base: inside only if NDC +Y points down.
    CHECK(pixel(18, 46) == kRed);
    CHECK(pixel(18, 17) == kBlack);
    CHECK(pixel(32, 4) == kBlack);
    CHECK(pixel(32, 60) == kBlack);
    CHECK(pixel(2, 32) == kBlack);

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("compute RayQuery hits a one-triangle BLAS/TLAS exactly where expected, before and "
          "after a TLAS refit") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/ray_query");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "ray_query"}),
                    "createComputePipeline");

    const std::array<float, 9> positions{-0.5F, -0.5F, 0.0F, 0.5F, -0.5F, 0.0F, 0.0F, 0.5F, 0.0F};
    const auto vertices = test::value(
        device->createBuffer(rhi::BufferDesc{.size = sizeof(positions),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "triangle_vertices"}),
        "vertices");
    test::upload(*device, vertices, std::span<const float>(positions));
    const std::array triangles{
        rhi::BlasTriangles{.vertexBuffer = vertices, .vertexCount = 3, .triangleCount = 1}};
    const auto blas = test::value(
        device->createBlas(rhi::BlasDesc{.geometries = triangles, .debugName = "triangle_blas"}),
        "createBlas");
    const auto tlas = test::value(
        device->createTlas(rhi::TlasDesc{.maxInstances = 1,
                                         .flags = rhi::AccelerationStructureFlags::AllowUpdate |
                                                  rhi::AccelerationStructureFlags::PreferFastTrace,
                                         .debugName = "triangle_tlas"}),
        "createTlas");

    kagami::gpu::Float3x4 identity{};
    identity.rows[0] = {.x = 1.0F, .y = 0.0F, .z = 0.0F, .w = 0.0F};
    identity.rows[1] = {.x = 0.0F, .y = 1.0F, .z = 0.0F, .w = 0.0F};
    identity.rows[2] = {.x = 0.0F, .y = 0.0F, .z = 1.0F, .w = 0.0F};
    std::array instance{rhi::makeInstance(identity, device->accelerationStructureAddress(blas), 0,
                                          0xFF, rhi::kInstanceForceOpaque)};
    const auto instances = test::value(
        device->createBuffer(rhi::BufferDesc{.size = sizeof(instance),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "instances"}),
        "instances");
    test::upload(*device, instances, std::span<const rhi::AccelerationStructureInstance>(instance));
    const auto scratch = [&](rhi::AccelerationStructureHandle structure, const char* name) {
        const rhi::AccelerationStructureSizes sizes = device->accelerationStructureSizes(structure);
        return test::value(device->createBuffer(rhi::BufferDesc{
                               .size = std::max(sizes.buildScratch, sizes.updateScratch),
                               .usage = rhi::BufferUsage::AccelerationStructureScratch,
                               .category = rhi::MemoryCategory::AccelerationStructures,
                               .debugName = name}),
                           "scratch");
    };
    const auto blasScratch = scratch(blas, "blas_scratch");
    const auto tlasScratch = scratch(tlas, "tlas_scratch");

    constexpr std::uint32_t kGrid = 32;
    const auto hits =
        test::hostBuffer(*device, std::uint64_t{kGrid} * kGrid * sizeof(std::uint32_t),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "hits");

    const RayQueryParams traceParams{.output = device->bufferAddress(hits),
                                     .accelerationStructure =
                                         device->accelerationStructureIndex(tlas),
                                     .gridSize = kGrid};
    // Builds (or refits) the TLAS, optionally the BLAS first, then traces the grid.
    const auto declare = [&](rg::RenderGraph& g, bool buildBlas) {
        auto tlasId = g.importAccelerationStructure(tlas, rg::ImportDesc{.name = "tlas"});
        auto tlasScratchId = test::importBuffer(g, tlasScratch, "tlas_scratch");
        const auto instancesId = test::importBuffer(g, instances, "instances");
        auto out = test::importBuffer(g, hits, "hits");
        const rhi::BuildMode tlasMode = buildBlas ? rhi::BuildMode::Build : rhi::BuildMode::Update;
        auto blasId = g.importAccelerationStructure(blas, rg::ImportDesc{.name = "blas"});
        if (buildBlas) {
            const auto verticesId = test::importBuffer(g, vertices, "vertices");
            auto blasScratchId = test::importBuffer(g, blasScratch, "blas_scratch");
            const rhi::BlasTriangles* geometry = triangles.data();
            auto pass =
                g.addPass("build_blas", QueueType::Graphics,
                          [blasId, blasScratchId, geometry](rg::PassContext& context) {
                              context.commands().buildBlas(
                                  context.accelerationStructure(blasId), std::span(geometry, 1),
                                  rhi::BuildMode::Build, context.buffer(blasScratchId), 0);
                          });
            pass.read(verticesId, rg::Access::AccelerationStructureBuildInput);
            blasScratchId = pass.write(blasScratchId, rg::Access::AccelerationStructureScratch);
            blasId = pass.write(blasId, rg::Access::AccelerationStructureWrite);
        }
        {
            auto pass = g.addPass(
                buildBlas ? "build_tlas" : "refit_tlas", QueueType::Graphics,
                [tlasId, instancesId, tlasScratchId, tlasMode](rg::PassContext& context) {
                    context.commands().buildTlas(context.accelerationStructure(tlasId),
                                                 context.buffer(instancesId), 0, 1, tlasMode,
                                                 context.buffer(tlasScratchId), 0);
                });
            pass.read(blasId, rg::Access::AccelerationStructureBuildRead);
            pass.read(instancesId, rg::Access::AccelerationStructureBuildInput);
            tlasScratchId = pass.write(tlasScratchId, rg::Access::AccelerationStructureScratch);
            tlasId = pass.write(tlasId, rg::Access::AccelerationStructureWrite);
        }
        {
            auto pass = g.addPass("trace", QueueType::Graphics,
                                  [pipeline, traceParams](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(traceParams);
                                      context.commands().dispatch(kGrid / 8, kGrid / 8, 1);
                                  });
            pass.read(tlasId, rg::Access::AccelerationStructureRead, rg::ShaderStages::Compute);
            out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        test::exportToHost(g, out);
        return out;
    };
    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, true); });

    // Compares every ray against a CPU point-in-triangle test for the instance moved by offsetX.
    const auto checkHits = [&](float offsetX) {
        const auto result = test::readback<std::uint32_t>(*device, hits);
        std::uint32_t hitCount = 0;
        std::uint32_t mismatches = 0;
        for (std::uint32_t y = 0; y < kGrid; ++y) {
            for (std::uint32_t x = 0; x < kGrid; ++x) {
                const float px = (((static_cast<float>(x) + 0.5F) / kGrid) * 2.0F) - 1.0F - offsetX;
                const float py = 1.0F - (((static_cast<float>(y) + 0.5F) / kGrid) * 2.0F);
                // Inside the triangle (-0.5,-0.5), (0.5,-0.5), (0,0.5): above the base and inside
                // both slanted edges. Rays within 1e-3 of an edge may go either way.
                const float edgeLeft = py - ((2.0F * px) + 0.5F);
                const float edgeRight = py - ((-2.0F * px) + 0.5F);
                const float base = py + 0.5F;
                const float margin =
                    std::min({std::abs(edgeLeft), std::abs(edgeRight), std::abs(base)});
                if (margin < 1e-3F) {
                    continue;
                }
                const bool inside = edgeLeft < 0.0F && edgeRight < 0.0F && base > 0.0F;
                const std::uint32_t hit = result[(std::size_t{y} * kGrid) + x];
                hitCount += hit;
                mismatches += (hit == 1) != inside ? 1U : 0U;
            }
        }
        CHECK(mismatches == 0);
        CHECK(hitCount > 64); // ~1/8 of the grid
    };
    checkHits(0.0F);

    // Refit: move the instance by +0.4 along X and update the TLAS in place.
    constexpr float kOffsetX = 0.4F;
    instance[0].transform.rows[0].w = kOffsetX;
    test::upload(*device, instances, std::span<const rhi::AccelerationStructureInstance>(instance));
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, false); });
    checkHits(kOffsetX);

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("bindless textures are sampled through per-thread indices") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/bindless_sample");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "bindless_sample"}),
                    "createComputePipeline");

    constexpr std::size_t kTextures = 3;
    constexpr std::size_t kTexelsPerTexture = 4; // 2x2
    std::array<std::uint8_t, kTextures * kTexelsPerTexture * 4> texels{};
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = static_cast<std::uint8_t>(((i * 37U) + 11U) % 256U);
    }
    const auto staging = test::hostBuffer(*device, texels.size(), rhi::MemoryLocation::Upload,
                                          rhi::BufferUsage::TransferSrc, "texel_staging");
    test::upload(*device, staging, std::span<const std::uint8_t>(texels));

    std::array<rhi::TextureHandle, kTextures> textures{};
    std::array<std::uint32_t, kTextures * kTexelsPerTexture> indices{};
    for (std::size_t t = 0; t < kTextures; ++t) {
        textures[t] =
            test::value(device->createTexture(rhi::TextureDesc{
                            .width = 2,
                            .height = 2,
                            .format = rhi::Format::Rgba8Unorm,
                            .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                            .debugName = "bindless_texture"}),
                        "createTexture");
        for (std::size_t i = 0; i < kTexelsPerTexture; ++i) {
            indices[(t * kTexelsPerTexture) + i] = device->sampledIndex(textures[t]);
        }
    }
    CHECK(indices[0] != 0);
    const auto sampler = test::value(
        device->createSampler(rhi::SamplerDesc{.magFilter = rhi::Filter::Nearest,
                                               .minFilter = rhi::Filter::Nearest,
                                               .mipFilter = rhi::Filter::Nearest,
                                               .addressU = rhi::AddressMode::ClampToEdge,
                                               .addressV = rhi::AddressMode::ClampToEdge,
                                               .addressW = rhi::AddressMode::ClampToEdge}),
        "createSampler");
    const auto indexBuffer = test::hostBuffer(*device, sizeof(indices), rhi::MemoryLocation::Upload,
                                              rhi::BufferUsage::Storage, "texture_indices");
    test::upload(*device, indexBuffer, std::span<const std::uint32_t>(indices));
    const auto output =
        test::hostBuffer(*device, indices.size() * sizeof(float) * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::Storage, "samples");

    const test::BindlessSampleParams sampleParams{
        .output = device->bufferAddress(output),
        .textureIndices = device->bufferAddress(indexBuffer),
        .samplerIndex = device->samplerIndex(sampler),
        .count = static_cast<std::uint32_t>(indices.size())};
    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = test::importBuffer(g, staging, "texel_staging");
        std::array<rg::TextureId, kTextures> ids{};
        for (std::size_t t = 0; t < kTextures; ++t) {
            ids[t] = g.importTexture(textures[t], rg::ImportDesc{.name = "bindless_texture"});
            const std::uint64_t offset = t * kTexelsPerTexture * 4;
            const rg::TextureId id = ids[t];
            auto pass = g.addPass("upload_texture", QueueType::Graphics,
                                  [stagingId, id, offset](rg::PassContext& context) {
                                      context.commands().copyBufferToTexture(
                                          context.buffer(stagingId), offset, context.texture(id));
                                  });
            pass.read(stagingId, rg::Access::TransferSrc);
            ids[t] = pass.write(ids[t], rg::Access::TransferDst);
        }
        const auto indicesId = test::importBuffer(g, indexBuffer, "texture_indices");
        auto out = test::importBuffer(g, output, "samples");
        auto pass = g.addPass("sample", QueueType::Graphics,
                              [pipeline, sampleParams](rg::PassContext& context) {
                                  context.commands().bindPipeline(pipeline);
                                  context.commands().pushConstants(sampleParams);
                                  context.commands().dispatch(1, 1, 1);
                              });
        for (const rg::TextureId id : ids) {
            pass.read(id, rg::Access::SampledRead, rg::ShaderStages::Compute);
        }
        pass.read(indicesId, rg::Access::StorageRead, rg::ShaderStages::Compute);
        out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        test::exportToHost(g, out);
        return out;
    });

    const auto samples = test::readback<float>(*device, output);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const std::size_t texture = i / kTexelsPerTexture;
        const std::size_t texel = (i % 2) + (((i / 2) % 2) * 2);
        for (std::size_t c = 0; c < 4; ++c) {
            const float expected =
                static_cast<float>(texels[(((texture * kTexelsPerTexture) + texel) * 4) + c]) /
                255.0F;
            CHECK(samples[(i * 4) + c] == doctest::Approx(expected).epsilon(1e-3));
        }
    }

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("3D textures are written through storage slots and sampled trilinearly") {
    struct VolumeParams {
        std::uint64_t output;
        std::uint32_t storage;
        std::uint32_t sampled;
        std::uint32_t samplerIndex;
        std::uint32_t size;
    };
    constexpr std::uint32_t kSize = 4;
    constexpr std::uint32_t kSamples = 8;
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/volume_texture");
    const auto fill = test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                      .compute = {spirv, "fillMain"}, .debugName = "volume_fill"}),
                                  "createComputePipeline");
    const auto sample =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "sampleMain"}, .debugName = "volume_sample"}),
                    "createComputePipeline");
    CHECK_FALSE(device
                    ->createTexture(rhi::TextureDesc{.width = kSize,
                                                     .height = kSize,
                                                     .depth = kSize,
                                                     .format = rhi::Format::Rgba16Float,
                                                     .usage = rhi::TextureUsage::ColorAttachment,
                                                     .debugName = "volume_attachment"})
                    .has_value());
    const auto volume =
        test::value(device->createTexture(rhi::TextureDesc{.width = kSize,
                                                           .height = kSize,
                                                           .depth = kSize,
                                                           .format = rhi::Format::Rgba16Float,
                                                           .usage = rhi::TextureUsage::Storage |
                                                                    rhi::TextureUsage::Sampled,
                                                           .debugName = "volume"}),
                    "createTexture");
    const auto sampler = test::value(
        device->createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                               .addressV = rhi::AddressMode::ClampToEdge,
                                               .addressW = rhi::AddressMode::ClampToEdge}),
        "createSampler");
    const auto output =
        test::hostBuffer(*device, kSamples * sizeof(float) * 4, rhi::MemoryLocation::Readback,
                         rhi::BufferUsage::Storage, "volume_samples");
    const VolumeParams params{.output = device->bufferAddress(output),
                              .storage = device->storageIndex(volume),
                              .sampled = device->sampledIndex(volume),
                              .samplerIndex = device->samplerIndex(sampler),
                              .size = kSize};
    CHECK(params.storage != 0);
    CHECK(params.sampled != 0);

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto id = g.importTexture(volume, rg::ImportDesc{.name = "volume"});
        {
            auto pass = g.addPass("fill", QueueType::Graphics, [&](rg::PassContext& context) {
                context.commands().bindPipeline(fill);
                context.commands().pushConstants(params);
                context.commands().dispatch(1, 1, 1);
            });
            id = pass.write(id, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        auto out = test::importBuffer(g, output, "volume_samples");
        auto pass = g.addPass("sample", QueueType::Graphics, [&](rg::PassContext& context) {
            context.commands().bindPipeline(sample);
            context.commands().pushConstants(params);
            context.commands().dispatch(1, 1, 1);
        });
        pass.read(id, rg::Access::SampledRead, rg::ShaderStages::Compute);
        out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        test::exportToHost(g, out);
        return out;
    });

    const auto samples = test::readback<float>(*device, output);
    for (std::uint32_t i = 0; i < kSamples; ++i) {
        CAPTURE(i);
        // Clamp-to-edge holds the last texel past its center.
        CHECK(samples[(i * 4) + 0] ==
              doctest::Approx(std::min(0.5 * i, kSize - 1.0)).epsilon(1e-3));
        CHECK(samples[(i * 4) + 1] == doctest::Approx(i % kSize).epsilon(1e-3));
        CHECK(samples[(i * 4) + 2] == doctest::Approx(kSize - 1).epsilon(1e-3));
    }

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}
