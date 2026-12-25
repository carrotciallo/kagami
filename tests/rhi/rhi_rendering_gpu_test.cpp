// SPDX-License-Identifier: Apache-2.0
// Headless RHI rendering GPU tests: mesh-shader triangle, compute RayQuery against a
// batched BLAS/TLAS builds and refits, and bindless texture sampling.

#include "environment.hpp"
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
#include <string_view>
#include <vector>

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

namespace {

void checkTriangle(std::string_view meshModule, std::string_view fragmentModule) {
    auto device = test::createDevice();
    const auto meshSpirv = test::loadSpirv(meshModule);
    const auto fragmentSpirv = test::loadSpirv(fragmentModule);
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto pipeline = test::value(device->createMeshPipeline(rhi::MeshPipelineDesc{
                                          .mesh = {meshSpirv, "meshMain"},
                                          .fragment = {fragmentSpirv, "fragmentMain"},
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

} // namespace

TEST_CASE("mesh-shader triangle renders the expected pixels") {
    checkTriangle("rhi/shaders/mesh_triangle", "rhi/shaders/mesh_triangle");
}

// Issue #231: which property of the mesh stage crashes Intel's Windows compiler. "loose" is
// Slang's output (Position is a standalone array); "block" differs only in Position.
TEST_CASE("diag231 mesh loose varying") {
    checkTriangle("rhi/shaders/mesh_triangle_meshMain", "rhi/shaders/mesh_triangle_fragmentMain");
}
TEST_CASE("diag231 mesh block varying") {
    checkTriangle("rhi/shaders/mesh_triangle_block", "rhi/shaders/mesh_triangle_fragmentMain");
}
TEST_CASE("diag231 mesh loose plain") {
    checkTriangle("rhi/shaders/mesh_triangle_plain_meshMain",
                  "rhi/shaders/mesh_triangle_plain_fragmentMain");
}
TEST_CASE("diag231 mesh block plain") {
    checkTriangle("rhi/shaders/mesh_triangle_plain_block",
                  "rhi/shaders/mesh_triangle_plain_fragmentMain");
}

TEST_CASE("compute RayQuery hits two batched BLASes before and after refits") {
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
    const auto makeBlas = [&](const char* name) {
        return test::value(
            device->createBlas(rhi::BlasDesc{.geometries = triangles,
                                             .flags = rhi::AccelerationStructureFlags::AllowUpdate,
                                             .debugName = name}),
            "createBlas");
    };
    const std::array blasHandles{makeBlas("left_blas"), makeBlas("right_blas")};
    const auto tlas = test::value(
        device->createTlas(rhi::TlasDesc{.maxInstances = 2,
                                         .flags = rhi::AccelerationStructureFlags::AllowUpdate |
                                                  rhi::AccelerationStructureFlags::PreferFastTrace,
                                         .debugName = "triangle_tlas"}),
        "createTlas");

    constexpr float kHorizontalOffset = 0.4F;
    kagami::gpu::Float3x4 transform{};
    transform.rows[0] = {.x = 1.0F, .y = 0.0F, .z = 0.0F, .w = -kHorizontalOffset};
    transform.rows[1] = {.x = 0.0F, .y = 1.0F, .z = 0.0F, .w = 0.0F};
    transform.rows[2] = {.x = 0.0F, .y = 0.0F, .z = 1.0F, .w = 0.0F};
    const auto left =
        rhi::makeInstance(transform, device->accelerationStructureAddress(blasHandles[0]), 0, 0xFF,
                          rhi::kInstanceForceOpaque);
    transform.rows[0].w = kHorizontalOffset;
    std::array instance{
        left, rhi::makeInstance(transform, device->accelerationStructureAddress(blasHandles[1]), 1,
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
    const auto alignment = device->accelerationStructureScratchAlignment();
    const auto blasSizes = device->accelerationStructureSizes(blasHandles[0]);
    const auto blasBytes = std::max(blasSizes.buildScratch, blasSizes.updateScratch);
    const auto secondScratchOffset = ((blasBytes + alignment - 1) / alignment) * alignment;
    const auto blasScratch =
        test::value(device->createBuffer(
                        rhi::BufferDesc{.size = secondScratchOffset + blasBytes,
                                        .usage = rhi::BufferUsage::AccelerationStructureScratch,
                                        .category = rhi::MemoryCategory::AccelerationStructures,
                                        .debugName = "blas_scratch"}),
                    "batch scratch");
    const auto tlasScratch = scratch(tlas, "tlas_scratch");

    constexpr std::uint32_t kGrid = 32;
    const auto hits =
        test::hostBuffer(*device, std::uint64_t{kGrid} * kGrid * sizeof(std::uint32_t),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "hits");

    const RayQueryParams traceParams{.output = device->bufferAddress(hits),
                                     .accelerationStructure =
                                         device->accelerationStructureIndex(tlas),
                                     .gridSize = kGrid};
    // Both BLASes are built/refitted in one pass, then consumed by a separate TLAS pass.
    const auto declare = [&](rg::RenderGraph& g, bool initialBuild) {
        auto tlasId = g.importAccelerationStructure(tlas, rg::ImportDesc{.name = "tlas"});
        auto tlasScratchId = test::importBuffer(g, tlasScratch, "tlas_scratch");
        const auto instancesId = test::importBuffer(g, instances, "instances");
        auto out = test::importBuffer(g, hits, "hits");
        const auto mode = initialBuild ? rhi::BuildMode::Build : rhi::BuildMode::Update;
        std::array blasIds{
            g.importAccelerationStructure(blasHandles[0], rg::ImportDesc{.name = "left_blas"}),
            g.importAccelerationStructure(blasHandles[1], rg::ImportDesc{.name = "right_blas"})};
        const auto verticesId = test::importBuffer(g, vertices, "vertices");
        auto blasScratchId = test::importBuffer(g, blasScratch, "blas_scratch");
        {
            const rhi::BlasTriangles* geometry = triangles.data();
            auto pass = g.addPass(
                "batch_blas", QueueType::Graphics,
                [blasIds, blasScratchId, geometry, mode, secondScratchOffset](rg::PassContext& c) {
                    const std::array builds{
                        rhi::BlasBuild{.blas = c.accelerationStructure(blasIds[0]),
                                       .geometries = std::span(geometry, 1),
                                       .mode = mode},
                        rhi::BlasBuild{.blas = c.accelerationStructure(blasIds[1]),
                                       .geometries = std::span(geometry, 1),
                                       .mode = mode,
                                       .scratchOffset = secondScratchOffset}};
                    c.commands().buildBlas(builds, c.buffer(blasScratchId));
                });
            pass.read(verticesId, rg::Access::AccelerationStructureBuildInput);
            blasScratchId = pass.write(blasScratchId, rg::Access::AccelerationStructureScratch);
            for (auto& id : blasIds) {
                id = pass.write(id, rg::Access::AccelerationStructureWrite);
            }
        }
        {
            auto pass =
                g.addPass(initialBuild ? "build_tlas" : "refit_tlas", QueueType::Graphics,
                          [tlasId, instancesId, tlasScratchId, mode](rg::PassContext& context) {
                              context.commands().buildTlas(context.accelerationStructure(tlasId),
                                                           context.buffer(instancesId), 0, 2, mode,
                                                           context.buffer(tlasScratchId), 0);
                          });
            for (const auto id : blasIds) {
                pass.read(id, rg::Access::AccelerationStructureBuildRead);
            }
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
    // Issue #231: the shader writes 0 or 1 to every word, so a word that still holds the fill
    // was read back stale, while a 0 is a real miss.
    constexpr std::uint32_t kStale = 0x7F7F7F7FU;
    const auto fillStale = [&] {
        test::upload(*device, hits,
                     std::span<const std::uint32_t>(
                         std::vector<std::uint32_t>(std::size_t{kGrid} * kGrid, kStale)));
    };
    rg::RenderGraph graph(device.get());
    MESSAGE("diag231 KAGAMI_DIAG_SHADER_WRITE='"
            << test::environmentValue("KAGAMI_DIAG_SHADER_WRITE") << "'");
    fillStale();
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, true); });

    // Compares every ray against a CPU point-in-triangle test for both translated instances.
    const auto checkHits = [&](float offsetX) {
        const auto result = test::readback<std::uint32_t>(*device, hits);
        MESSAGE("diag231 words: hit "
                << std::ranges::count(result, 1U) << ", miss " << std::ranges::count(result, 0U)
                << ", stale " << std::ranges::count(result, kStale) << ", total " << result.size());
        std::uint32_t hitCount = 0;
        std::uint32_t mismatches = 0;
        for (std::uint32_t y = 0; y < kGrid; ++y) {
            for (std::uint32_t x = 0; x < kGrid; ++x) {
                const float px = (((static_cast<float>(x) + 0.5F) / kGrid) * 2.0F) - 1.0F - offsetX;
                const float py = 1.0F - (((static_cast<float>(y) + 0.5F) / kGrid) * 2.0F);
                // Positive margin means inside the triangle. Ignore edge ties only where
                // neither of the two triangles strictly covers the ray.
                const auto triangleMargin = [py](float triangleX) {
                    return std::min({(2.0F * triangleX) + 0.5F - py,
                                     (-2.0F * triangleX) + 0.5F - py, py + 0.5F});
                };
                const float margin = std::max(triangleMargin(px + kHorizontalOffset),
                                              triangleMargin(px - kHorizontalOffset));
                if (std::abs(margin) < 1e-3F) {
                    continue;
                }
                const bool inside = margin > 0.0F;
                const std::uint32_t hit = result[(std::size_t{y} * kGrid) + x];
                hitCount += hit == 1 ? 1U : 0U;
                mismatches += (hit == 1) != inside ? 1U : 0U;
            }
        }
        CHECK(mismatches == 0);
        CHECK(hitCount > 128);
    };
    checkHits(0.0F);

    // Change vertex data for the BLAS refits as well as both TLAS transforms.
    constexpr float kVertexOffset = 0.1F;
    constexpr float kInstanceOffset = 0.05F;
    auto movedPositions = positions;
    for (std::size_t i = 0; i < movedPositions.size(); i += 3) {
        movedPositions[i] += kVertexOffset;
    }
    test::upload(*device, vertices, std::span<const float>(movedPositions));
    for (auto& item : instance) {
        item.transform.rows[0].w += kInstanceOffset;
    }
    test::upload(*device, instances, std::span<const rhi::AccelerationStructureInstance>(instance));
    fillStale();
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, false); });
    checkHits(kVertexOffset + kInstanceOffset);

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
