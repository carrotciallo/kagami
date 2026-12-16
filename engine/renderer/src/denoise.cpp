// SPDX-License-Identifier: Apache-2.0
// The engine denoiser (docs/rendering.md §6) for Temporal frames: dn_temporal (with the prepass
// fused in), five dn_atrous iterations (the last two diffuse only) and dn_stabilize (fused with
// remodulation), on the diffuse and specular signals together.
// Slow, fast and stabilized histories, moments and the instance-id guide persist in a ping-pong
// texture set; the previous frame's surfaces come from the ReSTIR DI history.

#include "history_textures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::array<std::uint32_t, 5> kAtrousSteps{1, 2, 4, 8, 16};
// Without moving instances no ray marks a pixel and dn_dynamic only decays the ages, which reach
// 0 within kDynamicFrames (denoise.slang, 8) frames; one more writes the other ping-pong texture.
// After that both hold 0 and dn_dynamic is skipped.
constexpr std::uint32_t kDynamicQuietFrames = 10;

constexpr std::array<std::string_view, kDenoiserTextureCount> kTextureNames{
    "dn_slow_diffuse",    "dn_slow_specular", "dn_fast",  "dn_stable_diffuse",
    "dn_stable_specular", "dn_moments",       "dn_guide", "dn_dynamic"};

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
        rhi::Format format = rhi::Format::Rgba16Float;
        if (index == kDnGuide) {
            format = rhi::Format::R32Uint;
        } else if (index == kDnDynamic) {
            format = rhi::Format::R8Unorm;
        }
        return rhi::TextureDesc{.width = extent.width,
                                .height = extent.height,
                                .format = format,
                                // Readback::Denoiser copies the fast history.
                                .usage = index == kDnFast ? rhi::TextureUsage::Storage |
                                                                rhi::TextureUsage::TransferSrc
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

    framesSinceMoving =
        reset || movingInstances ? 0 : std::min(framesSinceMoving + 1, kDynamicQuietFrames);
    if (framesSinceMoving < kDynamicQuietFrames) {
        // Dynamic-lighting age (docs/rendering.md §6.2): where rays met moving instances.
        auto pass = graph.addPass(
            "dn_dynamic", rhi::QueueType::Graphics, [this, resetFlag](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.dnDynamic);
                c.commands().pushConstants(
                    gpu::DenoiseDynamicParams{.frame = frameAddress,
                                              .motion = storageSlot(c, ids.motion),
                                              .emission = storageSlot(c, ids.signals[4]),
                                              .ageIn = storageSlot(c, ids.denoiserIn[kDnDynamic]),
                                              .ageOut = storageSlot(c, ids.denoiserOut[kDnDynamic]),
                                              .reset = resetFlag});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : {ids.motion, ids.signals[4], previous[kDnDynamic]}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        next[kDnDynamic] = pass.write(next[kDnDynamic], rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "dn_temporal", rhi::QueueType::Graphics, [this, resetFlag](rg::PassContext& c) {
                const auto& in = ids.denoiserIn;
                const auto& out = ids.denoiserOut;
                c.commands().bindPipeline(pipelines.dnTemporal);
                c.commands().pushConstants(gpu::DenoiseTemporalParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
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
                    .stableOut = pairSlots(c, pairAt(out, kDnStableDiffuse)),
                    .dynamic = storageSlot(c, out[kDnDynamic])});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        for (const rg::TextureId t :
             {ids.visibility, ids.motion, next[kDnDynamic], previous[kDnGuide], previous[kDnFast],
              previous[kDnMoments]}) {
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

Result<void> Renderer::Impl::prepareFrameHistories(const FrameDesc& frame) {
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    if (auto r = ensureHistory(allocExtent, temporal); !r) {
        return r;
    }
    refracting = std::ranges::any_of(translucentDraws, std::not_fn(&TranslucentDraw::blend));
    if (refracting) {
        if (auto r = ensureTranslucentHistory(allocExtent); !r) {
            return r;
        }
    }
    if (!rrRequested) {
        rrActive = false;
        return {};
    }
    if (rrExtent.width != 0 &&
        (rrExtent.width != frameExtent.width || rrExtent.height != frameExtent.height)) {
        if (auto result = device->resetRayReconstruction(); !result) {
            return result;
        }
        rrActive = false;
    }
    rrExtent = frameExtent;
    return {};
}

void Renderer::Impl::declareRayReconstruction(const CameraDesc& camera, bool reset) {
    if (!rrRequested) {
        return;
    }
    reset = reset || !rrActive || !diHistoryValid;
    rrActive = false;
    using Usage = rhi::TextureUsage;
    using rg::Access;
    const auto usage = Usage::Storage | Usage::Sampled;
    auto color = createTarget(rhi::Format::Rgba32Float, usage, "rr_color");
    auto depth = createTarget(rhi::Format::R32Float, usage, "rr_linear_depth");
    auto output = createTarget(rhi::Format::Rgba32Float, Usage::Storage, "rr_output");
    const auto position = ids.gbuffer[0];
    const auto normal = ids.gbuffer[1];
    const auto motion = ids.motion;
    const auto diffuse = ids.signals[2];
    const auto specular = ids.signals[3];
    {
        auto pass =
            graph.addPass("rr_pack", rhi::QueueType::Graphics,
                          [this, color, depth, position](rg::PassContext& c) {
                              c.commands().bindPipeline(pipelines.rrPack);
                              c.commands().pushConstants(gpu::DenoiseStabilizeParams{
                                  .frame = frameAddress,
                                  .gbuffer = {.position = storageSlot(c, position)},
                                  .signals = signalSlots(c),
                                  .filtered = {storageSlot(c, color), storageSlot(c, depth)}});
                              c.commands().dispatch(groups[0], groups[1], 1);
                          });
        pass.read(ids.scene, Access::StorageRead, kCompute);
        pass.read(position, Access::StorageRead, kCompute);
        for (const auto signal : ids.signals) {
            pass.read(signal, Access::StorageRead, kCompute);
        }
        color = pass.write(color, Access::StorageWrite, kCompute);
        depth = pass.write(depth, Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "rr_evaluate", rhi::QueueType::Graphics,
            [this, color, depth, motion, output, &camera, reset](rg::PassContext& c) {
                const Mat4 worldToView = makeViewMatrix(camera.rotation, {});
                const float aspect =
                    static_cast<float>(frameExtent.width) / static_cast<float>(frameExtent.height);
                const Mat4 projection =
                    makeInfiniteReverseZPerspective(camera.verticalFov, aspect, camera.nearPlane);
                rrActive = c.commands().tryRayReconstruction(
                    {.color = c.texture(color),
                     .diffuseAlbedo = c.texture(ids.signals[2]),
                     .specularAlbedo = c.texture(ids.signals[3]),
                     .normalRoughness = c.texture(ids.gbuffer[1]),
                     .depth = c.texture(depth),
                     .motion = c.texture(motion),
                     .output = c.texture(output),
                     .worldToView = std::bit_cast<std::array<float, 16>>(worldToView),
                     .viewToClip = std::bit_cast<std::array<float, 16>>(projection),
                     .jitterX = jitter.x,
                     .jitterY = jitter.y,
                     .preExposure = 1.0F / (1.2F * std::exp2(autoExposure.frameEv100)),
                     .reset = reset});
            });
        for (const auto input : {color, diffuse, specular, normal, depth, motion}) {
            pass.read(input, Access::SampledRead, kCompute);
        }
        output = pass.write(output, Access::StorageWrite, kCompute);
    }
    // Keep native radiance for sky pixels and for a failed evaluation.
    auto pass = graph.addPass(
        "rr_compose", rhi::QueueType::Graphics, [this, position, output](rg::PassContext& c) {
            if (!rrActive) {
                return;
            }
            c.commands().bindPipeline(pipelines.rrCompose);
            c.commands().pushConstants(
                gpu::DenoiseStabilizeParams{.frame = frameAddress,
                                            .gbuffer = {.position = storageSlot(c, position)},
                                            .filtered = {.diffuse = storageSlot(c, output)},
                                            .radiance = storageSlot(c, ids.radiance)});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(position, Access::StorageRead, kCompute);
    pass.read(output, Access::StorageRead, kCompute);
    readSky(pass);
    readFog(pass);
    ids.radiance = pass.write(ids.radiance, Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
