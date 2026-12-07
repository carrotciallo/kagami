// SPDX-License-Identifier: Apache-2.0
// Headless render-graph synchronization GPU tests: diamond dependencies and culled branches
// across logical queues, plus cross-family ownership transfers for textures.

#include "render_graph_gpu_common.hpp"

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

TEST_CASE("a diamond across graphics and async compute runs in order; dead branches never run") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = test::checksumPipeline(*device, spirv);
    static constexpr std::uint32_t kCount = 4096;
    static constexpr std::uint32_t kSeed = 2;
    const auto output =
        test::hostBuffer(*device, std::uint64_t{kCount} * 2 * sizeof(std::uint32_t),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::TransferDst,
                         "diamond_out");
    MESSAGE("graphics family " << device->queueInfo(QueueType::Graphics).family
                               << ", async-compute family "
                               << device->queueInfo(QueueType::AsyncCompute).family);

    int deadRuns = 0;
    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto source = g.createBuffer(test::storageBuffer(kCount, "source"));
        auto left = g.createBuffer(test::storageBuffer(kCount, "left"));
        auto right = g.createBuffer(test::storageBuffer(kCount, "right"));
        auto unused = g.createBuffer(test::storageBuffer(kCount, "unused"));
        auto out = test::importBuffer(g, output, "diamond_out");
        {
            auto pass = g.addPass("seed", QueueType::Graphics, [source](rg::PassContext& context) {
                context.commands().fillBuffer(context.buffer(source), 0, std::uint64_t{kCount} * 4,
                                              kSeed);
            });
            source = pass.write(source, rg::Access::TransferDst);
        }
        left = test::addChecksum(g, "left", QueueType::Graphics, pipeline, source, left, kCount);
        right = test::addChecksum(g, "right", QueueType::AsyncCompute, pipeline, source, right,
                                  kCount);
        {
            int* counter = &deadRuns;
            auto pass = g.addPass("dead_branch", QueueType::AsyncCompute,
                                  [counter](rg::PassContext&) { ++*counter; });
            pass.read(right, rg::Access::StorageRead, rg::ShaderStages::Compute);
            unused = pass.write(unused, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        {
            auto pass = g.addPass(
                "join", QueueType::Graphics, [left, right, out](rg::PassContext& context) {
                    static constexpr std::uint64_t kBytes = std::uint64_t{kCount} * 4;
                    context.commands().copyBuffer(context.buffer(left), 0, context.buffer(out), 0,
                                                  kBytes);
                    context.commands().copyBuffer(context.buffer(right), 0, context.buffer(out),
                                                  kBytes, kBytes);
                });
            pass.read(left, rg::Access::TransferSrc);
            pass.read(right, rg::Access::TransferSrc);
            out = pass.write(out, rg::Access::TransferDst);
        }
        test::exportToHost(g, out);
        return out;
    });

    const rg::Plan& plan = graph.plan();
    CHECK(deadRuns == 0);
    CHECK(plan.passes.size() == 4);
    CHECK(plan.transients.size() == 3);
    const auto values = test::readback<std::uint32_t>(*device, output);
    std::uint32_t wrong = 0;
    for (const std::uint32_t v : values) {
        wrong += v == test::checksum(kSeed) ? 0U : 1U;
    }
    CHECK(wrong == 0);
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("a texture uploaded on the transfer queue is sampled on the graphics queue") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/bindless_sample");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "sample"}),
                    "pipeline");
    const rhi::QueueInfo transferQueue = device->queueInfo(QueueType::Transfer);
    const rhi::QueueInfo graphicsQueue = device->queueInfo(QueueType::Graphics);
    MESSAGE("transfer queue: family " << transferQueue.family << " index " << transferQueue.index
                                      << "; graphics family " << graphicsQueue.family);

    static constexpr std::uint32_t kTexels = 4; // 2x2
    const std::array<std::uint8_t, std::size_t{kTexels} * 4> texels{
        10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160};
    const auto staging = test::hostBuffer(*device, texels.size(), rhi::MemoryLocation::Upload,
                                          rhi::BufferUsage::TransferSrc, "texel_staging");
    test::upload(*device, staging, std::span<const std::uint8_t>(texels));
    const auto texture =
        test::value(device->createTexture(rhi::TextureDesc{.width = 2,
                                                           .height = 2,
                                                           .format = rhi::Format::Rgba8Unorm,
                                                           .usage = rhi::TextureUsage::Sampled |
                                                                    rhi::TextureUsage::TransferDst,
                                                           .debugName = "uploaded_texture"}),
                    "texture");
    std::array<std::uint32_t, kTexels> indices{};
    indices.fill(device->sampledIndex(texture));
    const auto indexBuffer = test::hostBuffer(*device, sizeof(indices), rhi::MemoryLocation::Upload,
                                              rhi::BufferUsage::Storage, "texture_indices");
    test::upload(*device, indexBuffer, std::span<const std::uint32_t>(indices));
    const auto output =
        test::hostBuffer(*device, std::uint64_t{kTexels} * 4 * sizeof(float),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "samples");
    const auto sampler =
        test::value(device->createSampler(rhi::SamplerDesc{.magFilter = rhi::Filter::Nearest,
                                                           .minFilter = rhi::Filter::Nearest,
                                                           .mipFilter = rhi::Filter::Nearest,
                                                           .addressU = rhi::AddressMode::ClampToEdge,
                                                           .addressV = rhi::AddressMode::ClampToEdge,
                                                           .addressW = rhi::AddressMode::ClampToEdge}),
                    "sampler");
    const test::BindlessSampleParams params{.output = device->bufferAddress(output),
                                            .textureIndices = device->bufferAddress(indexBuffer),
                                            .samplerIndex = device->samplerIndex(sampler),
                                            .count = kTexels};

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = test::importBuffer(g, staging, "texel_staging");
        auto textureId = g.importTexture(texture, rg::ImportDesc{.name = "uploaded_texture"});
        const auto indicesId = test::importBuffer(g, indexBuffer, "texture_indices");
        auto out = test::importBuffer(g, output, "samples");
        {
            auto pass = g.addPass("upload", QueueType::Transfer,
                                  [stagingId, textureId](rg::PassContext& context) {
                                      context.commands().copyBufferToTexture(
                                          context.buffer(stagingId), 0, context.texture(textureId));
                                  });
            pass.read(stagingId, rg::Access::TransferSrc);
            textureId = pass.write(textureId, rg::Access::TransferDst);
        }
        {
            auto pass = g.addPass("sample", QueueType::Graphics,
                                  [pipeline, params](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(params);
                                      context.commands().dispatch(1, 1, 1);
                                  });
            pass.read(textureId, rg::Access::SampledRead, rg::ShaderStages::Compute);
            pass.read(indicesId, rg::Access::StorageRead, rg::ShaderStages::Compute);
            out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        test::exportToHost(g, out);
        return out;
    });

    const rg::Plan& plan = graph.plan();
    REQUIRE(plan.batches.size() == 2);
    CHECK((plan.batches[0].queue == QueueType::Transfer));
    CHECK(plan.batches[1].waits[static_cast<std::size_t>(QueueType::Transfer)] == 0);
    const auto samples = test::readback<float>(*device, output);
    for (std::size_t i = 0; i < kTexels; ++i) {
        // The shader samples texel (i % 2, (i / 2) % 2) of the texture.
        const std::size_t texel = (i % 2) + (((i / 2) % 2) * 2);
        for (std::size_t c = 0; c < 4; ++c) {
            const float expected = static_cast<float>(texels[(texel * 4) + c]) / 255.0F;
            CHECK(samples[(i * 4) + c] == doctest::Approx(expected).epsilon(1e-3));
        }
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

int main(int argc, const char* const* argv) {
    if (const int probe = test::probeDevice(false); probe != 0) {
        return probe;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
