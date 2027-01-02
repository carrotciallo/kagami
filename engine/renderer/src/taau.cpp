// SPDX-License-Identifier: Apache-2.0
// Upscaling (docs/rendering.md §7.1–§7.3): internal extent and jitter per frame, and the taau pass,
// which accumulates images without noise at the native extent.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};

/// Radical inverse of `index` in `base` (Halton sequence).
[[nodiscard]] float halton(std::uint32_t index, std::uint32_t base) {
    float result = 0.0F;
    float fraction = 1.0F;
    for (; index > 0; index /= base) {
        fraction /= static_cast<float>(base);
        result += fraction * static_cast<float>(index % base);
    }
    return result;
}

constexpr float kMinScale = static_cast<float>(kLeastFitSteps) / kFitStepsPerUnit;
/// Of the native extent, what a network writes: the light alone is smooth, and at the native extent
/// it took four times as long for the same image.
constexpr float kNetworkScale = 2.0F / 3.0F;
/// Readbacks at the internal extent, which upscaled frames do not offer.
constexpr Readback kInternalReadbacks =
    Readback::Motion | Readback::Visibility | Readback::Depth | Readback::Normal;

/// Whether FitMemory picks the scale of this frame.
[[nodiscard]] bool fitsMemory(const FrameDesc& frame, const FrameTarget& target) {
    return std::holds_alternative<FitMemory>(frame.upscaling) &&
           frame.accumulation == Accumulation::Temporal &&
           !has(target.readbacks, kInternalReadbacks);
}

[[nodiscard]] float fitScale(std::uint32_t steps) {
    return static_cast<float>(steps) / static_cast<float>(kFitStepsPerUnit);
}

[[nodiscard]] rhi::TextureDesc historyDesc(platform::Extent extent, std::string_view name) {
    return {.width = extent.width,
            .height = extent.height,
            .format = rhi::Format::Rgba16Float,
            .usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = name};
}

[[nodiscard]] Result<void> checkUpscale(const Upscale& upscale, bool temporal, Readback readbacks) {
    if (std::isnan(upscale.renderScale) || upscale.renderScale < kMinScale ||
        upscale.renderScale > 1.0F) {
        return makeError(ErrorCode::InvalidArgument, "render scale must be in [0.375, 1]");
    }
    if (upscale.frameBudgetMs &&
        (!std::isfinite(*upscale.frameBudgetMs) || *upscale.frameBudgetMs <= 0.0F)) {
        return makeError(ErrorCode::InvalidArgument, "frame budget must be positive");
    }
    if (!temporal) {
        return makeError(ErrorCode::InvalidArgument, "upscaling needs Temporal accumulation");
    }
    if (has(readbacks, kInternalReadbacks)) {
        return makeError(ErrorCode::InvalidArgument,
                         "internal-resolution readbacks need NoUpscale");
    }
    return {};
}

/// Device ticks the graphics queue spent on a frame's passes. Not the span from the first pass to
/// the last: async work may start while the queue still runs the previous frame.
[[nodiscard]] std::uint64_t graphicsTicks(std::span<const rg::PassTiming> passes) {
    std::uint64_t ticks = 0;
    std::uint64_t end = 0;
    for (const rg::PassTiming& pass : passes) { // in execution order, so by `begin`
        if (pass.queue == rhi::QueueType::Graphics && pass.end > end) {
            ticks += pass.end - std::max(pass.begin, end);
            end = pass.end;
        }
    }
    return ticks;
}

[[nodiscard]] std::uint64_t passTicks(std::span<const rg::PassTiming> passes,
                                      std::string_view name) {
    const auto pass = std::ranges::find(passes, name, &rg::PassTiming::name);
    return pass != passes.end() ? pass->end - pass->begin : 0;
}

} // namespace

float Renderer::Impl::controlScale(const Upscale& upscale) {

    DynamicResolution& state = dynamicResolution;
    if (!upscale.frameBudgetMs) {
        state = {};
        return upscale.renderScale;
    }
    // Another operating point restarts the window: no sample of the old one is comparable.
    if (state.nominal != upscale.renderScale || state.budget != *upscale.frameBudgetMs ||
        state.native != nativeExtent || state.finestGiBlock != finestGiBlock) {
        state = {.scale = upscale.renderScale,
                 .nominal = upscale.renderScale,
                 .network = upscale.renderScale,
                 .budget = *upscale.frameBudgetMs,
                 .native = nativeExtent,
                 .finestGiBlock = finestGiBlock};
    }
    giBlock = state.giBlock;
    // The published timings belong to a frame kFramesInFlight + 1 back. They count once, and
    // only if this operating point rendered that frame at the current extent (#96 A28).
    const std::uint64_t producer = graph.passTimingsFrame();
    DynamicResolution::Tag& tag = state.rendered.at(producer % state.rendered.size());
    const platform::Extent current{internalSize(nativeExtent.width, state.scale),
                                   internalSize(nativeExtent.height, state.scale)};
    if (tag.frame != producer + 1 || tag.extent != current || tag.giBlock != state.giBlock) {
        return state.scale;
    }
    tag = {};
    if (const std::uint64_t ticks = graphicsTicks(graph.passTimings()); ticks != 0) {
        state.sumMs += static_cast<double>(ticks) * device->timestampPeriod() * 1e-6;
        state.giMs += static_cast<double>(passTicks(graph.passTimings(), "gi_trace")) *
                      device->timestampPeriod() * 1e-6;
        state.sampleFrames.at(state.samples) = producer;
        ++state.samples;
    }
    if (state.samples < DynamicResolution::kSamples) {
        return state.scale;
    }
    const double ms = state.sumMs / state.samples;
    const double giMs = state.giMs / state.samples;
    state.sumMs = 0.0;
    state.giMs = 0.0;
    state.samples = 0;
    decide(state, ms, giMs);
    giBlock = state.giBlock;
    return state.scale;
}

void Renderer::Impl::updateJitter(std::uint32_t phases) {
    jitterIndex = (jitterIndex + 1) % phases;
    jitter = {halton(jitterIndex + 1, 2) - 0.5F, halton(jitterIndex + 1, 3) - 0.5F};
}

void Renderer::Impl::alignJitter() {
    constexpr std::uint32_t kNativePhases = 8;
    const std::uint32_t index = jitterIndex % kNativePhases;
    nativeJitter = {halton(index + 1, 2) - 0.5F, halton(index + 1, 3) - 0.5F};
    const auto align = [](float& by, float within, std::uint32_t native, std::uint32_t internal) {
        const float perPixel = static_cast<float>(native) / static_cast<float>(internal);
        by = ((std::floor((0.5F + by) * perPixel) + 0.5F + within) / perPixel) - 0.5F;
    };
    align(jitter.x, nativeJitter.x, nativeExtent.width, frameExtent.width);
    align(jitter.y, nativeJitter.y, nativeExtent.height, frameExtent.height);
}

void Renderer::Impl::beginFitScale(const FrameDesc& frame, const FrameTarget& target) {
    // Other frames, such as a capture between two window frames, keep the scale found so far.
    if (fitsMemory(frame, target) && sceneRect(target).extent != fitExtent) {
        fitExtent = sceneRect(target).extent;
        fitSteps = kMostFitSteps;
    }
}

std::optional<Upscale> Renderer::Impl::resolveUpscaling(const FrameDesc& frame,
                                                        const FrameTarget& target) const {
    if (const auto* upscale = std::get_if<Upscale>(&frame.upscaling)) {
        return *upscale;
    }
    if (const auto* native = std::get_if<NativeSurfaces>(&frame.upscaling)) {
        return Upscale{.renderScale = native->lightScale};
    }
    if (!fitsMemory(frame, target)) {
        return std::nullopt;
    }
    const auto& fit = std::get<FitMemory>(frame.upscaling);
    return Upscale{.renderScale = fitScale(fitSteps),
                   .frameBudgetMs = fit.frameBudgetMs,
                   .upscaler = fit.upscaler};
}

bool Renderer::Impl::lowerFitScale(const FrameDesc& frame, const FrameTarget& target) {
    if (!fitsMemory(frame, target)) {
        return false;
    }
    if (fitSteps == kLeastFitSteps) {
        fitExtent = {}; // No scale fits: the next frame searches again.
        return false;
    }
    --fitSteps;
    return true;
}

Result<void> Renderer::Impl::ensureUpscalerHistory() {
    if (reconstructs && upscaler != historyUpscaler) {
        taauValid = false;
        if (auto released = device->releaseUpscaler(networkOf(historyUpscaler)); !released) {
            return released;
        }
        historyUpscaler = upscaler;
    }
    if (reconstructs && !neural()) { // Its history is its own.
        for (auto* const histories : {&taauHistory, &steadyLight, &lightWays}) {
            retireHistoryTextures(*device, *histories);
        }
        return {};
    }
    if (!taauHistory[0].texture.isValid()) {
        taauValid = false;
        auto next = allocateHistoryTextures<2>(
            *device, [&](std::size_t) { return historyDesc(nativeExtent, "taau_history"); });
        if (!next) {
            return std::unexpected(next.error());
        }
        taauHistory = *next;
    }
    if (neural() && !steadyLight[0].texture.isValid()) {
        taauValid = false;
        auto light = allocateHistoryTextures<2>(
            *device, [&](std::size_t) { return historyDesc(networkExtent, "steady_light"); });
        if (!light) {
            return std::unexpected(light.error());
        }
        steadyLight = *light;
        const auto tiles = [](std::uint32_t side) {
            return (side + gpu::kLightWayTile - 1) / gpu::kLightWayTile;
        };
        auto ways = allocateHistoryTextures<2>(*device, [&](std::size_t) {
            return historyDesc({2 * tiles(allocExtent.width), tiles(allocExtent.height)},
                               "light_ways");
        });
        if (!ways) {
            retireHistoryTextures(*device, steadyLight);
            return std::unexpected(ways.error());
        }
        lightWays = *ways;
    }
    return ensureNativeHistory();
}

Result<void> Renderer::Impl::prepareUpscaler(const CameraDesc& camera) {
    // DLSS derives positions from the depth of a perspective view.
    if (upscaler == Upscaler::DlssRr && camera.orthographicHeight == 0.0F) {
        networkExtent = nativeExtent;
        const auto prepared =
            device->prepareUpscaler(networkOf(upscaler), allocExtent, networkExtent);
        if (!prepared) {
            return std::unexpected(prepared.error());
        }
        if (*prepared) {
            return {};
        }
    }
    upscaler = Upscaler::Oidn;
    networkExtent = {
        std::max(internalSize(nativeExtent.width, kNetworkScale), allocExtent.width),
        std::max(internalSize(nativeExtent.height, kNetworkScale), allocExtent.height)};
    const float widest = dynamicResolution.network;
    const platform::Extent input =
        widest == 0.0F ? allocExtent
                       : platform::Extent{internalSize(nativeExtent.width, widest),
                                          internalSize(nativeExtent.height, widest)};
    const auto prepared = device->prepareUpscaler(networkOf(upscaler), input, networkExtent);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }
    return *prepared ? Result<void>{}
                     : makeError(ErrorCode::Unsupported, "Open Image Denoise does not run");
}

Result<void> Renderer::Impl::beginUpscaling(const FrameDesc& frame,
                                            const FrameTarget& frameTarget) {
    nativeExtent = sceneRect(frameTarget).extent;
    outputExtent = frameTarget.extent;
    frameExtent = nativeExtent;
    allocExtent = nativeExtent;
    jitter = {};
    taauMaxHistory = 16.0F;
    if (!std::has_single_bit(frame.giBlock) || frame.giBlock > kMostGiBlock) {
        return makeError(ErrorCode::InvalidArgument, "a GI block has a side of 1, 2 or 4 pixels");
    }
    finestGiBlock = frame.giBlock;
    giBlock = finestGiBlock;
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    const std::optional<Upscale> upscale = resolveUpscaling(frame, frameTarget);
    reconstructs = temporal && !isSolidView(frame.view);
    upscaled = reconstructs || upscale.has_value();
    nativeSurfaces = reconstructs && std::holds_alternative<NativeSurfaces>(frame.upscaling);
    if (upscale) {
        if (auto r = checkUpscale(*upscale, temporal, frameTarget.readbacks); !r) {
            return r;
        }
        const auto internal = [this](float scale) {
            return platform::Extent{internalSize(nativeExtent.width, scale),
                                    internalSize(nativeExtent.height, scale)};
        };
        allocExtent = internal(upscale->renderScale);
        frameExtent = internal(controlScale(*upscale));
        if (upscale->frameBudgetMs) {
            const std::uint64_t frameIndex = device->frameIndex();
            dynamicResolution.rendered.at(frameIndex % dynamicResolution.rendered.size()) = {
                .frame = frameIndex + 1, .extent = frameExtent, .giBlock = giBlock};
        }
        // phaseCount = clamp(8 * (native / internal)^2, 8, 32), the ratio taken over the area.
        const double ratio = (static_cast<double>(nativeExtent.width) * nativeExtent.height) /
                             (static_cast<double>(frameExtent.width) * frameExtent.height);
        const auto phases =
            std::clamp(static_cast<std::uint32_t>(std::lround(8.0 * ratio)), 8U, 32U);
        taauMaxHistory = static_cast<float>(std::max(16U, phases));
        updateJitter(phases);
        if (nativeSurfaces) {
            alignJitter();
        }
    } else {
        dynamicResolution = {};
    }
    if (reconstructs) {
        upscaler = upscale ? upscale->upscaler : Upscaler::Oidn;
        if (auto r = prepareUpscaler(frame.camera); !r) {
            return r;
        }
    }
    if (prevInternalExtent.width == 0) {
        prevInternalExtent = frameExtent;
    }
    groups = {(frameExtent.width + 7) / 8, (frameExtent.height + 7) / 8};
    nativeGroups = {(nativeExtent.width + 7) / 8, (nativeExtent.height + 7) / 8};
    return {};
}

void Renderer::Impl::declareUpscaler(const CameraDesc& camera, bool reset) {
    if (!upscaled) {
        ids.output = ids.radiance;
        return;
    }
    const float exposure = 1.0F / (1.2F * std::exp2(autoExposure.frameEv100));
    // Beyond this the history of a network, whose numbers have 16 bits, would lose dark or bright
    // light.
    constexpr float kMostExposureChange = 64.0F;
    const float change = exposure / networkExposure;
    const bool keeps =
        neural() && change < kMostExposureChange && change * kMostExposureChange > 1.0F;
    const bool valid = !reset && taauValid && (keeps || !neural());
    if (!valid || !neural()) {
        networkExposure = exposure; // The others know that colours have an exposure.
    }
    ids.output = createNativeTarget(rhi::Format::Rgba32Float,
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                    "radiance_native");
    if (reconstructs && !neural()) {
        declareReconstruction(camera, valid);
        return;
    }
    const HistoryTexture& in = taauHistory.at(historyParity);
    const HistoryTexture& out = taauHistory.at(1 - historyParity);
    ids.taauHistoryIn = graph.importTexture(
        in.texture, rg::ImportDesc{.state = in.written ? kSampled : rg::ResourceState{},
                                   .name = "taau_history"});
    ids.taauHistoryOut = graph.importTexture(
        out.texture, rg::ImportDesc{.state = out.written ? kSampled : rg::ResourceState{},
                                    .name = "taau_history"});
    if (reconstructs) {
        declareReconstruction(camera, valid);
    } else {
        declareTaau(valid);
    }
    graph.exportTexture(ids.taauHistoryIn, kSampled);
    graph.exportTexture(ids.taauHistoryOut, kSampled);
}

void Renderer::Impl::declareTaau(bool valid) {
    const rg::TextureId source = reconstructs ? ids.tint : ids.radiance;
    const rg::TextureId motion = reconstructs ? ids.networkMotion : ids.motion;
    // The image that a mirror shows is behind the frame of the mirror, whose motion counts at its
    // edge.
    const rg::TextureId depth = reconstructs ? ids.networkDepth : ids.depth;
    const bool useNativeDistance = reconstructs && nativeSurfaces;
    auto pass = graph.addPass(
        reconstructs ? "tint_upscale" : "taau", rhi::QueueType::Graphics,
        [this, valid, source, motion, depth, useNativeDistance](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.taau);
            c.commands().pushConstants(gpu::TaauParams{
                .frame = frameAddress,
                .radiance = storageSlot(c, source),
                .motion = storageSlot(c, motion),
                .reactive = storageSlot(c, ids.reactive),
                .depth = c.device().sampledIndex(c.texture(depth)),
                .historyIn = c.device().sampledIndex(c.texture(ids.taauHistoryIn)),
                .historyOut = storageSlot(c, ids.taauHistoryOut),
                .output = reconstructs ? gpu::kNoSignal : storageSlot(c, ids.output),
                .historyValid = valid ? 1U : 0U,
                .maxHistory = taauMaxHistory,
                .distance = useNativeDistance
                                ? c.device().sampledIndex(c.texture(ids.native.distance))
                                : gpu::kNoSignal,
                .distanceBefore = useNativeDistance ? c.device().sampledIndex(
                                                          c.texture(ids.native.distanceBefore))
                                                    : gpu::kNoSignal,
                .exposure = 1.0F});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {source, motion, ids.reactive}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    pass.read(depth, rg::Access::SampledRead, kCompute);
    if (useNativeDistance) {
        pass.read(ids.native.distance, rg::Access::SampledRead, kCompute);
        pass.read(ids.native.distanceBefore, rg::Access::SampledRead, kCompute);
    }
    pass.read(ids.taauHistoryIn, rg::Access::SampledRead, kCompute);
    ids.taauHistoryOut = pass.write(ids.taauHistoryOut, rg::Access::StorageWrite, kCompute);
    if (!reconstructs) {
        ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
    }
}

} // namespace kagami::renderer
