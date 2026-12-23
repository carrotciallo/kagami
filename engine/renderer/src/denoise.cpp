// SPDX-License-Identifier: Apache-2.0
// The engine denoiser (docs/rendering.md §6) for Temporal frames: dn_temporal (with the prepass
// fused in), five dn_atrous iterations, seven after a reset, and dn_compose (remodulation),
// on the diffuse, specular and direct signals together.
// Slow and fast histories, moments and the instance-id guide persist in a ping-pong texture set;
// the previous frame's surfaces come from the ReSTIR DI history.

#include "history_textures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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
// 0 within kDynamicFrames (denoise.slang, 8) frames; one more writes the other ping-pong texture.
// After that both hold 0 and dn_dynamic is skipped.
constexpr std::uint32_t kDynamicQuietFrames = 10;

constexpr std::array<std::string_view, kDenoiserTextureCount> kTextureNames{
    "dn_slow_diffuse", "dn_slow_specular", "dn_slow_direct", "dn_fast",
    "dn_moments",      "dn_direct",        "dn_guide",       "dn_dynamic"};

[[nodiscard]] rhi::TextureDesc denoiserHistoryDesc(platform::Extent extent, std::size_t index) {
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
}

using Signals = std::array<rg::TextureId, 3>; ///< diffuse, specular, direct

[[nodiscard]] gpu::DenoiseSignals signalSet(const rg::PassContext& c, const Signals& s) {
    return {storageSlot(c, s[0]), storageSlot(c, s[1]), storageSlot(c, s[2])};
}

[[nodiscard]] Signals slowOf(const std::array<rg::TextureId, kDenoiserTextureCount>& set) {
    return {set[kDnSlow], set[kDnSlow + 1], set[kDnSlow + 2]};
}

/// The lighting passes' output (gpu::SignalSlots order).
[[nodiscard]] Signals inputOf(const FrameIds& ids) {
    return {ids.signals[0], ids.signals[1], ids.signals[5]};
}

void read(rg::PassBuilder& pass, std::span<const rg::TextureId> textures) {
    for (const rg::TextureId t : textures) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
}

void write(rg::PassBuilder& pass, std::span<rg::TextureId> textures) {
    for (rg::TextureId& t : textures) {
        t = pass.write(t, rg::Access::StorageWrite, kCompute);
    }
}

} // namespace

Result<void> Renderer::Impl::ensureDenoiser(platform::Extent extent) {
    if (denoiser[0][0].texture.isValid()) {
        return {};
    }
    denoiserValid = false;
    auto next = allocateHistoryTextures<2 * kDenoiserTextureCount>(*device, [&](std::size_t i) {
        return denoiserHistoryDesc(extent, i % kDenoiserTextureCount);
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    for (std::size_t i = 0; i < next->size(); ++i) {
        denoiser.at(i / kDenoiserTextureCount).at(i % kDenoiserTextureCount) = next->at(i);
    }
    return {};
}

bool Renderer::Impl::requiredFitMemoryExceedsBudget(platform::Extent internal,
                                                    platform::Extent native, bool usesTaau) const {
    using F = rhi::Format;
    using U = rhi::TextureUsage;
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    const auto budget =
        device->memoryStats().categories[static_cast<std::size_t>(kCategory)].budget;
    const auto bytes = [this](const rhi::TextureDesc& desc) {
        const auto requirements = device->memoryRequirements(desc);
        return requirements ? requirements->size : std::uint64_t{0};
    };

    // Both DI reservoirs and both denoiser sets are required for every eligible Temporal frame.
    // Omit every optional history/target and unrelated live allocation: this is only a lower bound.
    std::uint64_t total =
        2 * sizeof(gpu::DiHistory) * std::uint64_t{internal.width} * internal.height;
    for (std::size_t i = 0; i < kDenoiserTextureCount; ++i) {
        total += 2 * bytes(denoiserHistoryDesc(internal, i));
    }
    if (usesTaau) {
        total += 2 * bytes(taauHistoryDesc(native));
    }

    // The transient guides, visibility, motion, three lighting inputs and three filter outputs
    // all overlap in dn_temporal, so they cannot alias. FitMemory excludes internal readbacks.
    const auto surface = [&](F format, U usage = U::Storage) {
        return bytes({.width = internal.width,
                      .height = internal.height,
                      .format = format,
                      .usage = usage,
                      .category = kCategory});
    };
    constexpr U kRaster = U::ColorAttachment | U::Storage | U::TransferSrc;
    const auto coLive = surface(F::Rgba32Float) + surface(F::Rgba16Float, U::Storage | U::Sampled) +
                        (8 * surface(F::Rgba16Float)) + surface(F::R16Float) +
                        surface(F::Rg32Uint, kRaster) + surface(F::Rg32Float, kRaster | U::Sampled);
    return total + (rhi::kFramesInFlight * coLive) > budget;
}

void Renderer::Impl::importDenoiser() {
    for (std::size_t i = 0; i < kDenoiserTextureCount; ++i) {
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
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
}

void Renderer::Impl::declareAtrous() {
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
        auto pass = graph.addPass(
            wide ? "dn_atrous_wide" : "dn_atrous", rhi::QueueType::Graphics,
            [this, source, step, wide, strength, smoothNoise](rg::PassContext& c) {
                c.commands().bindPipeline(wide ? pipelines.dnAtrousWide : pipelines.dnAtrous);
                const auto bind = [&](const Signals& set) {
                    return wide ? gpu::DenoiseSignals{.diffuse = storageSlot(c, set[0]),
                                                      .specular = storageSlot(c, set[1])}
                                : signalSet(c, set);
                };
                c.commands().pushConstants(
                    gpu::DenoiseAtrousParams{.frame = frameAddress,
                                             .gbuffer = gbufferSlots(c),
                                             .fast = storageSlot(c, ids.denoiserOut[kDnFast]),
                                             .source = bind(ids.dnScratch.at(source)),
                                             .target = bind(ids.dnScratch.at(1 - source)),
                                             .step = step,
                                             .strength = strength,
                                             .smoothNoise = smoothNoise,
                                             .emission = storageSlot(c, ids.signals[4])});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        pass.read(ids.denoiserOut[kDnFast], rg::Access::StorageRead, kCompute);
        if (wide) {
            pass.read(ids.signals[4], rg::Access::StorageRead, kCompute);
        }
        const std::size_t signals = wide ? 2 : 3;
        read(pass, std::span(ids.dnScratch.at(source)).first(signals));
        write(pass, std::span(ids.dnScratch.at(1 - source)).first(signals));
    }
}

void Renderer::Impl::declareDenoiser(bool reset) {
    auto& previous = ids.denoiserIn;
    auto& next = ids.denoiserOut;
    // Readback::Denoiser copies dn_temporal's output from the first pair.
    const rhi::TextureUsage usage =
        has(frameReadbacks, Readback::Denoiser)
            ? rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc
            : rhi::TextureUsage::Storage;
    const auto createSignals = [&](std::string_view diffuse, std::string_view specular,
                                   std::string_view direct) {
        return Signals{createTarget(rhi::Format::Rgba16Float, usage, diffuse),
                       createTarget(rhi::Format::Rgba16Float, usage, specular),
                       createTarget(rhi::Format::Rgba16Float, usage, direct)};
    };
    ids.dnScratch = {
        createSignals("dn_atrous_a_diffuse", "dn_atrous_a_specular", "dn_atrous_a_direct"),
        createSignals("dn_atrous_b_diffuse", "dn_atrous_b_specular", "dn_atrous_b_direct")};
    const std::uint32_t resetFlag = reset ? 1U : 0U;

    framesSinceMoving =
        reset || dynamicLighting ? 0 : std::min(framesSinceMoving + 1, kDynamicQuietFrames);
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
                    .input = signalSet(c, inputOf(ids)),
                    .slowIn = signalSet(c, slowOf(in)),
                    .slowOut = signalSet(c, slowOf(out)),
                    .fastIn = storageSlot(c, in[kDnFast]),
                    .fastOut = storageSlot(c, out[kDnFast]),
                    .momentsIn = storageSlot(c, in[kDnMoments]),
                    .momentsOut = storageSlot(c, out[kDnMoments]),
                    .filtered = signalSet(c, ids.dnScratch[0]),
                    .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
                    .dynamic = storageSlot(c, out[kDnDynamic]),
                    .directIn = storageSlot(c, in[kDnDirect]),
                    .directOut = storageSlot(c, out[kDnDirect])});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        read(pass, std::array{ids.visibility, ids.motion, next[kDnDynamic]});
        read(pass, inputOf(ids));
        read(pass, std::span(previous).first(kDnDynamic));
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        write(pass, std::span(next).first(kDnDynamic));
        write(pass, ids.dnScratch[0]);
    }
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareDenoiserReadback();
    }
    declareAtrous();
    constexpr std::size_t kFiltered = kSteadySteps % 2;
    if (has(frameReadbacks, Readback::Denoiser)) {
        declareFilteredReadback(kFiltered);
    }
    {
        auto pass =
            graph.addPass("dn_compose", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.dnCompose);
                c.commands().pushConstants(
                    gpu::DenoiseComposeParams{.frame = frameAddress,
                                              .gbuffer = gbufferSlots(c),
                                              .signals = signalSlots(c),
                                              .filtered = signalSet(c, ids.dnScratch[kFiltered]),
                                              .radiance = storageSlot(c, ids.radiance)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readGuides(pass);
        for (const rg::TextureId t : {ids.signals[2], ids.signals[3], ids.signals[4]}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        read(pass, ids.dnScratch[kFiltered]);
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
    if (targetExtents != TargetExtents{.internal = allocExtent, .native = nativeExtent}) {
        if (auto r = releaseExtentTargets(); !r) {
            return r;
        }
    }
    if (upscaled) {
        if (auto r = ensureTaauHistory(); !r) {
            return r;
        }
    }
    if (auto r = ensureHistory(allocExtent, temporal); !r) {
        return r;
    }
    refracting = std::ranges::any_of(translucentDraws, std::not_fn(&TranslucentDraw::blend));
    if (refracting) {
        if (auto r = ensureTranslucentHistory(allocExtent); !r) {
            return r;
        }
    }
    if (toonPass) {
        if (auto r = ensureToonHistory(allocExtent); !r) {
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
                              c.commands().pushConstants(gpu::DenoiseComposeParams{
                                  .frame = frameAddress,
                                  .gbuffer = {.position = storageSlot(c, position)},
                                  .signals = signalSlots(c),
                                  .filtered = {storageSlot(c, color), storageSlot(c, depth), 0}});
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
                gpu::DenoiseComposeParams{.frame = frameAddress,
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
