// SPDX-License-Identifier: Apache-2.0
// The engine denoiser (docs/rendering.md §6) for Temporal frames: dn_temporal (with the prepass
// fused in), five dn_atrous iterations, seven after a reset, and dn_compose (remodulation),
// on the diffuse, specular and direct signals together.
// Slow and fast histories, moments and the instance-id guide persist in a ping-pong texture set;
// the previous frame's surfaces come from the ReSTIR DI history.

#include "history_textures.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
// The wide steps leave the direct signal and mirrors alone. Their number is even, so the scratch
// set that receives the last one already holds those of the last narrow step.
constexpr std::array<std::uint32_t, 7> kAtrousSteps{1, 2, 4, 8, 16, 32, 64};
constexpr std::size_t kNarrowSteps = 3;
constexpr std::size_t kSteadySteps = 5;
static_assert((kSteadySteps - kNarrowSteps) % 2 == 0);
static_assert((kAtrousSteps.size() - kSteadySteps) % 2 == 0);
// The steps past kSteadySteps run only after the filters restart, when one GI ray per pixel leaves
// blotches wider than the others reach. They act fully for kWarmFrames, then fade out until
// kDenoiserWarmFrames, so that no blotch returns at once.
constexpr std::uint32_t kWarmFrames = 16;
// Wide steps up to kSteadySteps also take the specular light of smooth surfaces that reflect a
// mirror while its relative deviation exceeds kSmoothNoise. Not in the first kSmoothWarmFrames:
// every pixel is that noisy then, and the reflections of small lamps would smear into each other.
constexpr float kSmoothNoise = 0.5F;
constexpr std::uint32_t kSmoothWarmFrames = 4;
// Without moving instances no ray marks a pixel and dn_dynamic only decays the ages, which reach
// 0 within kDynamicFrames (common/signals.slang, 8) frames; one more writes the other ping-pong
// texture. After that both hold 0 and dn_dynamic is skipped.
constexpr std::uint32_t kDynamicQuietFrames = 10;

constexpr std::array<std::string_view, kDenoiserTextureCount> kTextureNames{
    "dn_slow_diffuse", "dn_slow_specular", "dn_slow_direct", "dn_fast",  "dn_moments",
    "dn_direct",       "dn_change",        "dn_direction",   "dn_guide", "dn_dynamic"};

/// Diffuse, specular, direct and, on a lighting grid only, where the direct light comes from.
using Signals = std::array<rg::TextureId, 4>;

[[nodiscard]] gpu::DenoiseSignals signalSet(const rg::PassContext& c, const Signals& s) {
    return {storageSlot(c, s[0]), storageSlot(c, s[1]), storageSlot(c, s[2]),
            s[3].isValid() ? storageSlot(c, s[3]) : gpu::kNoSignal};
}

[[nodiscard]] Signals slowOf(const std::array<rg::TextureId, kDenoiserTextureCount>& set) {
    return {set[kDnSlow], set[kDnSlow + 1], set[kDnSlow + 2], set[kDnDirection]};
}

/// The lighting passes' output (gpu::SignalSlots order).
[[nodiscard]] Signals inputOf(const FrameIds& ids) {
    return {ids.signals[0], ids.signals[1], ids.signals[5], ids.signals[6]};
}

void read(rg::PassBuilder& pass, std::span<const rg::TextureId> textures) {
    for (const rg::TextureId t : textures) {
        if (t.isValid()) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
    }
}

void write(rg::PassBuilder& pass, std::span<rg::TextureId> textures) {
    for (rg::TextureId& t : textures) {
        if (t.isValid()) {
            t = pass.write(t, rg::Access::StorageWrite, kCompute);
        }
    }
}

[[nodiscard]] rhi::TextureDesc historyDesc(std::size_t index, platform::Extent extent,
                                           std::uint32_t lightingDivisor) {
    rhi::Format format = rhi::Format::Rgba16Float;
    if (index == kDnGuide) {
        format = rhi::Format::R32Uint;
    } else if (index == kDnDynamic) {
        format = rhi::Format::R8Unorm;
    }
    const std::uint32_t edge = index == kDnChange ? 8 : 1;
    const bool absent = index == kDnDirection && lightingDivisor == 1;
    return rhi::TextureDesc{.width = absent ? 1 : (extent.width + edge - 1) / edge,
                            .height = absent ? 1 : (extent.height + edge - 1) / edge,
                            .format = format,
                            // Readback::Denoiser copies the fast history.
                            .usage = index == kDnFast ? rhi::TextureUsage::Storage |
                                                            rhi::TextureUsage::TransferSrc
                                                      : rhi::TextureUsage::Storage,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = kTextureNames.at(index),
                            // seenLight reads them on the compute queue too.
                            .concurrent = lightingDivisor > 1 && index <= kDnSlow + 2};
}

} // namespace

Result<void> Renderer::Impl::ensureDenoiser(platform::Extent extent) {
    const bool filters = denoiser[0][kDnSlow].texture.isValid();
    if (denoiser[0][kDnDynamic].texture.isValid() && filters != reconstructs) {
        return {};
    }
    bool retired = false;
    for (auto& set : denoiser) {
        retired = retireHistoryTextures(*device, set) || retired;
    }
    if (auto drained = drainRetired(*device, retired); !drained) {
        return drained;
    }
    denoiserValid = false;
    const auto describe = [&](std::size_t index) {
        return historyDesc(index, extent, lightingDivisor);
    };
    if (reconstructs) {
        constexpr std::size_t kCount = kDenoiserTextureCount - kDnGuide;
        auto next = allocateHistoryTextures<2 * kCount>(
            *device, [&](std::size_t i) { return describe(kDnGuide + (i % kCount)); });
        if (!next) {
            return std::unexpected(next.error());
        }
        for (std::size_t i = 0; i < next->size(); ++i) {
            denoiser.at(i / kCount).at(kDnGuide + (i % kCount)) = next->at(i);
        }
        return {};
    }
    auto next = allocateHistoryTextures<2 * kDenoiserTextureCount>(
        *device, [&](std::size_t i) { return describe(i % kDenoiserTextureCount); });
    if (!next) {
        return std::unexpected(next.error());
    }
    if (auto samples = ensurePixelSamples(specularSamples, "specular_samples"); !samples) {
        retireHistoryTextures(*device, *next);
        return samples;
    }
    for (std::size_t i = 0; i < next->size(); ++i) {
        denoiser.at(i / kDenoiserTextureCount).at(i % kDenoiserTextureCount) = next->at(i);
    }
    return {};
}

void Renderer::Impl::importDenoiser() {
    for (std::size_t i = reconstructs ? kDnGuide : 0; i < kDenoiserTextureCount; ++i) {
        const auto import = [&](const HistoryTexture& h) {
            return graph.importTexture(
                h.texture, rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{},
                                          .name = kTextureNames.at(i)});
        };
        ids.denoiserIn.at(i) = import(denoiser.at(historyParity).at(i));
        ids.denoiserOut.at(i) = import(denoiser.at(1 - historyParity).at(i));
    }
    dynamicAgeValid = denoiserValid && framesSinceMoving < kDynamicQuietFrames;
}

void Renderer::Impl::readGuides(rg::PassBuilder& pass) const {
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : ids.gbuffer) {
        if (t.isValid()) { // The whole frame has fewer of them beside a lighting grid.
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
    }
}

void Renderer::Impl::declareAtrous(rg::TextureId guide) {
    const std::size_t steps =
        framesSinceReset < kDenoiserWarmFrames ? kAtrousSteps.size() : kSteadySteps;
    const float warm = std::min(static_cast<float>(kDenoiserWarmFrames - framesSinceReset) /
                                    static_cast<float>(kDenoiserWarmFrames - kWarmFrames),
                                1.0F);
    for (std::size_t i = 0; i < steps; ++i) {
        const std::size_t source = i % 2;
        const std::uint32_t step = kAtrousSteps.at(i);
        const bool wide = i >= kNarrowSteps;
        const float strength = i < kSteadySteps ? 1.0F : warm;
        const float smoothNoise = i < kSteadySteps && framesSinceReset >= kSmoothWarmFrames
                                      ? kSmoothNoise
                                      : std::numeric_limits<float>::max();
        auto pass = addLightingPass(
            wide ? "dn_atrous_wide" : "dn_atrous",
            [this, guide, source, step, wide, strength, smoothNoise](rg::PassContext& c) {
                c.commands().bindPipeline(wide ? pipelines.dnAtrousWide : pipelines.dnAtrous);
                const auto bind = [&](const Signals& set) {
                    return wide ? gpu::DenoiseSignals{.diffuse = storageSlot(c, set[0]),
                                                      .specular = storageSlot(c, set[1])}
                                : signalSet(c, set);
                };
                c.commands().pushConstants(
                    gpu::DenoiseAtrousParams{.frame = frameAddress,
                                             .guide = storageSlot(c, guide),
                                             .source = bind(ids.dnScratch.at(source)),
                                             .target = bind(ids.dnScratch.at(1 - source)),
                                             .step = step,
                                             .strength = strength,
                                             .smoothNoise = smoothNoise,
                                             .marks = device->bufferAddress(c.buffer(ids.marks))});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(guide, rg::Access::StorageRead, kCompute);
        if (wide) {
            pass.read(ids.marks, rg::Access::StorageRead, kCompute);
        }
        const std::size_t signals = wide ? 2 : 4;
        read(pass, std::span(ids.dnScratch.at(source)).first(signals));
        write(pass, std::span(ids.dnScratch.at(1 - source)).first(signals));
    }
}

void Renderer::Impl::declareDenoiser(bool reset) {
    declareDynamicAge(reset);
    if (reconstructs) { // The upscaler denoises.
        if (toonPass) { // toon_temporal reads the previous frame's.
            declareInstanceGuide();
        }
        declareCompose(inputOf(ids), {});
    } else {
        if (lightingDivisor > 1) {
            declareSpread(reset);
        }
        declareFilters(reset);
    }
    for (std::size_t i = reconstructs ? kDnGuide : 0; i < kDenoiserTextureCount; ++i) {
        graph.exportTexture(ids.denoiserIn.at(i), kComputeRead);
        graph.exportTexture(ids.denoiserOut.at(i), kComputeRead);
    }
}

void Renderer::Impl::declareDynamicAge(bool reset) {
    const std::uint32_t resetFlag = reset ? 1U : 0U;
    framesSinceMoving =
        reset || dynamicLighting ? 0 : std::min(framesSinceMoving + 1, kDynamicQuietFrames);
    if (framesSinceMoving < kDynamicQuietFrames) {
        // Dynamic-lighting age (docs/rendering.md §6.2): where rays met moving instances.
        auto pass = addLightingPass("dn_dynamic", [this, resetFlag](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.dnDynamic);
            c.commands().pushConstants(gpu::DenoiseDynamicParams{
                .frame = frameAddress,
                .motion = storageSlot(c, ids.motion),
                .marks = device->bufferAddress(c.buffer(ids.marks)),
                .direct = storageSlot(c, ids.signals[5]),
                .diffuse = storageSlot(c, ids.signals[0]),
                .directHistory = reconstructs ? gpu::kNoDirectHistory
                                              : storageSlot(c, ids.denoiserIn[kDnSlow + 2]),
                .diffuseHistory =
                    reconstructs ? gpu::kNoDirectHistory : storageSlot(c, ids.denoiserIn[kDnSlow]),
                .ageIn = storageSlot(c, ids.denoiserIn[kDnDynamic]),
                .ageOut = storageSlot(c, ids.denoiserOut[kDnDynamic]),
                .reset = resetFlag});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        read(pass,
             std::array{ids.motion, ids.signals[0], ids.signals[5], ids.denoiserIn[kDnDynamic]});
        pass.read(ids.marks, rg::Access::StorageRead, kCompute);
        if (!reconstructs) {
            read(pass, std::array{ids.denoiserIn[kDnSlow], ids.denoiserIn[kDnSlow + 2]});
        }
        ids.denoiserOut[kDnDynamic] =
            pass.write(ids.denoiserOut[kDnDynamic], rg::Access::StorageWrite, kCompute);
    }
}

void Renderer::Impl::declareInstanceGuide() {
    auto pass = addLightingPass("dn_guide", [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.dnGuide);
        c.commands().pushConstants(
            gpu::DenoiseTemporalParams{.frame = frameAddress,
                                       .gbuffer = gbufferSlots(c),
                                       .guideOut = storageSlot(c, ids.denoiserOut[kDnGuide])});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    readGuides(pass);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    ids.denoiserOut[kDnGuide] =
        pass.write(ids.denoiserOut[kDnGuide], rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareSpread(bool reset) {
    const auto& diffuse = ids.denoiserIn[kDnSlow];
    const auto& specular = ids.denoiserIn[kDnSlow + 1];
    const auto& direct = ids.denoiserIn[kDnSlow + 2];
    auto pass =
        addLightingPass("dn_spread", [this, reset, diffuse, specular, direct](rg::PassContext& c) {
            constexpr std::uint32_t kTile = 32;
            c.commands().bindPipeline(pipelines.dnSpread);
            c.commands().pushConstants(gpu::DenoiseSpreadParams{
                .frame = frameAddress,
                .visibility = storageSlot(c, ids.visibility),
                .normals = gbufferSlots(c).normal,
                .geometric = gbufferSlots(c).geometric,
                .diffuse = storageSlot(c, ids.signals[0]),
                .specular = storageSlot(c, ids.signals[1]),
                .direct = storageSlot(c, ids.signals[5]),
                .direction = storageSlot(c, ids.signals[6]),
                .motion = storageSlot(c, ids.motion),
                .slowDiffuse = reset ? gpu::kNoSignal : storageSlot(c, diffuse),
                .slowSpecular = reset ? gpu::kNoSignal : storageSlot(c, specular),
                .slowDirect = reset ? gpu::kNoSignal : storageSlot(c, direct)});
            // One more, as the tiles start up to one before the image.
            c.commands().dispatch((groups[0] * 8 / kTile) + 2, (groups[1] * 8 / kTile) + 2, 1);
        });
    readGuides(pass);
    read(pass, std::array{ids.visibility, ids.motion});
    if (!reset) {
        read(pass, std::array{diffuse, specular, direct});
    }
    for (rg::TextureId* t :
         {ids.signals.data(), &ids.signals[1], &ids.signals[5], &ids.signals[6]}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
}

void Renderer::Impl::declareFilters(bool reset) {
    auto& previous = ids.denoiserIn;
    auto& next = ids.denoiserOut;
    // Readback::Denoiser copies dn_temporal's output from the first pair.
    const rhi::TextureUsage usage =
        has(frameReadbacks, Readback::Denoiser)
            ? rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc
            : rhi::TextureUsage::Storage;
    const auto createSignals = [&](std::string_view diffuse, std::string_view specular,
                                   std::string_view direct, std::string_view direction) {
        return Signals{createTarget(rhi::Format::Rgba16Float, usage, diffuse),
                       createTarget(rhi::Format::Rgba16Float, usage, specular),
                       createTarget(rhi::Format::Rgba16Float, usage, direct),
                       lightingDivisor > 1
                           ? createTarget(rhi::Format::Rgba16Float, usage, direction)
                           : rg::TextureId{}};
    };
    ids.dnScratch = {createSignals("dn_atrous_a_diffuse", "dn_atrous_a_specular",
                                   "dn_atrous_a_direct", "dn_atrous_a_direction"),
                     createSignals("dn_atrous_b_diffuse", "dn_atrous_b_specular",
                                   "dn_atrous_b_direct", "dn_atrous_b_direction")};
    rg::TextureId guide =
        createTarget(rhi::Format::Rg32Uint, rhi::TextureUsage::Storage, "dn_filter_guide");
    const std::uint32_t resetFlag = reset ? 1U : 0U;
    {
        auto pass = addLightingPass("dn_temporal", [this, resetFlag, guide](rg::PassContext& c) {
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
                .input = signalSet(c, inputOf(ids)),
                .slowIn = signalSet(c, slowOf(in)),
                .slowOut = signalSet(c, slowOf(out)),
                .fastIn = storageSlot(c, in[kDnFast]),
                .fastOut = storageSlot(c, out[kDnFast]),
                .filterGuide = storageSlot(c, guide),
                .momentsIn = storageSlot(c, in[kDnMoments]),
                .momentsOut = storageSlot(c, out[kDnMoments]),
                .filtered = signalSet(c, ids.dnScratch[0]),
                .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
                .dynamic = storageSlot(c, out[kDnDynamic]),
                .directIn = storageSlot(c, in[kDnDirect]),
                .directOut = storageSlot(c, out[kDnDirect]),
                .changeIn = storageSlot(c, in[kDnChange]),
                .changeOut = storageSlot(c, out[kDnChange]),
                .imageMotion = storageSlot(c, ids.imageMotion),
                .diffuseAlbedo = storageSlot(c, ids.signals[2]),
                .specularAlbedo = storageSlot(c, ids.signals[3]),
                .reactive = storageSlot(c, ids.reactive),
                .marks = device->bufferAddress(c.buffer(ids.marks))});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        readGuides(pass);
        read(pass, std::array{ids.visibility, ids.signals[2], ids.signals[3], ids.imageMotion,
                              ids.reactive, next[kDnDynamic]});
        ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
        pass.read(ids.marks, rg::Access::StorageRead, kCompute);
        read(pass, inputOf(ids));
        read(pass, std::span(previous).first(kDnDynamic));
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        write(pass, std::span(next).first(kDnDynamic));
        write(pass, ids.dnScratch[0]);
        guide = pass.write(guide, rg::Access::StorageWrite, kCompute);
    }
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareDenoiserReadback();
    }
    declareAtrous(guide);
    constexpr std::size_t kFiltered = kSteadySteps % 2;
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareFilteredReadback(kFiltered);
    }
    if (lightingDivisor > 1) {
        swapGrids();
        declareSpecularGather(ids.dnScratch[kFiltered], reset);
        swapGrids();
    }
    declareCompose(ids.dnScratch[kFiltered], guide);
}

void Renderer::Impl::declareCompose(const std::array<rg::TextureId, 4>& filtered,
                                    rg::TextureId guide) {
    swapGrids(); // Back to every pixel of the frame.
    const bool sparse = lightingDivisor > 1;
    const bool shafts = fog.shaftSuns + fog.shaftMirrors > 0;
    const bool blocks = neural();
    auto pass = graph.addPass(
        "dn_compose", rhi::QueueType::Graphics,
        [this, filtered, guide, sparse, shafts, blocks](rg::PassContext& c) {
            c.commands().bindPipeline(sparse ? pipelines.dnComposeSparse : pipelines.dnCompose);
            gpu::DenoiseComposeParams params{
                .frame = frameAddress,
                .gbuffer = gbufferSlots(c),
                .signals = signalSlots(c),
                .filtered = signalSet(c, filtered),
                .shafts = shafts ? device->bufferAddress(c.buffer(ids.shafts)) : 0,
                .dynamic = storageSlot(c, ids.denoiserOut[kDnDynamic]),
                .radiance = storageSlot(c, ids.radiance),
                .blockLights = blocks ? device->bufferAddress(c.buffer(ids.blockLights)) : 0};
            if (sparse) {
                params.lighting = otherGrid.address;
                params.guide = storageSlot(c, guide);
                params.divisor = lightingDivisor;
                params.samples = storageSlot(c, ids.specularSamples.out);
                params.motion = storageSlot(c, ids.motion);
                params.litMotion = storageSlot(c, otherGrid.motion);
                params.maxRadiance = radianceFormat == rhi::Format::Rgba16Float
                                         ? 65504.0F
                                         : std::numeric_limits<float>::max();
            }
            c.commands().pushConstants(params);
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    if (shafts) {
        pass.read(ids.shafts, rg::Access::StorageRead, kCompute);
    }
    if (blocks) {
        pass.read(ids.blockLights, rg::Access::StorageRead, kCompute);
    }
    readGuides(pass);
    for (const rg::TextureId t :
         {ids.signals[2], ids.signals[3], ids.signals[4], ids.denoiserOut[kDnDynamic]}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    read(pass, filtered);
    if (sparse) {
        pass.read(guide, rg::Access::StorageRead, kCompute);
        read(pass, std::array{otherGrid.motion, ids.visibility, ids.specularSamples.out});
        ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
    }
    readSky(pass);
    readFog(pass);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
    if (sparse) {
        graph.exportTexture(ids.specularSamples.in, kComputeRead);
        graph.exportTexture(ids.specularSamples.out, kComputeRead);
    }
}

Result<void> Renderer::Impl::prepareFrameHistories(const FrameDesc& frame) {
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    if (targetExtents != TargetExtents{.internal = allocExtent,
                                       .native = nativeExtent,
                                       .lighting = lightingAlloc()}) {
        if (auto r = releaseExtentTargets(); !r) {
            return r;
        }
    }
    if (upscaled) {
        if (auto r = ensureUpscalerHistory(); !r) {
            return r;
        }
    }
    if (isSolidView(frame.view)) {
        refracting = false;
        return {};
    }
    if (auto r = ensureHistory(lightingAlloc(), temporal); !r) {
        return r;
    }
    refracting = std::ranges::any_of(translucentDraws, std::not_fn(&TranslucentDraw::blend));
    if (refracting && !neural()) {
        if (auto r = ensureTranslucentHistory(lightingAlloc()); !r) {
            return r;
        }
    }
    if (toonPass) {
        if (auto r = ensureToonHistory(allocExtent); !r) {
            return r;
        }
    }
    return {};
}

} // namespace kagami::renderer
