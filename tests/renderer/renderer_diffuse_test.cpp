// SPDX-License-Identifier: Apache-2.0
#include "gpu_test_support.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kagami::test {
namespace {

struct ProbeParams {
    std::uint64_t results;
    std::uint32_t factor;
    std::uint32_t signal;
};
static_assert(sizeof(ProbeParams) == 16);

} // namespace

TEST_CASE("diffuse demodulation preserves an albedo checkerboard through RGBA16F storage") {
    constexpr std::uint32_t kSize = 8;
    using Pixel = std::array<float, 4>;
    const auto device = createDevice();
    const auto spirv = loadSpirv("renderer/shaders/diffuse_round_trip");
    const auto split = value(device->createComputePipeline({.compute = {spirv, "splitMain"}}),
                             "create diffuse split pipeline");
    const auto reconstruct =
        value(device->createComputePipeline({.compute = {spirv, "reconstructMain"}}),
              "create diffuse reconstruct pipeline");
    const rhi::TextureDesc desc{.width = kSize,
                                .height = kSize,
                                .format = rhi::Format::Rgba16Float,
                                .usage = rhi::TextureUsage::Storage};
    const auto factor = value(device->createTexture(desc), "create diffuse factor texture");
    const auto signal = value(device->createTexture(desc), "create diffuse signal texture");
    const auto result = hostBuffer(*device, sizeof(Pixel) * 3 * kSize * kSize,
                                   rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage);
    const ProbeParams params{.results = device->bufferAddress(result),
                             .factor = device->storageIndex(factor),
                             .signal = device->storageIndex(signal)};
    constexpr auto kQueue = rhi::QueueType::Graphics;
    constexpr auto kCompute = rg::ShaderStages::Compute;
    rg::RenderGraph graph(device.get());
    runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto addPass = [&](std::string_view name, rhi::PipelineHandle pipeline) {
            return g.addPass(name, kQueue, [pipeline, params](rg::PassContext& context) {
                context.commands().bindPipeline(pipeline);
                context.commands().pushConstants(params);
                context.commands().dispatch(1, 1, 1);
            });
        };
        auto splitPass = addPass("diffuse split", split);
        const auto factorId = splitPass.write(g.importTexture(factor, {.name = "diffuse factor"}),
                                              rg::Access::StorageWrite, kCompute);
        const auto signalId = splitPass.write(g.importTexture(signal, {.name = "diffuse signal"}),
                                              rg::Access::StorageWrite, kCompute);
        auto reconstructPass = addPass("diffuse reconstruct", reconstruct);
        reconstructPass.read(factorId, rg::Access::StorageRead, kCompute);
        reconstructPass.read(signalId, rg::Access::StorageRead, kCompute);
        const auto out = reconstructPass.write(importBuffer(g, result, "diffuse readback"),
                                               rg::Access::StorageWrite, kCompute);
        exportToHost(g, out);
        return out;
    });

    const auto pixels = readback<Pixel>(*device, result);
    constexpr std::array kLight{0.87F, 1.23F, 1.61F};
    constexpr std::array kBright{0.731F, 0.287F, 0.119F};
    constexpr std::array kDark{0.0313F, 0.0004F, 0.0F};
    // Binary16 stores ten fraction bits. Allow one ULP for storage/conversion plus f32 math.
    constexpr float kHalfTolerance = 0.001F;
    for (std::size_t y = 0; y < kSize; ++y) {
        for (std::size_t x = 0; x < kSize; ++x) {
            const auto& albedo = ((y ^ x) & 1U) != 0U ? kDark : kBright;
            const std::size_t offset = 3 * ((y * kSize) + x);
            for (std::size_t c = 0; c < kLight.size(); ++c) {
                CAPTURE(x);
                CAPTURE(y);
                CAPTURE(c);
                const float expected = albedo[c] * kLight[c];
                const float storedFactor = pixels[offset + 1][c];
                const float clamped = std::max(albedo[c], 0.001F);
                CHECK(std::abs(storedFactor - clamped) <= clamped * kHalfTolerance);
                const float demodulated = expected / storedFactor;
                CHECK(std::abs(pixels[offset + 2][c] - demodulated) <=
                      demodulated * kHalfTolerance);
                CHECK(std::abs(pixels[offset][c] - expected) <= expected * kHalfTolerance);
            }
        }
    }
    requireCleanValidation(*device);
}

} // namespace kagami::test
