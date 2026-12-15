// SPDX-License-Identifier: Apache-2.0
// RFC 0005 §4.4 cooperative-matrix probe (tests/rhi/shaders/dn_probe.slang): a per-pixel
// 32 → H → 16 MLP on random weights must match an fp32 CPU reference, and its cost at native 4K
// alone and fused with a mock À-Trous iteration is measured. The 4K case is skipped by default
// (run it with --no-skip -tc='*native 4K*'); its timings are reported, not asserted.

#include "gpu_test_support.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using rhi::QueueType;

namespace {

// Mirror of DnProbeParams (scalar layout).
struct DnProbeParams {
    std::uint32_t position = 0;
    std::uint32_t normal = 0;
    std::uint32_t diffuse = 0;
    std::uint32_t specular = 0;
    std::uint32_t fast = 0;
    std::uint32_t targetDiffuse = 0;
    std::uint32_t targetSpecular = 0;
    std::uint32_t parameters = 0;
    std::array<std::uint32_t, 2> extent{};
    std::uint64_t weights = 0;
    std::uint64_t outputs = 0;
};
static_assert(sizeof(DnProbeParams) == 56);

constexpr std::uint32_t kFeatures = 32;
constexpr std::uint32_t kOutputs = 16;
constexpr std::uint32_t kTile = 16;
constexpr std::uint32_t kSubgroupSize = 32;

std::uint32_t weightCount(std::uint32_t hidden) {
    return (64 * hidden) + (kTile * kOutputs);
}

// fp16 bits of a value that fp16 represents exactly (the probe's inputs and weights).
std::uint16_t exactHalf(float value) {
    if (value == 0.0F) {
        return 0;
    }
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = (bits >> 16U) & 0x8000U;
    const auto exponent = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
    REQUIRE(exponent > 0);
    REQUIRE((bits & 0x1FFFU) == 0);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exponent) << 10U) |
                                      ((bits >> 13U) & 0x3FFU));
}

float halfToFloat(std::uint16_t bits) {
    const std::uint32_t h = bits;
    const std::uint32_t sign = (h & 0x8000U) << 16U;
    const std::uint32_t exponent = (h >> 10U) & 0x1FU;
    const std::uint32_t mantissa = h & 0x3FFU;
    if (exponent == 0) {
        const float magnitude = std::ldexp(static_cast<float>(mantissa), -24);
        return sign != 0 ? -magnitude : magnitude;
    }
    REQUIRE(exponent != 0x1FU);
    return std::bit_cast<float>(sign | ((exponent + 112U) << 23U) | (mantissa << 13U));
}

// Mirrors hashTexel / texelValue in dn_probe.slang.
float texelValue(std::uint32_t x, std::uint32_t y, std::uint32_t channel) {
    std::uint32_t h = (x * 73856093U) ^ (y * 19349663U) ^ (channel * 83492791U);
    h = (h ^ 61U) ^ (h >> 16U);
    h *= 9U;
    h ^= h >> 4U;
    h *= 0x27d4eb2dU;
    h ^= h >> 15U;
    return static_cast<float>(static_cast<std::int32_t>(h & 511U) - 256) / 256.0F;
}

// Random weights in [-0.25, 0.25] on a 1/256 grid; the bias rows are repeated (dn_probe.slang).
std::vector<std::uint16_t> randomWeights(std::uint32_t hidden, std::uint32_t seed) {
    std::mt19937 rng(seed);
    const auto next = [&] {
        return static_cast<float>(static_cast<std::int32_t>(rng() % 129U) - 64) / 256.0F;
    };
    std::vector<std::uint16_t> w(weightCount(hidden));
    const std::uint32_t b1 = kFeatures * hidden;
    const std::uint32_t w2 = b1 + (kTile * hidden);
    const std::uint32_t b2 = w2 + (hidden * kOutputs);
    for (std::uint32_t i = 0; i < b1; ++i) {
        w[i] = exactHalf(next());
    }
    for (std::uint32_t n = 0; n < hidden; ++n) {
        const std::uint16_t bias = exactHalf(next());
        for (std::uint32_t row = 0; row < kTile; ++row) {
            w[b1 + (row * hidden) + n] = bias;
        }
    }
    for (std::uint32_t i = w2; i < b2; ++i) {
        w[i] = exactHalf(next());
    }
    for (std::uint32_t n = 0; n < kOutputs; ++n) {
        const std::uint16_t bias = exactHalf(next());
        for (std::uint32_t row = 0; row < kTile; ++row) {
            w[b2 + (row * kOutputs) + n] = bias;
        }
    }
    return w;
}

// fp32 reference of one pixel's 16 outputs.
std::array<float, kOutputs> referenceOutputs(std::span<const std::uint16_t> weights,
                                             std::uint32_t hidden, std::uint32_t x,
                                             std::uint32_t y) {
    // Plane order of storeFeatures(): diffuse, specular, normal, position, fast.
    constexpr std::array<std::uint32_t, 5> kPlanes{2, 3, 1, 0, 4};
    std::array<float, kFeatures> f{};
    for (std::uint32_t i = 0; i < 20; ++i) {
        f[i] = texelValue(x, y, (kPlanes[i / 4] * 4) + (i % 4));
    }
    for (std::uint32_t i = 0; i < 12; ++i) {
        f[20 + i] = f[i] * f[i + 4];
    }
    const std::uint32_t b1 = kFeatures * hidden;
    const std::uint32_t w2 = b1 + (kTile * hidden);
    const std::uint32_t b2 = w2 + (hidden * kOutputs);
    std::vector<float> h(hidden);
    for (std::uint32_t n = 0; n < hidden; ++n) {
        float sum = halfToFloat(weights[b1 + n]);
        for (std::uint32_t k = 0; k < kFeatures; ++k) {
            sum += f[k] * halfToFloat(weights[(k * hidden) + n]);
        }
        h[n] = std::max(sum, 0.0F);
    }
    std::array<float, kOutputs> out{};
    for (std::uint32_t n = 0; n < kOutputs; ++n) {
        float sum = halfToFloat(weights[b2 + n]);
        for (std::uint32_t k = 0; k < hidden; ++k) {
            sum += h[k] * halfToFloat(weights[w2 + (k * kOutputs) + n]);
        }
        out[n] = sum;
    }
    return out;
}

struct Kernel {
    std::string_view name;
    std::string_view entry;
    std::uint32_t hidden; ///< 0: no MLP.
    bool atrous;          ///< Runs the mock À-Trous.
};

// "settle" absorbs the write-back of the init pass, which the first pass after it pays (~0.2 ms
// at 4K on the RX 7900 XT); it is the mock À-Trous again.
constexpr std::array<Kernel, 6> kKernels{{
    {.name = "settle", .entry = "dnProbeAtrousMain", .hidden = 0, .atrous = true},
    {.name = "atrous", .entry = "dnProbeAtrousMain", .hidden = 0, .atrous = true},
    {.name = "mlp16", .entry = "dnProbeMlp16Main", .hidden = 16, .atrous = false},
    {.name = "mlp32", .entry = "dnProbeMlp32Main", .hidden = 32, .atrous = false},
    {.name = "fused16", .entry = "dnProbeFused16Main", .hidden = 16, .atrous = true},
    {.name = "fused32", .entry = "dnProbeFused32Main", .hidden = 32, .atrous = true},
}};

/// Guide planes, mock À-Trous targets, the parameter plane and one weight buffer per width.
class Probe {
public:
    Probe(rhi::Device& device, std::uint32_t width, std::uint32_t height)
        : device_(&device), width_(width), height_(height) {
        spirv_ = test::loadSpirv("rhi/shaders/dn_probe");
        init_ = pipeline("dnProbeInitMain", kSubgroupSize);
        for (std::size_t k = 0; k < kKernels.size(); ++k) {
            kernels_[k] = pipeline(kKernels[k].entry, kSubgroupSize);
        }
        for (std::size_t t = 0; t < textures_.size(); ++t) {
            textures_[t] = test::value(
                device.createTexture(rhi::TextureDesc{
                    .width = width,
                    .height = height,
                    .format = t == kParameters ? rhi::Format::Rgba8Unorm : rhi::Format::Rgba16Float,
                    .usage = rhi::TextureUsage::Storage,
                    .debugName = "dn_probe_plane"}),
                "createTexture");
        }
        for (std::size_t i = 0; i < weights_.size(); ++i) {
            const std::uint32_t hidden = 16U << i;
            weightData_[i] = randomWeights(hidden, 1 + static_cast<std::uint32_t>(i));
            weights_[i] = test::hostBuffer(device, weightData_[i].size() * sizeof(std::uint16_t),
                                           rhi::MemoryLocation::Upload, rhi::BufferUsage::Storage,
                                           "dn_probe_weights");
            test::upload(device, weights_[i], std::span<const std::uint16_t>(weightData_[i]));
        }
        params_.position = device.storageIndex(textures_[0]);
        params_.normal = device.storageIndex(textures_[1]);
        params_.diffuse = device.storageIndex(textures_[2]);
        params_.specular = device.storageIndex(textures_[3]);
        params_.fast = device.storageIndex(textures_[4]);
        params_.targetDiffuse = device.storageIndex(textures_[5]);
        params_.targetSpecular = device.storageIndex(textures_[6]);
        params_.parameters = device.storageIndex(textures_[kParameters]);
        params_.extent = {width, height};
    }

    [[nodiscard]] std::span<const std::uint16_t> weights(std::uint32_t hidden) const {
        return weightData_[hidden == 16 ? 0 : 1];
    }

    /// One frame: the init pass, then `kernels` in order. With `outputs`, every MLP kernel writes
    /// its raw outputs there (the last one wins).
    void declare(rg::RenderGraph& g, std::span<const std::size_t> kernels,
                 rhi::BufferHandle outputs = {}) {
        FrameIds ids;
        for (std::size_t t = 0; t < ids.textures.size(); ++t) {
            ids.textures[t] =
                g.importTexture(textures_[t], rg::ImportDesc{.name = "dn_probe_plane"});
        }
        ids.weights = {test::importBuffer(g, weights_[0], "w16"),
                       test::importBuffer(g, weights_[1], "w32")};
        if (outputs.isValid()) {
            ids.outputs = test::importBuffer(g, outputs, "dn_probe_outputs");
        }
        {
            const rhi::PipelineHandle pipeline = init_;
            const DnProbeParams& base = params_;
            const std::array<std::uint32_t, 2> groups = this->groups();
            auto pass = g.addPass("dn_probe_init", QueueType::Graphics,
                                  [&base, pipeline, groups](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(base);
                                      context.commands().dispatch(groups[0], groups[1], 1);
                                  });
            for (std::size_t t = 0; t < kGuides; ++t) {
                ids.textures[t] = pass.write(ids.textures[t], rg::Access::StorageWrite,
                                             rg::ShaderStages::Compute);
            }
        }
        for (const std::size_t k : kernels) {
            declareKernel(g, ids, k, outputs);
        }
        const rg::ResourceState done{.access = rg::Access::StorageRead,
                                     .stages = rg::ShaderStages::Compute};
        for (std::size_t t = kGuides; t < ids.textures.size(); ++t) {
            g.exportTexture(ids.textures[t], done);
        }
        if (ids.outputs.isValid()) {
            test::exportToHost(g, ids.outputs);
        }
        lastOutput_ = ids.outputs;
    }

    [[nodiscard]] rg::BufferId lastOutput() const { return lastOutput_; }

private:
    static constexpr std::size_t kGuides = 5;
    static constexpr std::size_t kParameters = 7;
    static constexpr std::size_t kTextureCount = 8;

    struct FrameIds {
        std::array<rg::TextureId, kTextureCount> textures{};
        std::array<rg::BufferId, 2> weights{};
        rg::BufferId outputs;
    };

    [[nodiscard]] std::array<std::uint32_t, 2> groups() const {
        return {(width_ + 7) / 8, (height_ + 7) / 8};
    }

    void declareKernel(rg::RenderGraph& g, FrameIds& ids, std::size_t k,
                       rhi::BufferHandle outputs) {
        const Kernel& kernel = kKernels[k];
        const std::size_t w = kernel.hidden == 16 ? 0 : 1;
        DnProbeParams& p = passParams_[k];
        p = params_;
        if (kernel.hidden != 0) {
            p.weights = device_->bufferAddress(weights_[w]);
            p.outputs = outputs.isValid() ? device_->bufferAddress(outputs) : 0;
        }
        const rhi::PipelineHandle pipeline = kernels_[k];
        const std::array<std::uint32_t, 2> groups = this->groups();
        auto pass = g.addPass(kernel.name, QueueType::Graphics,
                              [&p, pipeline, groups](rg::PassContext& context) {
                                  context.commands().bindPipeline(pipeline);
                                  context.commands().pushConstants(p);
                                  context.commands().dispatch(groups[0], groups[1], 1);
                              });
        constexpr auto kCompute = rg::ShaderStages::Compute;
        for (std::size_t t = 0; t < kGuides; ++t) {
            pass.read(ids.textures[t], rg::Access::StorageRead, kCompute);
        }
        if (kernel.atrous) {
            for (std::size_t t = kGuides; t < kParameters; ++t) {
                ids.textures[t] = pass.write(ids.textures[t], rg::Access::StorageWrite, kCompute);
            }
        }
        if (kernel.hidden == 0) {
            return;
        }
        pass.read(ids.weights[w], rg::Access::StorageRead, kCompute);
        ids.textures[kParameters] =
            pass.write(ids.textures[kParameters], rg::Access::StorageWrite, kCompute);
        if (ids.outputs.isValid()) {
            ids.outputs = pass.write(ids.outputs, rg::Access::StorageWrite, kCompute);
        }
    }

    rhi::PipelineHandle pipeline(std::string_view entry, std::uint32_t subgroupSize) {
        return test::value(device_->createComputePipeline(
                               rhi::ComputePipelineDesc{.compute = {spirv_, entry},
                                                        .debugName = entry,
                                                        .requiredSubgroupSize = subgroupSize}),
                           "createComputePipeline");
    }

    rhi::Device* device_;
    std::uint32_t width_;
    std::uint32_t height_;
    std::vector<std::uint32_t> spirv_;
    rhi::PipelineHandle init_;
    std::array<rhi::PipelineHandle, kKernels.size()> kernels_{};
    std::array<rhi::TextureHandle, kTextureCount> textures_{};
    std::array<std::vector<std::uint16_t>, 2> weightData_;
    std::array<rhi::BufferHandle, 2> weights_{};
    DnProbeParams params_;
    std::array<DnProbeParams, kKernels.size()> passParams_{};
    rg::BufferId lastOutput_;
};

bool hasCooperativeMatrix(const rhi::Device& device) {
    if (device.optionalFeatures().cooperativeMatrix) {
        return true;
    }
    MESSAGE("device lacks the cooperative-matrix profile (RFC 0005 §4.4); probe skipped");
    return false;
}

} // namespace

TEST_CASE("Cooperative-matrix MLP matches an fp32 CPU reference (RFC 0005 §4.4)") {
    auto device = test::createDevice();
    if (!hasCooperativeMatrix(*device)) {
        return;
    }
    constexpr std::uint32_t kWidth = 64;
    constexpr std::uint32_t kHeight = 24;
    Probe probe(*device, kWidth, kHeight);
    const auto outputs =
        test::hostBuffer(*device, std::uint64_t{kWidth} * kHeight * kOutputs * 2,
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "outputs");
    rg::RenderGraph graph(device.get());
    for (std::size_t k = 2; k < kKernels.size(); ++k) {
        CAPTURE(kKernels[k].name);
        const std::array kernels{k};
        test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
            probe.declare(g, kernels, outputs);
            return probe.lastOutput();
        });
        const auto gpu = test::readback<std::uint16_t>(*device, outputs);
        const std::span<const std::uint16_t> weights = probe.weights(kKernels[k].hidden);
        float worst = 0.0F;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const auto expected = referenceOutputs(weights, kKernels[k].hidden, x, y);
                for (std::uint32_t j = 0; j < kOutputs; ++j) {
                    const float got = halfToFloat(gpu[(((y * kWidth) + x) * kOutputs) + j]);
                    const float error =
                        std::abs(got - expected[j]) / std::max(1.0F, std::abs(expected[j]));
                    worst = std::max(worst, error);
                }
            }
        }
        MESSAGE(kKernels[k].name << ": worst error " << worst << " against fp32");
        CHECK(worst <= 2e-2F);
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("Cooperative-matrix MLP cost at native 4K (RFC 0005 §4.6)" * doctest::skip()) {
    constexpr std::uint32_t kWarmupFrames = 60;
    constexpr std::uint32_t kTimedFrames = 400;
    auto device = test::createDevice();
    if (!hasCooperativeMatrix(*device)) {
        return;
    }
    Probe probe(*device, 3840, 2160);
    constexpr std::array<std::size_t, 6> kOrder{0, 1, 2, 3, 4, 5};
    std::array<std::vector<double>, kKernels.size()> ms;
    rg::RenderGraph graph(device.get());
    for (std::uint32_t frame = 0; frame < kWarmupFrames + kTimedFrames; ++frame) {
        test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
            probe.declare(g, kOrder);
            return rg::BufferId{};
        });
        if (frame < kWarmupFrames) {
            continue;
        }
        for (const rg::PassTiming& timing : graph.passTimings()) {
            for (std::size_t k = 0; k < kKernels.size(); ++k) {
                if (timing.name == kKernels[k].name && timing.end > timing.begin) {
                    ms[k].push_back(static_cast<double>(timing.end - timing.begin) *
                                    device->timestampPeriod() * 1e-6);
                }
            }
        }
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    std::array<double, kKernels.size()> median{};
    for (std::size_t k = 0; k < kKernels.size(); ++k) {
        REQUIRE_FALSE(ms[k].empty());
        std::ranges::sort(ms[k]);
        median[k] = ms[k][ms[k].size() / 2];
        MESSAGE(kKernels[k].name << ": median " << median[k] << " ms, p10 "
                                 << ms[k][ms[k].size() / 10] << ", p90 "
                                 << ms[k][ms[k].size() * 9 / 10] << " over " << ms[k].size()
                                 << " frames");
    }
    MESSAGE("fused16 - atrous: " << median[4] - median[1]
                                 << " ms; fused32 - atrous: " << median[5] - median[1] << " ms");
    test::requireCleanValidation(*device);
}
