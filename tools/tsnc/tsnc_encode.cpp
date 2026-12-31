// SPDX-License-Identifier: Apache-2.0
#include "tsnc_impl.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/spirv.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <random>
#include <utility>

namespace kagami::tsnc {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr std::uint32_t kTrainGroup = 64U;
constexpr std::uint32_t kWmmaSubgroupSize = 32U;

struct ScopedBuffers {
    rhi::Device* device = nullptr;
    std::vector<rhi::BufferHandle> handles;

    explicit ScopedBuffers(rhi::Device& dev) : device(&dev) {}
    ScopedBuffers(const ScopedBuffers&) = delete;
    ScopedBuffers& operator=(const ScopedBuffers&) = delete;
    ScopedBuffers(ScopedBuffers&&) = delete;
    ScopedBuffers& operator=(ScopedBuffers&&) = delete;

    ~ScopedBuffers() {
        for (const rhi::BufferHandle h : handles) {
            if (h.isValid()) {
                device->destroyBuffer(h);
            }
        }
    }

    Result<rhi::BufferHandle> create(const rhi::BufferDesc& desc) {
        auto h = device->createBuffer(desc);
        if (!h) {
            return std::unexpected(h.error());
        }
        handles.push_back(*h);
        return *h;
    }
};

struct TrainBuffers {
    rhi::BufferHandle layout;
    rhi::BufferHandle target;
    rhi::BufferHandle latentFloat;
    rhi::BufferHandle latentQuant;
    rhi::BufferHandle latentGrad;
    rhi::BufferHandle latentM;
    rhi::BufferHandle latentV;
    rhi::BufferHandle bc1;
    rhi::BufferHandle weights;
    rhi::BufferHandle partial;
    rhi::BufferHandle weightM;
    rhi::BufferHandle weightV;
    rhi::BufferHandle weightsFp16;
    rhi::BufferHandle upLayout;
    rhi::BufferHandle upTarget;
    rhi::BufferHandle upLatent;
    rhi::BufferHandle upWeights;
    rhi::BufferHandle rbBc1;
    rhi::BufferHandle rbWeights;
    std::uint64_t targetBytes = 0;
    std::uint64_t latentBytes = 0;
    std::uint64_t bc1Bytes = 0;
    std::uint64_t weightBytes = 0;
    std::uint64_t fp16Bytes = 0;
};

struct TrainSchedule {
    GpuLayout layout{};
    std::array<std::uint32_t, kMaxLatents> blockOffsets{};
    std::uint32_t totalLatentFloats = 0;
    std::uint32_t totalBc1Blocks = 0;
    std::uint32_t batchGroups = 0;
    std::uint32_t samplesPerThread = 1;
    std::uint32_t effectiveSamples = 0;
    bool useFullGrid = false;
};

float cosineLr(float baseLr, float minFactor, std::uint32_t step, std::uint32_t totalSteps) {
    const float t =
        totalSteps > 1 ? static_cast<float>(step) / static_cast<float>(totalSteps - 1) : 1.0F;
    const float cosVal = 0.5F * (1.0F + std::cos(std::numbers::pi_v<float> * t));
    return baseLr * (minFactor + ((1.0F - minFactor) * cosVal));
}

std::vector<float> initWeightsHe(std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<float> w(kWeightCount, 0.0F);
    const auto fillLayer = [&](std::uint32_t offset, std::uint32_t fanIn, std::uint32_t fanOut,
                               float gain) {
        const float stdDev = gain / std::sqrt(static_cast<float>(fanIn));
        std::normal_distribution<float> dist(0.0F, stdDev);
        for (std::uint32_t i = 0; i < fanIn * fanOut; ++i) {
            w[offset + i] = dist(rng);
        }
    };
    fillLayer(kW1Offset, kInputDim, kHidden1, std::numbers::sqrt2_v<float>);
    fillLayer(kW2Offset, kHidden1, kHidden2, std::numbers::sqrt2_v<float>);
    fillLayer(kW3Offset, kHidden2, kOutputDim, 0.5F);
    for (std::uint32_t o = 0; o < kOutputDim; ++o) {
        w[kB3Offset + o] = 0.5F;
    }
    return w;
}

std::vector<float> initLatents(std::uint32_t totalFloats, std::uint32_t seed) {
    std::mt19937 rng(seed ^ 0x9E3779B9U);
    std::uniform_real_distribution<float> dist(0.35F, 0.65F);
    std::vector<float> latents(totalFloats);
    for (float& v : latents) {
        v = dist(rng);
    }
    return latents;
}

Result<TrainSchedule> buildSchedule(const TextureSetInput& input, const EncodeOptions& options) {
    if (input.width == 0 || input.height == 0 || (input.width % 4U) != 0 ||
        (input.height % 4U) != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         "TSNC input extent must be non-zero multiples of 4");
    }
    if (input.channelCount == 0 || input.channelCount > kOutputDim) {
        return makeError(ErrorCode::InvalidArgument, "TSNC channelCount must be in [1, 16]");
    }
    const std::size_t expectedFloats = std::size_t{input.width} * input.height * input.channelCount;
    if (input.pixels.size() != expectedFloats) {
        return makeError(ErrorCode::InvalidArgument, "TSNC input pixel buffer size mismatch");
    }
    if (options.steps == 0) {
        return makeError(ErrorCode::InvalidArgument, "TSNC training steps must be > 0");
    }

    TrainSchedule s;
    s.layout = GpuLayout{.width = input.width,
                         .height = input.height,
                         .channelCount = input.channelCount,
                         .latentCount = kMaxLatents,
                         .channelWeight = input.channelWeights};
    const auto divisors = latentDivisors(options.quality);
    for (std::uint32_t k = 0; k < kMaxLatents; ++k) {
        const std::uint32_t lw = std::max(4U, ((input.width / divisors[k]) / 4U) * 4U);
        const std::uint32_t lh = std::max(4U, ((input.height / divisors[k]) / 4U) * 4U);
        s.layout.latentWidth[k] = lw;
        s.layout.latentHeight[k] = lh;
        s.layout.latentFloatOffset[k] = s.totalLatentFloats;
        s.blockOffsets[k] = s.totalBc1Blocks;
        s.totalLatentFloats += lw * lh * 3U;
        s.totalBc1Blocks += (lw / 4U) * (lh / 4U);
    }

    const std::uint32_t totalPixels = input.width * input.height;
    s.useFullGrid = totalPixels <= options.batchPixels;
    const std::uint32_t desired = s.useFullGrid ? totalPixels : options.batchPixels;
    constexpr std::uint32_t kMaxGroups = 256U;
    s.batchGroups = (desired + kTrainGroup - 1U) / kTrainGroup;
    if (s.batchGroups > kMaxGroups) {
        s.samplesPerThread =
            (desired + (kMaxGroups * kTrainGroup) - 1U) / (kMaxGroups * kTrainGroup);
        s.batchGroups = (desired + (kTrainGroup * s.samplesPerThread) - 1U) /
                        (kTrainGroup * s.samplesPerThread);
    }
    s.effectiveSamples =
        s.useFullGrid ? totalPixels : (s.batchGroups * kTrainGroup * s.samplesPerThread);
    return s;
}

Result<TrainBuffers> allocateTrainBuffers(ScopedBuffers& pool, const TrainSchedule& s) {
    TrainBuffers b;
    b.targetBytes =
        std::uint64_t{s.layout.width} * s.layout.height * s.layout.channelCount * sizeof(float);
    b.latentBytes = std::uint64_t{s.totalLatentFloats} * sizeof(float);
    b.bc1Bytes = std::uint64_t{s.totalBc1Blocks} * 8U;
    b.weightBytes = std::uint64_t{kWeightCount} * sizeof(float);
    b.fp16Bytes = std::uint64_t{kWeightCount} * sizeof(std::uint16_t);
    const std::uint64_t partialBytes = std::uint64_t{s.batchGroups} * kWeightCount * sizeof(float);

    const auto makeDev = [&](rhi::BufferHandle& out, std::uint64_t bytes, rhi::BufferUsage usage,
                             std::string_view name) -> Result<void> {
        auto h = pool.create(rhi::BufferDesc{.size = bytes,
                                             .usage = usage,
                                             .location = rhi::MemoryLocation::Device,
                                             .category = rhi::MemoryCategory::TransientTargets,
                                             .debugName = name});
        if (!h) {
            return std::unexpected(h.error());
        }
        out = *h;
        return {};
    };
    const auto makeHost = [&](rhi::BufferHandle& out, std::uint64_t bytes, rhi::MemoryLocation loc,
                              rhi::BufferUsage usage, std::string_view name) -> Result<void> {
        auto h = pool.create(rhi::BufferDesc{.size = bytes,
                                             .usage = usage,
                                             .location = loc,
                                             .category = rhi::MemoryCategory::Staging,
                                             .debugName = name});
        if (!h) {
            return std::unexpected(h.error());
        }
        out = *h;
        return {};
    };

    constexpr auto kStorDst = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst;
    const std::array results{
        makeDev(b.layout, sizeof(GpuLayout), kStorDst, "tsnc_layout"),
        makeDev(b.target, b.targetBytes, kStorDst, "tsnc_target"),
        makeDev(b.latentFloat, b.latentBytes, kStorDst, "tsnc_latent_float"),
        makeDev(b.latentQuant, b.latentBytes, kStorDst, "tsnc_latent_quant"),
        makeDev(b.latentGrad, b.latentBytes, kStorDst, "tsnc_latent_grad"),
        makeDev(b.latentM, b.latentBytes, kStorDst, "tsnc_latent_m"),
        makeDev(b.latentV, b.latentBytes, kStorDst, "tsnc_latent_v"),
        makeDev(b.bc1, b.bc1Bytes, kStorDst | rhi::BufferUsage::TransferSrc, "tsnc_bc1_blocks"),
        makeDev(b.weights, b.weightBytes, kStorDst, "tsnc_weights"),
        makeDev(b.partial, partialBytes, rhi::BufferUsage::Storage, "tsnc_partial_grads"),
        makeDev(b.weightM, b.weightBytes, kStorDst, "tsnc_weight_m"),
        makeDev(b.weightV, b.weightBytes, kStorDst, "tsnc_weight_v"),
        makeDev(b.weightsFp16, b.fp16Bytes,
                rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc, "tsnc_weights_fp16"),
        makeHost(b.upLayout, sizeof(GpuLayout), rhi::MemoryLocation::Upload,
                 rhi::BufferUsage::TransferSrc, "tsnc_up_layout"),
        makeHost(b.upTarget, b.targetBytes, rhi::MemoryLocation::Upload,
                 rhi::BufferUsage::TransferSrc, "tsnc_up_target"),
        makeHost(b.upLatent, b.latentBytes, rhi::MemoryLocation::Upload,
                 rhi::BufferUsage::TransferSrc, "tsnc_up_latent"),
        makeHost(b.upWeights, b.weightBytes, rhi::MemoryLocation::Upload,
                 rhi::BufferUsage::TransferSrc, "tsnc_up_weights"),
        makeHost(b.rbBc1, b.bc1Bytes, rhi::MemoryLocation::Readback, rhi::BufferUsage::TransferDst,
                 "tsnc_rb_bc1"),
        makeHost(b.rbWeights, b.fp16Bytes, rhi::MemoryLocation::Readback,
                 rhi::BufferUsage::TransferDst, "tsnc_rb_weights"),
    };
    for (const Result<void>& r : results) {
        if (!r) {
            return std::unexpected(r.error());
        }
    }
    return b;
}

Result<void> uploadInitialState(rhi::Device& device, const TrainBuffers& b, const TrainSchedule& s,
                                const TextureSetInput& input, std::uint32_t seed) {
    std::memcpy(device.mappedBytes(b.upLayout).data(), &s.layout, sizeof(GpuLayout));
    std::memcpy(device.mappedBytes(b.upTarget).data(), input.pixels.data(), b.targetBytes);
    const std::vector<float> lat = initLatents(s.totalLatentFloats, seed);
    std::memcpy(device.mappedBytes(b.upLatent).data(), lat.data(), b.latentBytes);
    const std::vector<float> w = initWeightsHe(seed);
    std::memcpy(device.mappedBytes(b.upWeights).data(), w.data(), b.weightBytes);

    rg::RenderGraph graph(&device);
    const auto imp = [&](rhi::BufferHandle h, std::string_view name) {
        return graph.importBuffer(h, rg::ImportDesc{.name = name});
    };
    struct InitIds {
        rg::BufferId uL{};
        rg::BufferId uT{};
        rg::BufferId uLat{};
        rg::BufferId uW{};
        rg::BufferId dL{};
        rg::BufferId dT{};
        rg::BufferId dLatF{};
        rg::BufferId dLatQ{};
        rg::BufferId dLatG{};
        rg::BufferId dLatM{};
        rg::BufferId dLatV{};
        rg::BufferId dW{};
        rg::BufferId dWM{};
        rg::BufferId dWV{};
        std::uint64_t targetBytes = 0;
        std::uint64_t latentBytes = 0;
        std::uint64_t weightBytes = 0;
    };
    InitIds ids{
        .uL = imp(b.upLayout, "up_layout"),
        .uT = imp(b.upTarget, "up_target"),
        .uLat = imp(b.upLatent, "up_latent"),
        .uW = imp(b.upWeights, "up_weights"),
        .dL = imp(b.layout, "layout"),
        .dT = imp(b.target, "target"),
        .dLatF = imp(b.latentFloat, "latent_f"),
        .dLatQ = imp(b.latentQuant, "latent_q"),
        .dLatG = imp(b.latentGrad, "latent_g"),
        .dLatM = imp(b.latentM, "latent_m"),
        .dLatV = imp(b.latentV, "latent_v"),
        .dW = imp(b.weights, "weights"),
        .dWM = imp(b.weightM, "weight_m"),
        .dWV = imp(b.weightV, "weight_v"),
        .targetBytes = b.targetBytes,
        .latentBytes = b.latentBytes,
        .weightBytes = b.weightBytes,
    };

    auto pass = graph.addPass("tsnc_init", rhi::QueueType::Graphics, [&ids](rg::PassContext& c) {
        c.commands().copyBuffer(c.buffer(ids.uL), 0, c.buffer(ids.dL), 0, sizeof(GpuLayout));
        c.commands().copyBuffer(c.buffer(ids.uT), 0, c.buffer(ids.dT), 0, ids.targetBytes);
        c.commands().copyBuffer(c.buffer(ids.uLat), 0, c.buffer(ids.dLatF), 0, ids.latentBytes);
        c.commands().copyBuffer(c.buffer(ids.uLat), 0, c.buffer(ids.dLatQ), 0, ids.latentBytes);
        c.commands().copyBuffer(c.buffer(ids.uW), 0, c.buffer(ids.dW), 0, ids.weightBytes);
        c.commands().fillBuffer(c.buffer(ids.dLatG), 0, ids.latentBytes, 0);
        c.commands().fillBuffer(c.buffer(ids.dLatM), 0, ids.latentBytes, 0);
        c.commands().fillBuffer(c.buffer(ids.dLatV), 0, ids.latentBytes, 0);
        c.commands().fillBuffer(c.buffer(ids.dWM), 0, ids.weightBytes, 0);
        c.commands().fillBuffer(c.buffer(ids.dWV), 0, ids.weightBytes, 0);
    });
    for (const rg::BufferId src : {ids.uL, ids.uT, ids.uLat, ids.uW}) {
        pass.read(src, rg::Access::TransferSrc);
    }
    for (rg::BufferId* dst : {&ids.dL, &ids.dT, &ids.dLatF, &ids.dLatQ, &ids.dLatG, &ids.dLatM,
                              &ids.dLatV, &ids.dW, &ids.dWM, &ids.dWV}) {
        *dst = pass.write(*dst, rg::Access::TransferDst);
        graph.exportBuffer(
            *dst, rg::ResourceState{.access = rg::Access::StorageRead, .stages = kCompute});
    }

    if (auto r = device.beginFrame(); !r) {
        return r;
    }
    if (auto r = graph.execute(); !r) {
        return r;
    }
    return device.wait(graph.exportSyncPoint(ids.dW));
}

struct AdamState {
    float beta1PowW = 1.0F;
    float beta2PowW = 1.0F;
    float beta1PowL = 1.0F;
    float beta2PowL = 1.0F;
    bool projectedFinal = false;
};

struct TrainChunkContext {
    const TsncCodec::Impl* impl = nullptr;
    const TrainBuffers* bufs = nullptr;
    const TrainSchedule* sched = nullptr;
    const EncodeOptions* opts = nullptr;
    std::span<const GpuBc1ProjectParams, kMaxLatents> bc1Params;
    std::uint32_t warmupEnd = 0;
    std::uint32_t qatEnd = 0;
};

struct TrainChunkGraph {
    rg::BufferId dL{};
    rg::BufferId dT{};
    rg::BufferId dLatF{};
    rg::BufferId dLatQ{};
    rg::BufferId dLatG{};
    rg::BufferId dLatM{};
    rg::BufferId dLatV{};
    rg::BufferId dBc1{};
    rg::BufferId dW{};
    rg::BufferId dPartial{};
    rg::BufferId dWM{};
    rg::BufferId dWV{};
    rg::BufferId dWFp16{};
};

struct TrainAddresses {
    std::uint64_t layout = 0;
    std::uint64_t target = 0;
    std::uint64_t latF = 0;
    std::uint64_t latQ = 0;
    std::uint64_t latG = 0;
    std::uint64_t latM = 0;
    std::uint64_t latV = 0;
    std::uint64_t w = 0;
    std::uint64_t partial = 0;
    std::uint64_t wM = 0;
    std::uint64_t wV = 0;
    std::uint64_t wFp16 = 0;
};

void recordProjectPass(rg::RenderGraph& graph, rhi::PipelineHandle pipe,
                       std::span<const GpuBc1ProjectParams, kMaxLatents> bc1Span,
                       TrainChunkGraph& g) {
    auto pass = graph.addPass("tsnc_bc1_project", rhi::QueueType::Graphics,
                              [pipe, bc1Span](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipe);
                                  for (const GpuBc1ProjectParams& p : bc1Span) {
                                      c.commands().pushConstants(p);
                                      const std::uint32_t bx = p.width / 4U;
                                      const std::uint32_t by = p.height / 4U;
                                      c.commands().dispatch((bx + 7U) / 8U, (by + 7U) / 8U, 1U);
                                  }
                              });
    pass.read(g.dLatF, rg::Access::StorageRead, kCompute);
    g.dLatQ = pass.write(g.dLatQ, rg::Access::StorageWrite, kCompute);
    g.dBc1 = pass.write(g.dBc1, rg::Access::StorageWrite, kCompute);
}

struct StepScratch {
    std::vector<GpuTrainParams> train;
    std::vector<GpuAdamWeightsParams> adamW;
    std::vector<GpuAdamLatentsParams> adamL;
};

void recordTrainStep(rg::RenderGraph& graph, const TrainChunkContext& ctx,
                     const TrainAddresses& addr, std::uint32_t step, TrainChunkGraph& g,
                     AdamState& state, StepScratch& scratch) {
    const TrainSchedule& s = *ctx.sched;
    const EncodeOptions& opts = *ctx.opts;
    const bool inWarmup = step < ctx.warmupEnd;
    const bool inFreeze = step >= ctx.qatEnd;
    const bool qatTick =
        !inWarmup && !inFreeze && ((step == ctx.warmupEnd) || ((step - ctx.warmupEnd) % 4U == 0U));
    if (qatTick || (inFreeze && !state.projectedFinal)) {
        recordProjectPass(graph, ctx.impl->bc1Project, ctx.bc1Params, g);
        state.projectedFinal = state.projectedFinal || inFreeze;
    }

    const std::uint32_t flags = (s.useFullGrid ? kTrainFlagFullGrid : 0U) |
                                (inWarmup ? kTrainFlagInjectNoise : 0U) |
                                (inFreeze ? kTrainFlagFreezeLatents : 0U);
    scratch.train.push_back(GpuTrainParams{.layout = addr.layout,
                                           .targetPixels = addr.target,
                                           .latentRead = addr.latQ,
                                           .latentGrad = addr.latG,
                                           .weights = addr.w,
                                           .partialWeightGrads = addr.partial,
                                           .stepSeed = opts.seed + (step * 1664525U),
                                           .batchGroups = s.batchGroups,
                                           .samplesPerThread = s.samplesPerThread,
                                           .flags = flags});
    {
        const rhi::PipelineHandle pipe = ctx.impl->trainStep;
        const GpuTrainParams* ptr = &scratch.train.back();
        const std::uint32_t groups = s.batchGroups;
        auto pass = graph.addPass("tsnc_train", rhi::QueueType::Graphics,
                                  [pipe, ptr, groups](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipe);
                                      c.commands().pushConstants(*ptr);
                                      c.commands().dispatch(groups, 1U, 1U);
                                  });
        pass.read(g.dL, rg::Access::StorageRead, kCompute);
        pass.read(g.dT, rg::Access::StorageRead, kCompute);
        pass.read(g.dLatQ, rg::Access::StorageRead, kCompute);
        pass.read(g.dW, rg::Access::StorageRead, kCompute);
        g.dPartial = pass.write(g.dPartial, rg::Access::StorageWrite, kCompute);
        if (!inFreeze) {
            g.dLatG = pass.write(g.dLatG, rg::Access::StorageWrite, kCompute);
        }
    }

    state.beta1PowW *= 0.9F;
    state.beta2PowW *= 0.999F;
    scratch.adamW.push_back(
        GpuAdamWeightsParams{.weights = addr.w,
                             .partialWeightGrads = addr.partial,
                             .adamM = addr.wM,
                             .adamV = addr.wV,
                             .weightsFp16 = addr.wFp16,
                             .batchGroups = s.batchGroups,
                             .totalSamples = s.effectiveSamples,
                             .lr = cosineLr(opts.weightLr, 0.08F, step, opts.steps),
                             .beta1Pow = state.beta1PowW,
                             .beta2Pow = state.beta2PowW,
                             .pad = 0});
    {
        const rhi::PipelineHandle pipe = ctx.impl->adamWeights;
        const GpuAdamWeightsParams* ptr = &scratch.adamW.back();
        auto pass =
            graph.addPass("tsnc_adam_w", rhi::QueueType::Graphics, [pipe, ptr](rg::PassContext& c) {
                c.commands().bindPipeline(pipe);
                c.commands().pushConstants(*ptr);
                c.commands().dispatch((kWeightCount + 63U) / 64U, 1U, 1U);
            });
        pass.read(g.dPartial, rg::Access::StorageRead, kCompute);
        g.dW = pass.write(g.dW, rg::Access::StorageWrite, kCompute);
        g.dWM = pass.write(g.dWM, rg::Access::StorageWrite, kCompute);
        g.dWV = pass.write(g.dWV, rg::Access::StorageWrite, kCompute);
        g.dWFp16 = pass.write(g.dWFp16, rg::Access::StorageWrite, kCompute);
    }

    if (inFreeze) {
        return;
    }
    state.beta1PowL *= 0.9F;
    state.beta2PowL *= 0.999F;
    scratch.adamL.push_back(
        GpuAdamLatentsParams{.latentFloat = addr.latF,
                             .latentQuantized = addr.latQ,
                             .latentGrad = addr.latG,
                             .adamM = addr.latM,
                             .adamV = addr.latV,
                             .totalFloats = s.totalLatentFloats,
                             .copyToQuantized = inWarmup ? 1U : 0U,
                             .lr = cosineLr(opts.latentLr, 0.08F, step, std::max(ctx.qatEnd, 1U)),
                             .beta1Pow = state.beta1PowL,
                             .beta2Pow = state.beta2PowL,
                             .invGradScale = 1.0F / kLatentGradScale});
    const rhi::PipelineHandle pipe = ctx.impl->adamLatents;
    const GpuAdamLatentsParams* ptr = &scratch.adamL.back();
    const std::uint32_t totalFloats = s.totalLatentFloats;
    auto pass = graph.addPass("tsnc_adam_l", rhi::QueueType::Graphics,
                              [pipe, ptr, totalFloats](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipe);
                                  c.commands().pushConstants(*ptr);
                                  c.commands().dispatch((totalFloats + 63U) / 64U, 1U, 1U);
                              });
    g.dLatF = pass.write(g.dLatF, rg::Access::StorageWrite, kCompute);
    g.dLatG = pass.write(g.dLatG, rg::Access::StorageWrite, kCompute);
    g.dLatM = pass.write(g.dLatM, rg::Access::StorageWrite, kCompute);
    g.dLatV = pass.write(g.dLatV, rg::Access::StorageWrite, kCompute);
    if (inWarmup) {
        g.dLatQ = pass.write(g.dLatQ, rg::Access::StorageWrite, kCompute);
    }
}

Result<void> runTrainChunk(const TrainChunkContext& ctx, std::uint32_t stepBase,
                           std::uint32_t stepEnd, AdamState& state) {
    rhi::Device& device = *ctx.impl->device;
    const TrainBuffers& b = *ctx.bufs;
    const std::uint32_t count = stepEnd - stepBase;
    StepScratch scratch;
    scratch.train.reserve(count);
    scratch.adamW.reserve(count);
    scratch.adamL.reserve(count);

    rg::RenderGraph graph(&device);
    const rg::ResourceState kReadState{.access = rg::Access::StorageRead, .stages = kCompute};
    const auto imp = [&](rhi::BufferHandle h, std::string_view name) {
        return graph.importBuffer(h, rg::ImportDesc{.state = kReadState, .name = name});
    };

    TrainChunkGraph g{
        .dL = imp(b.layout, "layout"),
        .dT = imp(b.target, "target"),
        .dLatF = imp(b.latentFloat, "latent_f"),
        .dLatQ = imp(b.latentQuant, "latent_q"),
        .dLatG = imp(b.latentGrad, "latent_g"),
        .dLatM = imp(b.latentM, "latent_m"),
        .dLatV = imp(b.latentV, "latent_v"),
        .dBc1 = imp(b.bc1, "bc1_blocks"),
        .dW = imp(b.weights, "weights"),
        .dPartial = imp(b.partial, "partial_grads"),
        .dWM = imp(b.weightM, "weight_m"),
        .dWV = imp(b.weightV, "weight_v"),
        .dWFp16 = imp(b.weightsFp16, "weights_fp16"),
    };
    const TrainAddresses addr{
        .layout = device.bufferAddress(b.layout),
        .target = device.bufferAddress(b.target),
        .latF = device.bufferAddress(b.latentFloat),
        .latQ = device.bufferAddress(b.latentQuant),
        .latG = device.bufferAddress(b.latentGrad),
        .latM = device.bufferAddress(b.latentM),
        .latV = device.bufferAddress(b.latentV),
        .w = device.bufferAddress(b.weights),
        .partial = device.bufferAddress(b.partial),
        .wM = device.bufferAddress(b.weightM),
        .wV = device.bufferAddress(b.weightV),
        .wFp16 = device.bufferAddress(b.weightsFp16),
    };

    for (std::uint32_t step = stepBase; step < stepEnd; ++step) {
        recordTrainStep(graph, ctx, addr, step, g, state, scratch);
    }
    if (stepEnd == ctx.opts->steps && !state.projectedFinal) {
        recordProjectPass(graph, ctx.impl->bc1Project, ctx.bc1Params, g);
        state.projectedFinal = true;
    }

    for (const rg::BufferId id : {g.dLatF, g.dLatQ, g.dLatG, g.dLatM, g.dLatV, g.dBc1, g.dW,
                                  g.dPartial, g.dWM, g.dWV, g.dWFp16}) {
        graph.exportBuffer(id, kReadState);
    }

    if (auto r = device.beginFrame(); !r) {
        return r;
    }
    if (auto r = graph.execute(); !r) {
        return r;
    }
    return device.wait(graph.exportSyncPoint(g.dWFp16));
}

Result<TsncAsset> readbackAsset(rhi::Device& device, const TrainBuffers& b,
                                const TrainSchedule& s) {
    rg::RenderGraph graph(&device);
    const rg::ResourceState kReadState{.access = rg::Access::StorageRead, .stages = kCompute};
    const rg::BufferId dBc1 =
        graph.importBuffer(b.bc1, rg::ImportDesc{.state = kReadState, .name = "bc1_blocks"});
    const rg::BufferId dWFp16 = graph.importBuffer(
        b.weightsFp16, rg::ImportDesc{.state = kReadState, .name = "weights_fp16"});
    rg::BufferId hostBc1 = graph.importBuffer(b.rbBc1, rg::ImportDesc{.name = "rb_bc1"});
    rg::BufferId hostW = graph.importBuffer(b.rbWeights, rg::ImportDesc{.name = "rb_weights"});

    const std::uint64_t bc1Bytes = b.bc1Bytes;
    const std::uint64_t fp16Bytes = b.fp16Bytes;
    auto pass = graph.addPass(
        "tsnc_readback", rhi::QueueType::Graphics,
        [dBc1, dWFp16, hostBc1, hostW, bc1Bytes, fp16Bytes](rg::PassContext& c) {
            c.commands().copyBuffer(c.buffer(dBc1), 0, c.buffer(hostBc1), 0, bc1Bytes);
            c.commands().copyBuffer(c.buffer(dWFp16), 0, c.buffer(hostW), 0, fp16Bytes);
        });
    pass.read(dBc1, rg::Access::TransferSrc);
    pass.read(dWFp16, rg::Access::TransferSrc);
    hostBc1 = pass.write(hostBc1, rg::Access::TransferDst);
    hostW = pass.write(hostW, rg::Access::TransferDst);
    graph.exportBuffer(hostBc1, rg::ResourceState{.access = rg::Access::HostRead});
    graph.exportBuffer(hostW, rg::ResourceState{.access = rg::Access::HostRead});

    if (auto r = device.beginFrame(); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = graph.execute(); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = device.wait(graph.exportSyncPoint(hostW)); !r) {
        return std::unexpected(r.error());
    }

    TsncAsset asset{
        .width = s.layout.width, .height = s.layout.height, .channelCount = s.layout.channelCount};
    asset.latents.reserve(kMaxLatents);
    const std::span<const std::byte> bc1Mapped = device.mappedBytes(b.rbBc1);
    for (std::uint32_t k = 0; k < kMaxLatents; ++k) {
        const std::uint32_t lw = s.layout.latentWidth[k];
        const std::uint32_t lh = s.layout.latentHeight[k];
        const std::size_t bytes = (std::size_t{lw} / 4U) * (std::size_t{lh} / 4U) * 8U;
        const std::size_t byteOffset = std::size_t{s.blockOffsets[k]} * 8U;
        LatentPlane plane{.width = lw, .height = lh};
        plane.bc1Bytes.resize(bytes);
        std::memcpy(plane.bc1Bytes.data(), bc1Mapped.subspan(byteOffset, bytes).data(), bytes);
        asset.latents.push_back(std::move(plane));
    }
    std::memcpy(asset.weightsFp16.data(), device.mappedBytes(b.rbWeights).data(), b.fp16Bytes);
    return asset;
}

} // namespace

TsncCodec::TsncCodec(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TsncCodec::~TsncCodec() = default;

bool TsncCodec::supportsCooperativeMatrix() const noexcept {
    return impl_->decodeWmma.isValid();
}

Result<std::unique_ptr<TsncCodec>> TsncCodec::create(rhi::Device& device,
                                                     std::string_view shaderDirectory) {
    auto impl = std::make_unique<Impl>();
    impl->device = &device;

    const auto trainSpirv = rhi::loadSpirv(shaderDirectory, "tsnc_train");
    if (!trainSpirv) {
        return std::unexpected(trainSpirv.error());
    }
    const auto decodeSpirv = rhi::loadSpirv(shaderDirectory, "tsnc_decode");
    if (!decodeSpirv) {
        return std::unexpected(decodeSpirv.error());
    }

    const auto makePipe = [&](rhi::PipelineHandle& out, std::span<const std::uint32_t> code,
                              std::string_view entry, std::uint32_t subgroupSize,
                              std::string_view name) -> Result<void> {
        auto pipe = device.createComputePipeline(
            rhi::ComputePipelineDesc{.compute = {.spirv = code, .entryPoint = entry},
                                     .debugName = name,
                                     .requiredSubgroupSize = subgroupSize});
        if (!pipe) {
            return std::unexpected(pipe.error());
        }
        out = *pipe;
        return {};
    };

    const std::array pipeResults{
        makePipe(impl->trainStep, *trainSpirv, "tsncTrainStepMain", 0, "tsnc_train_step"),
        makePipe(impl->adamWeights, *trainSpirv, "tsncAdamWeightsMain", 0, "tsnc_adam_weights"),
        makePipe(impl->adamLatents, *trainSpirv, "tsncAdamLatentsMain", 0, "tsnc_adam_latents"),
        makePipe(impl->bc1Project, *trainSpirv, "tsncBc1ProjectMain", 0, "tsnc_bc1_project"),
        makePipe(impl->decodeFma, *decodeSpirv, "tsncDecodeFmaMain", 0, "tsnc_decode_fma"),
    };
    for (const Result<void>& r : pipeResults) {
        if (!r) {
            return std::unexpected(r.error());
        }
    }

    if (device.optionalFeatures().cooperativeMatrix) {
        const auto wmmaSpirv = rhi::loadSpirv(shaderDirectory, "tsnc_decode_wmma");
        if (!wmmaSpirv) {
            return std::unexpected(wmmaSpirv.error());
        }
        if (auto r = makePipe(impl->decodeWmma, *wmmaSpirv, "tsncDecodeWmmaMain", kWmmaSubgroupSize,
                              "tsnc_decode_wmma");
            !r) {
            return std::unexpected(r.error());
        }
    }

    auto sampler = device.createSampler(rhi::SamplerDesc{.magFilter = rhi::Filter::Linear,
                                                         .minFilter = rhi::Filter::Linear,
                                                         .mipFilter = rhi::Filter::Linear,
                                                         .addressU = rhi::AddressMode::Repeat,
                                                         .addressV = rhi::AddressMode::Repeat,
                                                         .addressW = rhi::AddressMode::Repeat,
                                                         .maxAnisotropy = 8.0F});
    if (!sampler) {
        return std::unexpected(sampler.error());
    }
    impl->repeatSampler = *sampler;
    return std::unique_ptr<TsncCodec>(new TsncCodec(std::move(impl)));
}

Result<EncodeResult> TsncCodec::encode(const TextureSetInput& input, const EncodeOptions& options) {
    const auto sched = buildSchedule(input, options);
    if (!sched) {
        return std::unexpected(sched.error());
    }

    const auto startTime = std::chrono::steady_clock::now();
    rhi::Device& device = *impl_->device;
    ScopedBuffers pool(device);

    const auto bufs = allocateTrainBuffers(pool, *sched);
    if (!bufs) {
        return std::unexpected(bufs.error());
    }
    if (auto r = uploadInitialState(device, *bufs, *sched, input, options.seed); !r) {
        return std::unexpected(r.error());
    }

    std::array<GpuBc1ProjectParams, kMaxLatents> bc1Params{};
    const std::uint64_t addrLatF = device.bufferAddress(bufs->latentFloat);
    const std::uint64_t addrLatQ = device.bufferAddress(bufs->latentQuant);
    const std::uint64_t addrBc1 = device.bufferAddress(bufs->bc1);
    for (std::uint32_t k = 0; k < kMaxLatents; ++k) {
        bc1Params[k] = {.latentFloat = addrLatF,
                        .latentQuantized = addrLatQ,
                        .bc1Blocks = addrBc1,
                        .width = sched->layout.latentWidth[k],
                        .height = sched->layout.latentHeight[k],
                        .floatOffset = sched->layout.latentFloatOffset[k],
                        .blockOffset = sched->blockOffsets[k]};
    }

    const TrainChunkContext ctx{.impl = impl_.get(),
                                .bufs = &*bufs,
                                .sched = &*sched,
                                .opts = &options,
                                .bc1Params = bc1Params,
                                .warmupEnd = (options.steps * 50U) / 100U,
                                .qatEnd = (options.steps * 85U) / 100U};
    AdamState state;
    const std::uint32_t chunk = std::max(1U, options.stepsPerSubmit);
    for (std::uint32_t stepBase = 0; stepBase < options.steps; stepBase += chunk) {
        const std::uint32_t stepEnd = std::min(stepBase + chunk, options.steps);
        if (auto r = runTrainChunk(ctx, stepBase, stepEnd, state); !r) {
            return std::unexpected(r.error());
        }
    }

    auto asset = readbackAsset(device, *bufs, *sched);
    if (!asset) {
        return std::unexpected(asset.error());
    }
    if (auto r = device.waitIdle(); !r) {
        return std::unexpected(r.error());
    }

    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    return EncodeResult{.asset = std::move(*asset), .encodeSeconds = elapsed};
}

} // namespace kagami::tsnc
