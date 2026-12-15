// SPDX-License-Identifier: Apache-2.0
// The engine denoiser (docs/rendering.md §6) for Temporal frames: dn_temporal (with the prepass
// fused in), three dn_atrous iterations and dn_stabilize (fused with remodulation), on the diffuse
// and specular signals together.
// Slow, fast and stabilized histories, moments and the instance-id guide persist in a ping-pong
// texture set; the previous frame's surfaces come from the ReSTIR DI history.

#include "history_textures.hpp"

#include <array>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::array<std::uint32_t, 3> kAtrousSteps{1, 2, 4};

constexpr std::array<std::string_view, kDenoiserTextureCount> kTextureNames{
    "dn_slow_diffuse",    "dn_slow_specular", "dn_fast", "dn_stable_diffuse",
    "dn_stable_specular", "dn_moments",       "dn_guide"};

using Pair = std::array<rg::TextureId, 2>; ///< diffuse, specular

[[nodiscard]] gpu::DenoisePair pairSlots(const rg::PassContext& c, const Pair& p) {
    return {storageSlot(c, p[0]), storageSlot(c, p[1])};
}

[[nodiscard]] Pair pairAt(const std::array<rg::TextureId, kDenoiserTextureCount>& set,
                          std::size_t diffuse) {
    return {set.at(diffuse), set.at(diffuse + 1)};
}

void read(rg::PassBuilder& pass, const Pair& p) {
    for (const rg::TextureId t : p) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
}

void write(rg::PassBuilder& pass, std::array<rg::TextureId, kDenoiserTextureCount>& set,
           std::size_t diffuse) {
    for (std::size_t i = diffuse; i < diffuse + 2; ++i) {
        set.at(i) = pass.write(set.at(i), rg::Access::StorageWrite, kCompute);
    }
}

void write(rg::PassBuilder& pass, Pair& p) {
    for (rg::TextureId& t : p) {
        t = pass.write(t, rg::Access::StorageWrite, kCompute);
    }
}

} // namespace

Result<void> Renderer::Impl::ensureDenoiser(platform::Extent extent) {
    if (denoiser[0][0].texture.isValid() && denoiserExtent.width == extent.width &&
        denoiserExtent.height == extent.height) {
        return {};
    }
    denoiserValid = false;
    denoiserExtent = {};
    bool retired = false;
    for (auto& set : denoiser) {
        retired = retireHistoryTextures(*device, set) || retired;
    }
    if (auto drained = drainRetired(*device, retired); !drained) {
        return drained;
    }
    auto next = allocateHistoryTextures<2 * kDenoiserTextureCount>(*device, [&](std::size_t i) {
        const auto index = i % kDenoiserTextureCount;
        return rhi::TextureDesc{
            .width = extent.width,
            .height = extent.height,
            .format = index == kDnGuide ? rhi::Format::R32Uint : rhi::Format::Rgba16Float,
            // Readback::Denoiser copies the fast history.
            .usage = index == kDnFast ? rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc
                                      : rhi::TextureUsage::Storage,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = kTextureNames.at(index)};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    for (std::size_t i = 0; i < next->size(); ++i) {
        denoiser.at(i / kDenoiserTextureCount).at(i % kDenoiserTextureCount) = next->at(i);
    }
    denoiserExtent = extent;
    return {};
}

void Renderer::Impl::declareDenoiser(bool reset) {
    auto& previous = ids.denoiserIn;
    auto& next = ids.denoiserOut;
    for (std::size_t i = 0; i < kDenoiserTextureCount; ++i) {
        const auto import = [&](const HistoryTexture& h) {
            return graph.importTexture(
                h.texture, rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{},
                                          .name = kTextureNames.at(i)});
        };
        previous.at(i) = import(denoiser.at(historyParity).at(i));
        next.at(i) = import(denoiser.at(1 - historyParity).at(i));
    }
    // Readback::Denoiser copies dn_temporal's output from the first pair.
    const rhi::TextureUsage usage =
        has(frameReadbacks, Readback::Denoiser)
            ? rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc
            : rhi::TextureUsage::Storage;
    const auto createPair = [&](std::string_view diffuse, std::string_view specular) {
        return Pair{createTarget(rhi::Format::Rgba16Float, usage, diffuse),
                    createTarget(rhi::Format::Rgba16Float, usage, specular)};
    };
    ids.dnScratch = {createPair("dn_atrous_a_diffuse", "dn_atrous_a_specular"),
                     createPair("dn_atrous_b_diffuse", "dn_atrous_b_specular")};
    const std::uint32_t resetFlag = reset ? 1U : 0U;
    const auto readGuides = [&](rg::PassBuilder& pass) {
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : ids.gbuffer) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
    };

    {
        auto pass = graph.addPass(
            "dn_temporal", rhi::QueueType::Graphics, [this, resetFlag](rg::PassContext& c) {
                const auto& in = ids.denoiserIn;
                const auto& out = ids.denoiserOut;
                c.commands().bindPipeline(pipelines.dnTemporal);
                c.commands().pushConstants(gpu::DenoiseTemporalParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .visibility = storageSlot(c, ids.visibility),
                    .motion = storageSlot(c, ids.motion),
                    .guide = storageSlot(c, in[kDnGuide]),
                    .guideOut = storageSlot(c, out[kDnGuide]),
                    .reset = resetFlag,
                    .input = pairSlots(c, {ids.signals[0], ids.signals[1]}),
                    .slowIn = pairSlots(c, pairAt(in, kDnSlowDiffuse)),
                    .slowOut = pairSlots(c, pairAt(out, kDnSlowDiffuse)),
                    .fastIn = storageSlot(c, in[kDnFast]),
                    .fastOut = storageSlot(c, out[kDnFast]),
                    .momentsIn = storageSlot(c, in[kDnMoments]),
                    .momentsOut = storageSlot(c, out[kDnMoments]),
                    .filtered = pairSlots(c, ids.dnScratch[0]),
                    .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
                    .stableIn = pairSlots(c, pairAt(in, kDnStableDiffuse)),
                    .stableOut = pairSlots(c, pairAt(out, kDnStableDiffuse))});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        for (const rg::TextureId t : {ids.visibility, ids.motion, previous[kDnGuide],
                                      previous[kDnFast], previous[kDnMoments]}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        read(pass, {ids.signals[0], ids.signals[1]});
        next[kDnGuide] = pass.write(next[kDnGuide], rg::Access::StorageWrite, kCompute);
        read(pass, pairAt(previous, kDnSlowDiffuse));
        read(pass, pairAt(previous, kDnStableDiffuse));
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        write(pass, next, kDnSlowDiffuse);
        write(pass, next, kDnStableDiffuse);
        next[kDnFast] = pass.write(next[kDnFast], rg::Access::StorageWrite, kCompute);
        next[kDnMoments] = pass.write(next[kDnMoments], rg::Access::StorageWrite, kCompute);
        write(pass, ids.dnScratch[0]);
    }
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareDenoiserReadback();
    }
    for (std::size_t i = 0; i < kAtrousSteps.size(); ++i) {
        const std::size_t source = i % 2;
        const std::uint32_t step = kAtrousSteps.at(i);
        auto pass = graph.addPass(
            "dn_atrous", rhi::QueueType::Graphics, [this, source, step](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.dnAtrous);
                c.commands().pushConstants(
                    gpu::DenoiseAtrousParams{.frame = frameAddress,
                                             .gbuffer = gbufferSlots(c),
                                             .fast = storageSlot(c, ids.denoiserOut[kDnFast]),
                                             .source = pairSlots(c, ids.dnScratch.at(source)),
                                             .target = pairSlots(c, ids.dnScratch.at(1 - source)),
                                             .step = step,
                                             .padding = 0});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        pass.read(next[kDnFast], rg::Access::StorageRead, kCompute);
        read(pass, ids.dnScratch.at(source));
        write(pass, ids.dnScratch.at(1 - source));
    }
    constexpr std::size_t kFiltered = kAtrousSteps.size() % 2;
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareFilteredReadback(kFiltered);
    }
    {
        auto pass =
            graph.addPass("dn_stabilize", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.dnStabilize);
                c.commands().pushConstants(gpu::DenoiseStabilizeParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .signals = signalSlots(c),
                    .fast = storageSlot(c, ids.denoiserOut[kDnFast]),
                    .filtered = pairSlots(c, ids.dnScratch[kFiltered]),
                    .stable = pairSlots(c, pairAt(ids.denoiserOut, kDnStableDiffuse)),
                    .radiance = storageSlot(c, ids.radiance)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        pass.read(next[kDnFast], rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : {ids.signals[2], ids.signals[3], ids.signals[4]}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        read(pass, ids.dnScratch[kFiltered]);
        write(pass, next, kDnStableDiffuse); // read-modify-write: reprojected by dn_temporal
        readSky(pass);
        readFog(pass);
        ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
    }
    for (std::size_t i = 0; i < kDenoiserTextureCount; ++i) {
        graph.exportTexture(previous.at(i), kComputeRead);
        graph.exportTexture(next.at(i), kComputeRead);
    }
}

} // namespace kagami::renderer
