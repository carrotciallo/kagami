// SPDX-License-Identifier: Apache-2.0
// Headless GPU tests for the Phase 3 exit criteria (docs/roadmap.md): diamond dependencies and a
// culled branch across logical queues, cross-family ownership transfers of buffers and
// textures, aliased transients with a measured memory reduction, and async-compute / graphics
// overlap from pass timestamps. Every case ends with zero validation messages.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

template <typename T>
T value(kagami::Result<T> result, std::string_view what) {
    test::unwrap(result, what);
    return *result;
}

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

template <typename T>
std::span<const T> readback(rhi::Device& device, rhi::BufferHandle buffer) {
    const std::span<std::byte> bytes = device.mappedBytes(buffer);
    return {reinterpret_cast<const T*>(bytes.data()), bytes.size() / sizeof(T)}; // NOLINT
}

rhi::BufferHandle hostBuffer(rhi::Device& device, std::uint64_t size, rhi::MemoryLocation location,
                             rhi::BufferUsage usage, std::string_view name) {
    return value(device.createBuffer(rhi::BufferDesc{.size = size,
                                                     .usage = usage,
                                                     .location = location,
                                                     .category = rhi::MemoryCategory::Staging,
                                                     .debugName = name}),
                 "createBuffer");
}

rg::BufferId importBuffer(rg::RenderGraph& graph, rhi::BufferHandle buffer, std::string_view name) {
    return graph.importBuffer(buffer, rg::ImportDesc{.name = name});
}

void exportToHost(rg::RenderGraph& graph, rg::BufferId buffer) {
    graph.exportBuffer(
        buffer, rg::ResourceState{.access = rg::Access::HostRead, .queue = QueueType::Graphics});
}

// Push-constant mirrors (scalar layout).
struct BufferChecksumParams {
    std::uint64_t input;
    std::uint64_t output;
    std::uint32_t count;
    std::uint32_t padding;
};

struct BindlessSampleParams {
    std::uint64_t output;
    std::uint64_t textureIndices;
    std::uint32_t samplerIndex;
    std::uint32_t count;
};

struct BusyLoopParams {
    std::uint64_t output;
    std::uint32_t iterations;
    std::uint32_t count;
};

constexpr std::uint32_t checksum(std::uint32_t value) {
    return (value * 3U) + 1U;
}

/// A pass computing output[i] = input[i] * 3 + 1 over `count` elements.
rg::BufferId addChecksum(rg::RenderGraph& graph, std::string_view name, QueueType queue,
                         rhi::PipelineHandle pipeline, rg::BufferId input, rg::BufferId output,
                         std::uint32_t count) {
    auto pass = graph.addPass(name, queue, [=](rg::PassContext& context) {
        const BufferChecksumParams params{
            .input = context.device().bufferAddress(context.buffer(input)),
            .output = context.device().bufferAddress(context.buffer(output)),
            .count = count,
            .padding = 0};
        context.commands().bindPipeline(pipeline);
        context.commands().pushConstants(params);
        context.commands().dispatch(count / 64, 1, 1);
    });
    pass.read(input, rg::Access::StorageRead, rg::ShaderStages::Compute);
    return pass.write(output, rg::Access::StorageWrite, rg::ShaderStages::Compute);
}

rhi::BufferDesc storageBuffer(std::uint32_t count, std::string_view name) {
    return rhi::BufferDesc{.size = std::uint64_t{count} * sizeof(std::uint32_t),
                           .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                    rhi::BufferUsage::TransferDst,
                           .debugName = name};
}

} // namespace

TEST_CASE("a diamond across graphics and async compute runs in order; dead branches never run") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                    .compute = {spirv, "computeMain"}, .debugName = "checksum"}),
                                "pipeline");
    static constexpr std::uint32_t kCount = 4096;
    static constexpr std::uint32_t kSeed = 2;
    const auto output =
        hostBuffer(*device, std::uint64_t{kCount} * 2 * sizeof(std::uint32_t),
                   rhi::MemoryLocation::Readback, rhi::BufferUsage::TransferDst, "diamond_out");
    MESSAGE("graphics family " << device->queueInfo(QueueType::Graphics).family
                               << ", async-compute family "
                               << device->queueInfo(QueueType::AsyncCompute).family);

    int deadRuns = 0;
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        auto source = g.createBuffer(storageBuffer(kCount, "source"));
        auto left = g.createBuffer(storageBuffer(kCount, "left"));
        auto right = g.createBuffer(storageBuffer(kCount, "right"));
        auto unused = g.createBuffer(storageBuffer(kCount, "unused"));
        auto out = importBuffer(g, output, "diamond_out");
        {
            auto pass = g.addPass("seed", QueueType::Graphics, [source](rg::PassContext& context) {
                context.commands().fillBuffer(context.buffer(source), 0, std::uint64_t{kCount} * 4,
                                              kSeed);
            });
            source = pass.write(source, rg::Access::TransferDst);
        }
        left = addChecksum(g, "left", QueueType::Graphics, pipeline, source, left, kCount);
        right = addChecksum(g, "right", QueueType::AsyncCompute, pipeline, source, right, kCount);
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
        exportToHost(g, out);
        return out;
    });

    const rg::Plan& plan = graph.plan();
    CHECK(deadRuns == 0);
    CHECK(plan.passes.size() == 4);
    CHECK(plan.transients.size() == 3);
    const auto values = readback<std::uint32_t>(*device, output);
    std::uint32_t wrong = 0;
    for (const std::uint32_t v : values) {
        wrong += v == checksum(kSeed) ? 0U : 1U;
    }
    CHECK(wrong == 0);
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("a texture uploaded on the transfer queue is sampled on the graphics queue") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/bindless_sample");
    const auto pipeline = value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                    .compute = {spirv, "computeMain"}, .debugName = "sample"}),
                                "pipeline");
    const rhi::QueueInfo transferQueue = device->queueInfo(QueueType::Transfer);
    const rhi::QueueInfo graphicsQueue = device->queueInfo(QueueType::Graphics);
    MESSAGE("transfer queue: family " << transferQueue.family << " index " << transferQueue.index
                                      << "; graphics family " << graphicsQueue.family);

    static constexpr std::uint32_t kTexels = 4; // 2x2
    const std::array<std::uint8_t, std::size_t{kTexels} * 4> texels{
        10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160};
    const auto staging = hostBuffer(*device, texels.size(), rhi::MemoryLocation::Upload,
                                    rhi::BufferUsage::TransferSrc, "texel_staging");
    std::memcpy(device->mappedBytes(staging).data(), texels.data(), texels.size());
    const auto texture =
        value(device->createTexture(rhi::TextureDesc{.width = 2,
                                                     .height = 2,
                                                     .format = rhi::Format::Rgba8Unorm,
                                                     .usage = rhi::TextureUsage::Sampled |
                                                              rhi::TextureUsage::TransferDst,
                                                     .debugName = "uploaded_texture"}),
              "texture");
    std::array<std::uint32_t, kTexels> indices{};
    indices.fill(device->sampledIndex(texture));
    const auto indexBuffer = hostBuffer(*device, sizeof(indices), rhi::MemoryLocation::Upload,
                                        rhi::BufferUsage::Storage, "texture_indices");
    std::memcpy(device->mappedBytes(indexBuffer).data(), indices.data(), sizeof(indices));
    const auto output =
        hostBuffer(*device, std::uint64_t{kTexels} * 4 * sizeof(float),
                   rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "samples");
    const auto sampler =
        value(device->createSampler(rhi::SamplerDesc{.magFilter = rhi::Filter::Nearest,
                                                     .minFilter = rhi::Filter::Nearest,
                                                     .mipFilter = rhi::Filter::Nearest,
                                                     .addressU = rhi::AddressMode::ClampToEdge,
                                                     .addressV = rhi::AddressMode::ClampToEdge,
                                                     .addressW = rhi::AddressMode::ClampToEdge}),
              "sampler");
    const BindlessSampleParams params{.output = device->bufferAddress(output),
                                      .textureIndices = device->bufferAddress(indexBuffer),
                                      .samplerIndex = device->samplerIndex(sampler),
                                      .count = kTexels};

    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto stagingId = importBuffer(g, staging, "texel_staging");
        auto textureId = g.importTexture(texture, rg::ImportDesc{.name = "uploaded_texture"});
        const auto indicesId = importBuffer(g, indexBuffer, "texture_indices");
        auto out = importBuffer(g, output, "samples");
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
        exportToHost(g, out);
        return out;
    });

    const rg::Plan& plan = graph.plan();
    REQUIRE(plan.batches.size() == 2);
    CHECK((plan.batches[0].queue == QueueType::Transfer));
    CHECK(plan.batches[1].waits[static_cast<std::size_t>(QueueType::Transfer)] == 0);
    const auto samples = readback<float>(*device, output);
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

TEST_CASE("aliased transients share memory and keep results exact across frames") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/buffer_checksum");
    const auto pipeline = value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                    .compute = {spirv, "computeMain"}, .debugName = "checksum"}),
                                "pipeline");
    static constexpr std::uint32_t kCount = 1U << 20U; // 4 MiB per buffer
    static constexpr std::size_t kStages = 6;
    const auto output =
        hostBuffer(*device, std::uint64_t{kCount} * sizeof(std::uint32_t),
                   rhi::MemoryLocation::Readback, rhi::BufferUsage::TransferDst, "chain_out");
    const auto transientUsed = [&] {
        return device->memoryStats()
            .categories[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)]
            .used;
    };
    const std::uint64_t baseline = transientUsed();

    rg::RenderGraph graph(device.get());
    std::vector<std::uint64_t> usedAfterFrame;
    // Three frames: the first two fill both frame slots, the third reuses slot 0's placement.
    for (std::uint32_t frame = 0; frame < 3; ++frame) {
        const std::uint32_t seed = frame + 1;
        runFrame(*device, graph, [&](rg::RenderGraph& g) {
            std::array<rg::BufferId, kStages> chain{};
            for (std::size_t i = 0; i < kStages; ++i) {
                chain[i] = g.createBuffer(storageBuffer(kCount, "chain"));
            }
            {
                const rg::BufferId first = chain[0];
                auto pass =
                    g.addPass("seed", QueueType::Graphics, [first, seed](rg::PassContext& c) {
                        c.commands().fillBuffer(c.buffer(first), 0, std::uint64_t{kCount} * 4,
                                                seed);
                    });
                chain[0] = pass.write(chain[0], rg::Access::TransferDst);
            }
            for (std::size_t i = 1; i < kStages; ++i) {
                chain[i] = addChecksum(g, "step", QueueType::Graphics, pipeline, chain[i - 1],
                                       chain[i], kCount);
            }
            auto out = importBuffer(g, output, "chain_out");
            const rg::BufferId last = chain[kStages - 1];
            auto pass = g.addPass("copy_out", QueueType::Graphics, [last, out](rg::PassContext& c) {
                c.commands().copyBuffer(c.buffer(last), 0, c.buffer(out), 0,
                                        std::uint64_t{kCount} * 4);
            });
            pass.read(last, rg::Access::TransferSrc);
            out = pass.write(out, rg::Access::TransferDst);
            exportToHost(g, out);
            return out;
        });
        usedAfterFrame.push_back(transientUsed() - baseline);

        std::uint32_t expected = seed;
        for (std::size_t i = 1; i < kStages; ++i) {
            expected = checksum(expected);
        }
        const auto values = readback<std::uint32_t>(*device, output);
        std::uint32_t wrong = 0;
        for (const std::uint32_t v : values) {
            wrong += v == expected ? 0U : 1U;
        }
        CHECK(wrong == 0);
    }

    const rg::Plan& plan = graph.plan();
    // Each buffer is live for two consecutive passes, so two ranges suffice for six buffers.
    CHECK(plan.transientBytes == kStages * plan.transients[0].size);
    CHECK(plan.blockBytes == 2 * plan.transients[0].size);
    MESSAGE(std::format("aliasing: {} transient bytes placed in a {}-byte block ({:.1f}% saved)",
                        plan.transientBytes, plan.blockBytes,
                        100.0 * static_cast<double>(plan.transientBytes - plan.blockBytes) /
                            static_cast<double>(plan.transientBytes)));
    // One block per frame slot; the third frame reuses slot 0 without new allocations.
    CHECK(usedAfterFrame[1] == 2 * usedAfterFrame[0]);
    CHECK(usedAfterFrame[2] == usedAfterFrame[1]);
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("aliased textures and buffers render exact results, including over a write-only "
          "predecessor") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/mesh_triangle");
    const std::array formats{rhi::Format::Rgba8Unorm};
    const auto pipeline =
        value(device->createMeshPipeline(rhi::MeshPipelineDesc{.mesh = {spirv, "meshMain"},
                                                               .fragment = {spirv, "fragmentMain"},
                                                               .colorFormats = formats,
                                                               .debugName = "triangle"}),
              "pipeline");
    static constexpr std::uint32_t kSize = 64;
    static constexpr std::uint32_t kFill = 0x5A5A5A5AU;
    const auto pixels =
        hostBuffer(*device, std::uint64_t{kSize} * kSize * 4, rhi::MemoryLocation::Readback,
                   rhi::BufferUsage::TransferDst, "pixels");
    const auto words = hostBuffer(*device, 4096, rhi::MemoryLocation::Readback,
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
        runFrame(*device, graph, [&](rg::RenderGraph& g) {
            // `scratch` is written and never read; `target` takes over its memory.
            auto scratch = g.createTexture(colorTarget("scratch"));
            auto target = g.createTexture(colorTarget("target"));
            auto staging = g.createBuffer(storageBuffer(1024, "staging"));
            auto out = importBuffer(g, pixels, "pixels");
            auto outWords = importBuffer(g, words, "words");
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
            exportToHost(g, out);
            exportToHost(g, outWords);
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

        const auto rgba = readback<std::uint8_t>(*device, pixels);
        const auto pixel = [&](std::uint32_t x, std::uint32_t y) {
            const std::size_t i = ((std::size_t{y} * kSize) + x) * 4;
            return std::array{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
        };
        using Rgba = std::array<std::uint8_t, 4>;
        CHECK(pixel(32, 32) == Rgba{255, 0, 0, 255});
        CHECK(pixel(2, 32) == Rgba{0, 0, 0, 255}); // not the scratch target's white
        const auto values = readback<std::uint32_t>(*device, words);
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
    const auto pipeline = value(device->createComputePipeline(rhi::ComputePipelineDesc{
                                    .compute = {spirv, "computeMain"}, .debugName = "busy_loop"}),
                                "pipeline");
    static constexpr std::uint32_t kThreads = 4096;
    static constexpr std::uint32_t kIterations = 1U << 17U; // ~3 ms per queue on an RX 7900 XT
    const auto graphicsOut =
        hostBuffer(*device, std::uint64_t{kThreads} * 4, rhi::MemoryLocation::Readback,
                   rhi::BufferUsage::Storage, "busy_graphics");
    const auto computeOut =
        hostBuffer(*device, std::uint64_t{kThreads} * 4, rhi::MemoryLocation::Readback,
                   rhi::BufferUsage::Storage, "busy_compute");

    rg::RenderGraph graph(device.get());
    const auto busyPass = [&](rg::RenderGraph& g, std::string_view name, QueueType queue,
                              rhi::BufferHandle buffer) {
        auto out = importBuffer(g, buffer, name);
        const BusyLoopParams params{
            .output = device->bufferAddress(buffer), .iterations = kIterations, .count = kThreads};
        auto pass = g.addPass(name, queue, [pipeline, params](rg::PassContext& context) {
            context.commands().bindPipeline(pipeline);
            context.commands().pushConstants(params);
            context.commands().dispatch(kThreads / 64, 1, 1);
        });
        out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        g.exportBuffer(out, rg::ResourceState{.access = rg::Access::HostRead, .queue = queue});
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
        runFrame(*device, graph, [&](rg::RenderGraph& g) {
            busyPass(g, "busy_graphics", QueueType::Graphics, graphicsOut);
            return busyPass(g, "busy_compute", QueueType::AsyncCompute, computeOut);
        });
        // Two more frames resolve the busy frame's timestamps; the graph publishes them.
        for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
            runFrame(*device, graph, [](rg::RenderGraph&) { return rg::BufferId{}; });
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

int main(int argc, const char* const* argv) {
    if (const int probe = test::probeDevice(false); probe != 0) {
        return probe;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
