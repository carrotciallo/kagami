// SPDX-License-Identifier: Apache-2.0
// Headless GPU tests for the Phase 2 exit criteria (docs/roadmap.md): mesh-shader triangle,
// compute RayQuery against a one-triangle BLAS/TLAS, bindless texture sampling, buffer upload
// on the logical transfer queue, device-lost fault injection, async pipelines with a pipeline
// cache, memory budgets and deferred retirement. Every case ends with zero validation messages.
//
// All synchronization comes from the render graph (Charter §8.1); the tests that record raw
// command lists (abandoned lists, deferred retirement) need no barriers.

#include "gpu_test_support.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::PipelineStage;
using rhi::QueueType;

namespace {

template <typename T>
T value(kagami::Result<T> result, std::string_view what) {
    test::unwrap(result, what);
    return *result;
}

/// Opens a frame, declares it through `declare` (which returns the buffer it exports for the
/// host), executes the graph and waits until that buffer is readable.
template <typename Declare>
void runFrame(rhi::Device& device, rg::RenderGraph& graph, Declare&& declare) {
    test::unwrap(device.beginFrame(), "beginFrame");
    graph.reset();
    const rg::BufferId readback = std::forward<Declare>(declare)(graph);
    test::unwrap(graph.execute(), "execute");
    if (readback.isValid()) {
        test::unwrap(device.wait(graph.exportSyncPoint(readback)), "wait");
    }
}

rg::BufferId importBuffer(rg::RenderGraph& graph, rhi::BufferHandle buffer, std::string_view name) {
    return graph.importBuffer(buffer, rg::ImportDesc{.name = name});
}

void exportToHost(rg::RenderGraph& graph, rg::BufferId buffer, QueueType queue) {
    graph.exportBuffer(buffer, rg::ResourceState{.access = rg::Access::HostRead, .queue = queue});
}

template <typename T>
std::span<const T> readback(rhi::Device& device, rhi::BufferHandle buffer) {
    const std::span<std::byte> bytes = device.mappedBytes(buffer);
    return {reinterpret_cast<const T*>(bytes.data()), bytes.size() / sizeof(T)}; // NOLINT
}

template <typename T>
void upload(rhi::Device& device, rhi::BufferHandle buffer, std::span<const T> data) {
    const std::span<std::byte> bytes = device.mappedBytes(buffer);
    REQUIRE(bytes.size() >= data.size_bytes());
    std::memcpy(bytes.data(), data.data(), data.size_bytes());
}

// Push-constant mirrors of tests/rhi/shaders/*.slang (scalar layout).
struct RayQueryParams {
    std::uint64_t output;
    std::uint32_t accelerationStructure;
    std::uint32_t gridSize;
};

struct BindlessSampleParams {
    std::uint64_t output;
    std::uint64_t textureIndices;
    std::uint32_t samplerIndex;
    std::uint32_t count;
};

struct BufferChecksumParams {
    std::uint64_t input;
    std::uint64_t output;
    std::uint32_t count;
    std::uint32_t padding;
};

rhi::PipelineHandle checksumPipeline(rhi::Device& device, std::span<const std::uint32_t> spirv) {
    return value(device.createComputePipeline(rhi::ComputePipelineDesc{
                     .compute = {spirv, "computeMain"}, .debugName = "buffer_checksum"}),
                 "createComputePipeline");
}

} // namespace

TEST_CASE("mesh-shader triangle renders the expected pixels") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/mesh_triangle");
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto pipeline =
        value(device->createMeshPipeline(rhi::MeshPipelineDesc{.mesh = {spirv, "meshMain"},
                                                               .fragment = {spirv, "fragmentMain"},
                                                               .colorFormats = formats,
                                                               .debugName = "triangle"}),
              "createMeshPipeline");
    constexpr std::uint32_t kSize = 64;
    const auto pixels =
        value(device->createBuffer(rhi::BufferDesc{.size = std::uint64_t{kSize} * kSize * 4,
                                                   .usage = rhi::BufferUsage::TransferDst,
                                                   .location = rhi::MemoryLocation::Readback,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "triangle_pixels"}),
              "createBuffer");

    // The render target is a graph transient, placed in the graph's memory block.
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto target = g.createTexture(rhi::TextureDesc{.width = kSize,
                                                       .height = kSize,
                                                       .format = rhi::Format::Rgba8Unorm,
                                                       .usage = rhi::TextureUsage::ColorAttachment |
                                                                rhi::TextureUsage::TransferSrc,
                                                       .debugName = "triangle_target"});
        auto out = importBuffer(g, pixels, "triangle_pixels");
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
        exportToHost(g, out, QueueType::Graphics);
        return out;
    });

    const auto rgba = readback<std::uint8_t>(*device, pixels);
    const auto pixel = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t i = ((std::size_t{y} * kSize) + x) * 4;
        return std::array{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    };
    using Rgba = std::array<std::uint8_t, 4>;
    constexpr Rgba kRed{255, 0, 0, 255};
    constexpr Rgba kBlack{0, 0, 0, 255};
    CHECK(pixel(32, 32) == kRed);
    // Near the bottom-left corner of the base: inside only if clip-space +Y points up.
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
    const auto pipeline = value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                    .compute = {spirv, "computeMain"}, .debugName = "ray_query"}),
                                "createComputePipeline");

    const std::array<float, 9> positions{-0.5F, -0.5F, 0.0F, 0.5F, -0.5F, 0.0F, 0.0F, 0.5F, 0.0F};
    const auto vertices = value(
        device->createBuffer(rhi::BufferDesc{.size = sizeof(positions),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "triangle_vertices"}),
        "vertices");
    upload(*device, vertices, std::span<const float>(positions));
    const std::array triangles{
        rhi::BlasTriangles{.vertexBuffer = vertices, .vertexCount = 3, .triangleCount = 1}};
    const auto blas = value(
        device->createBlas(rhi::BlasDesc{.geometries = triangles, .debugName = "triangle_blas"}),
        "createBlas");
    const auto tlas = value(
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
    const auto instances = value(
        device->createBuffer(rhi::BufferDesc{.size = sizeof(instance),
                                             .usage = rhi::BufferUsage::AccelerationStructureInput,
                                             .location = rhi::MemoryLocation::Upload,
                                             .debugName = "instances"}),
        "instances");
    upload(*device, instances, std::span<const rhi::AccelerationStructureInstance>(instance));
    const auto scratch = [&](rhi::AccelerationStructureHandle structure, const char* name) {
        const rhi::AccelerationStructureSizes sizes = device->accelerationStructureSizes(structure);
        return value(device->createBuffer(
                         rhi::BufferDesc{.size = std::max(sizes.buildScratch, sizes.updateScratch),
                                         .usage = rhi::BufferUsage::AccelerationStructureScratch,
                                         .category = rhi::MemoryCategory::AccelerationStructures,
                                         .debugName = name}),
                     "scratch");
    };
    const auto blasScratch = scratch(blas, "blas_scratch");
    const auto tlasScratch = scratch(tlas, "tlas_scratch");

    constexpr std::uint32_t kGrid = 32;
    const auto hits = value(device->createBuffer(rhi::BufferDesc{
                                .size = std::uint64_t{kGrid} * kGrid * sizeof(std::uint32_t),
                                .usage = rhi::BufferUsage::Storage,
                                .location = rhi::MemoryLocation::Readback,
                                .category = rhi::MemoryCategory::Staging,
                                .debugName = "hits"}),
                            "hits");

    const RayQueryParams traceParams{.output = device->bufferAddress(hits),
                                     .accelerationStructure =
                                         device->accelerationStructureIndex(tlas),
                                     .gridSize = kGrid};
    // Builds (or refits) the TLAS, optionally the BLAS first, then traces the grid.
    const auto declare = [&](rg::RenderGraph& g, bool buildBlas) {
        auto tlasId = g.importAccelerationStructure(tlas, rg::ImportDesc{.name = "tlas"});
        auto tlasScratchId = importBuffer(g, tlasScratch, "tlas_scratch");
        const auto instancesId = importBuffer(g, instances, "instances");
        auto out = importBuffer(g, hits, "hits");
        const rhi::BuildMode tlasMode = buildBlas ? rhi::BuildMode::Build : rhi::BuildMode::Update;
        auto blasId = g.importAccelerationStructure(blas, rg::ImportDesc{.name = "blas"});
        if (buildBlas) {
            const auto verticesId = importBuffer(g, vertices, "vertices");
            auto blasScratchId = importBuffer(g, blasScratch, "blas_scratch");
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
        exportToHost(g, out, QueueType::Graphics);
        return out;
    };
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, true); });

    // Compares every ray against a CPU point-in-triangle test for the instance moved by offsetX.
    const auto checkHits = [&](float offsetX) {
        const auto result = readback<std::uint32_t>(*device, hits);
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
    upload(*device, instances, std::span<const rhi::AccelerationStructureInstance>(instance));
    runFrame(*device, graph, [&](rg::RenderGraph& g) { return declare(g, false); });
    checkHits(kOffsetX);

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("bindless textures are sampled through per-thread indices") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/bindless_sample");
    const auto pipeline =
        value(device->createComputePipeline(rhi::ComputePipelineDesc{
                  .compute = {spirv, "computeMain"}, .debugName = "bindless_sample"}),
              "createComputePipeline");

    constexpr std::size_t kTextures = 3;
    constexpr std::size_t kTexelsPerTexture = 4; // 2x2
    std::array<std::uint8_t, kTextures * kTexelsPerTexture * 4> texels{};
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = static_cast<std::uint8_t>(((i * 37U) + 11U) % 256U);
    }
    const auto staging =
        value(device->createBuffer(rhi::BufferDesc{.size = texels.size(),
                                                   .usage = rhi::BufferUsage::TransferSrc,
                                                   .location = rhi::MemoryLocation::Upload,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "texel_staging"}),
              "staging");
    upload(*device, staging, std::span<const std::uint8_t>(texels));

    std::array<rhi::TextureHandle, kTextures> textures{};
    std::array<std::uint32_t, kTextures * kTexelsPerTexture> indices{};
    for (std::size_t t = 0; t < kTextures; ++t) {
        textures[t] =
            value(device->createTexture(rhi::TextureDesc{.width = 2,
                                                         .height = 2,
                                                         .format = rhi::Format::Rgba8Unorm,
                                                         .usage = rhi::TextureUsage::Sampled |
                                                                  rhi::TextureUsage::TransferDst,
                                                         .debugName = "bindless_texture"}),
                  "createTexture");
        for (std::size_t i = 0; i < kTexelsPerTexture; ++i) {
            indices[(t * kTexelsPerTexture) + i] = device->sampledIndex(textures[t]);
        }
    }
    CHECK(indices[0] != 0);
    const auto sampler =
        value(device->createSampler(rhi::SamplerDesc{.magFilter = rhi::Filter::Nearest,
                                                     .minFilter = rhi::Filter::Nearest,
                                                     .mipFilter = rhi::Filter::Nearest,
                                                     .addressU = rhi::AddressMode::ClampToEdge,
                                                     .addressV = rhi::AddressMode::ClampToEdge,
                                                     .addressW = rhi::AddressMode::ClampToEdge}),
              "createSampler");
    const auto indexBuffer =
        value(device->createBuffer(rhi::BufferDesc{.size = sizeof(indices),
                                                   .usage = rhi::BufferUsage::Storage,
                                                   .location = rhi::MemoryLocation::Upload,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "texture_indices"}),
              "indices");
    upload(*device, indexBuffer, std::span<const std::uint32_t>(indices));
    const auto output =
        value(device->createBuffer(rhi::BufferDesc{.size = indices.size() * sizeof(float) * 4,
                                                   .usage = rhi::BufferUsage::Storage,
                                                   .location = rhi::MemoryLocation::Readback,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "samples"}),
              "output");

    const BindlessSampleParams sampleParams{.output = device->bufferAddress(output),
                                            .textureIndices = device->bufferAddress(indexBuffer),
                                            .samplerIndex = device->samplerIndex(sampler),
                                            .count = static_cast<std::uint32_t>(indices.size())};
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = importBuffer(g, staging, "texel_staging");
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
        const auto indicesId = importBuffer(g, indexBuffer, "texture_indices");
        auto out = importBuffer(g, output, "samples");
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
        exportToHost(g, out, QueueType::Graphics);
        return out;
    });

    const auto samples = readback<float>(*device, output);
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

TEST_CASE("buffer upload on the transfer queue is visible to the graphics queue") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = checksumPipeline(*device, spirv);
    MESSAGE("graphics family " << device->queueInfo(rhi::QueueType::Graphics).family
                               << ", transfer family "
                               << device->queueInfo(rhi::QueueType::Transfer).family);

    constexpr std::uint32_t kCount = 1024;
    std::vector<std::uint32_t> data(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        data[i] = (i * 7U) + 3U;
    }
    const auto staging =
        value(device->createBuffer(rhi::BufferDesc{.size = kCount * sizeof(std::uint32_t),
                                                   .usage = rhi::BufferUsage::TransferSrc,
                                                   .location = rhi::MemoryLocation::Upload,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "upload_staging"}),
              "staging");
    upload(*device, staging, std::span<const std::uint32_t>(data));
    const auto gpuBuffer =
        value(device->createBuffer(rhi::BufferDesc{.size = kCount * sizeof(std::uint32_t),
                                                   .usage = rhi::BufferUsage::TransferDst |
                                                            rhi::BufferUsage::Storage,
                                                   .debugName = "uploaded"}),
              "gpuBuffer");
    const auto output =
        value(device->createBuffer(rhi::BufferDesc{.size = kCount * sizeof(std::uint32_t),
                                                   .usage = rhi::BufferUsage::Storage,
                                                   .location = rhi::MemoryLocation::Readback,
                                                   .category = rhi::MemoryCategory::Staging,
                                                   .debugName = "checksum"}),
              "output");
    const BufferChecksumParams checksumParams{.input = device->bufferAddress(gpuBuffer),
                                              .output = device->bufferAddress(output),
                                              .count = kCount,
                                              .padding = 0};
    // The graph releases the buffer on the transfer queue, acquires it on the graphics queue
    // and makes the graphics submission wait for the transfer submission.
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = importBuffer(g, staging, "upload_staging");
        auto uploaded = importBuffer(g, gpuBuffer, "uploaded");
        auto out = importBuffer(g, output, "checksum");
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
        exportToHost(g, out, QueueType::Graphics);
        return out;
    });

    const auto result = readback<std::uint32_t>(*device, output);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        wrong += result[i] == (data[i] * 3U) + 1U ? 0U : 1U;
    }
    CHECK(wrong == 0);

    // Pass timings resolve when the frame's slot is recycled kFramesInFlight frames later; the
    // graph publishes them on its next execute() in that frame.
    if (device->queueInfo(rhi::QueueType::Graphics).timed) {
        for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
            runFrame(*device, graph, [](rg::RenderGraph&) { return rg::BufferId{}; });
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
    auto abandoned = value(device->beginCommandList(rhi::QueueType::Graphics), "list");
    abandoned.beginPass("abandoned");
    const auto query = abandoned.writeTimestamp(PipelineStage::AllCommands);
    abandoned.endPass();
    // Never submitted. Recycling its frame slot must not wait for the unwritten query.
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        test::unwrap(device->beginFrame(), "beginFrame");
    }
    if (query.has_value()) {
        const auto ticks = device->resolvedTimestamps(rhi::QueueType::Graphics);
        REQUIRE(ticks.size() > *query);
        CHECK(ticks[*query] == 0); // unavailable, reported as 0
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("device-lost fault injection produces a breadcrumb report") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = checksumPipeline(*device, spirv);
    const auto buffer =
        value(device->createBuffer(rhi::BufferDesc{.size = 256,
                                                   .usage = rhi::BufferUsage::Storage |
                                                            rhi::BufferUsage::TransferDst,
                                                   .debugName = "lost_buffer"}),
              "buffer");

    const BufferChecksumParams params{.input = device->bufferAddress(buffer),
                                      .output = device->bufferAddress(buffer) + 128,
                                      .count = 32,
                                      .padding = 0};
    {
        rg::RenderGraph graph(device.get());
        runFrame(*device, graph, [&](rg::RenderGraph& g) {
            auto id = importBuffer(g, buffer, "lost_buffer");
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
    CHECK(report->injected);
    REQUIRE(report->lastCompleted.size() == 1);
    CHECK((report->lastCompleted[0].queue == rhi::QueueType::Graphics));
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

namespace {

void waitReady(const rhi::Device& device, rhi::PipelineHandle pipeline) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (device.pipelineStatus(pipeline) == rhi::PipelineStatus::Pending &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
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
            value(device->createComputePipelineAsync(rhi::ComputePipelineDesc{
                      .compute = {spirv, "computeMain"}, .debugName = "async_checksum"}),
                  "createComputePipelineAsync");
        waitReady(*device, pipeline);

        constexpr std::uint32_t kCount = 64;
        std::array<std::uint32_t, kCount> data{};
        for (std::uint32_t i = 0; i < kCount; ++i) {
            data[i] = i;
        }
        const auto input =
            value(device->createBuffer(rhi::BufferDesc{.size = sizeof(data),
                                                       .usage = rhi::BufferUsage::Storage,
                                                       .location = rhi::MemoryLocation::Upload,
                                                       .category = rhi::MemoryCategory::Staging}),
                  "input");
        upload(*device, input, std::span<const std::uint32_t>(data));
        const auto output =
            value(device->createBuffer(rhi::BufferDesc{.size = sizeof(data),
                                                       .usage = rhi::BufferUsage::Storage,
                                                       .location = rhi::MemoryLocation::Readback,
                                                       .category = rhi::MemoryCategory::Staging}),
                  "output");
        const BufferChecksumParams params{.input = device->bufferAddress(input),
                                          .output = device->bufferAddress(output),
                                          .count = kCount,
                                          .padding = 0};
        {
            rg::RenderGraph graph(device.get());
            runFrame(*device, graph, [&](rg::RenderGraph& g) {
                const auto inputId = importBuffer(g, input, "input");
                auto out = importBuffer(g, output, "output");
                auto pass = g.addPass("async_checksum", QueueType::AsyncCompute,
                                      [pipeline, params](rg::PassContext& context) {
                                          context.commands().bindPipeline(pipeline);
                                          context.commands().pushConstants(params);
                                          context.commands().dispatch(1, 1, 1);
                                      });
                pass.read(inputId, rg::Access::StorageRead, rg::ShaderStages::Compute);
                out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
                exportToHost(g, out, QueueType::AsyncCompute);
                return out;
            });
        }
        const auto result = readback<std::uint32_t>(*device, output);
        CHECK(result[0] == 1U);
        CHECK(result[kCount - 1] == ((kCount - 1) * 3U) + 1U);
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
        const auto mesh = test::loadSpirv("rhi/shaders/mesh_triangle");
        const std::array formats{rhi::Format::Rgba8Unorm};
        const auto computePipeline =
            value(device->createComputePipelineAsync(rhi::ComputePipelineDesc{
                      .compute = {compute, "computeMain"}, .debugName = "cached_checksum"}),
                  "createComputePipelineAsync");
        const auto meshPipeline = value(device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
                                            .mesh = {mesh, "meshMain"},
                                            .fragment = {mesh, "fragmentMain"},
                                            .colorFormats = formats,
                                            .debugName = "cached_triangle"}),
                                        "createMeshPipelineAsync");
        waitReady(*device, computePipeline);
        waitReady(*device, meshPipeline);
        test::unwrap(device->beginFrame(), "beginFrame"); // reaps the finished build jobs
        device->destroyPipeline(computePipeline);
        device->destroyPipeline(meshPipeline);
        test::unwrap(device->waitIdle(), "waitIdle");
        test::requireCleanValidation(*device);
    }
    std::filesystem::remove(cachePath, error);
}

TEST_CASE("memory budgets refuse over-budget allocations and retirement refunds them") {
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets[static_cast<std::size_t>(rhi::MemoryCategory::Staging)] = std::uint64_t{1} << 20U;
    auto device = test::createDevice(rhi::DeviceDesc{.memoryBudgets = budgets});
    const auto stagingUsed = [&] {
        return device->memoryStats()
            .categories[static_cast<std::size_t>(rhi::MemoryCategory::Staging)]
            .used;
    };
    const std::uint64_t baseline = stagingUsed();

    const auto tooBig =
        device->createBuffer(rhi::BufferDesc{.size = std::uint64_t{2} << 20U,
                                             .usage = rhi::BufferUsage::TransferSrc,
                                             .location = rhi::MemoryLocation::Upload,
                                             .category = rhi::MemoryCategory::Staging});
    REQUIRE_FALSE(tooBig.has_value());
    CHECK((tooBig.error().code == kagami::ErrorCode::OutOfMemory));

    constexpr std::uint64_t kSize = std::uint64_t{256} << 10U;
    const auto buffer =
        value(device->createBuffer(rhi::BufferDesc{.size = kSize,
                                                   .usage = rhi::BufferUsage::TransferDst,
                                                   .location = rhi::MemoryLocation::Upload,
                                                   .category = rhi::MemoryCategory::Staging}),
              "buffer");
    CHECK(stagingUsed() >= baseline + kSize);

    // Destroy the buffer while a submission that writes it may still be in flight: it must
    // stay allocated (and charged) until a later beginFrame() observes that submission done.
    test::unwrap(device->beginFrame(), "beginFrame");
    auto list = value(device->beginCommandList(rhi::QueueType::Graphics), "list");
    list.fillBuffer(buffer, 0, kSize, 0xA5A5A5A5U);
    const auto submitted =
        value(device->submit(rhi::SubmitDesc{.queue = rhi::QueueType::Graphics,
                                             .commandLists = std::span(&list, 1)}),
              "submit");
    device->destroyBuffer(buffer);
    CHECK(stagingUsed() >= baseline + kSize); // retired, not yet destroyed
    test::unwrap(device->wait(submitted), "wait");
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        test::unwrap(device->beginFrame(), "beginFrame");
    }
    CHECK(stagingUsed() == baseline);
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
    const auto requirements = value(device->memoryRequirements(rhi::BufferDesc{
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
    const auto block = value(device->createMemoryBlock(rhi::MemoryBlockDesc{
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

int main(int argc, const char* const* argv) {
    if (const int probe = test::probeDevice(false); probe != 0) {
        return probe;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
