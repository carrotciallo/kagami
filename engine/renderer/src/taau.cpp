// SPDX-License-Identifier: Apache-2.0
// TAAU (docs/rendering.md §7.1–§7.2): internal extent and jitter per frame, and the taau pass
// that upscales the scene radiance to the native extent.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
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

/// Per-axis internal size: `native * scale` rounded to a multiple of 8 px (§7.3).
[[nodiscard]] std::uint32_t internalSize(std::uint32_t native, float scale) {
    if (scale >= 1.0F) {
        return native;
    }
    const auto blocks = std::lround(static_cast<double>(native) * scale / 8.0);
    return std::clamp(static_cast<std::uint32_t>(blocks) * 8U, std::min(8U, native), native);
}

/// Dynamic resolution (§7.3): a frame reads the timings of the frame kFramesInFlight + 1 back.
/// The controller averages DynamicResolution::kSamples frames rendered at the current extent
/// before it decides, holds the frame time inside [kHysteresis, 1] × budget and aims at kAim ×
/// budget.
constexpr double kHysteresis = 0.9;
constexpr double kAim = 0.95;
constexpr double kProportional = 0.8;
constexpr double kIntegral = 0.2;
constexpr double kIntegralLimit = 1.0;
constexpr float kMinScale = 0.5F;
/// The lowest that the controller goes to with a network, which takes the detail of the surfaces
/// from tint_upscale.
constexpr float kMinNetworkScale = 0.375F;
/// Of the native extent, what a network writes: the light alone is smooth, and at the native extent
/// it took four times as long for the same image.
constexpr float kNetworkScale = 2.0F / 3.0F;
/// What FitMemory lets a network have at most: rays buy more than pixels do beyond it.
constexpr float kNetworkInputScale = 0.5F;

/// Readbacks at the internal extent, which upscaled frames do not offer.
constexpr Readback kInternalReadbacks = Readback::Motion | Readback::Visibility | Readback::Depth;

/// Whether FitMemory picks the scale of this frame: only of frames that TAAU can render.
[[nodiscard]] bool fitsMemory(const FrameDesc& frame, const FrameTarget& target) {
    return std::holds_alternative<FitMemory>(frame.upscaling) &&
           frame.accumulation == Accumulation::Temporal &&
           !has(target.readbacks, kInternalReadbacks | Readback::Denoiser);
}

/// Whether a frame that fitsMemory() holds a frame budget as well, for which it runs TAAU.
[[nodiscard]] bool holdsFrameTime(const FrameDesc& frame) {
    return std::get<FitMemory>(frame.upscaling).frameBudgetMs.has_value();
}

[[nodiscard]] float fitScale(std::uint32_t steps) {
    return static_cast<float>(steps) / static_cast<float>(kNativeFitSteps);
}

/// How far the estimate of a scale may exceed the budget before the scale is not tried: drivers pad
/// every format and extent differently.
constexpr double kFitTolerance = 1.03;
/// The same for the first frame's own measurement, taken at the same extent and mostly one step
/// away: enough for the padding. A wrong try restarts the new histories once more.
constexpr double kRefitTolerance = 1.01;
/// Targets of a fixed size, the fog's froxels above all: 10 MB at High on RADV. Too low a value
/// only costs a try when a small window grows.
constexpr double kFitFixedBytes = 8.0 * 1024 * 1024;

[[nodiscard]] rhi::TextureDesc taauHistoryDesc(platform::Extent extent) {
    return {.width = extent.width,
            .height = extent.height,
            .format = rhi::Format::Rgba16Float,
            .usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = "taau_history"};
}

[[nodiscard]] rhi::MemoryCategoryStats transientMemory(const rhi::Device& device) {
    return device.memoryStats()
        .categories[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)];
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

} // namespace

float Renderer::Impl::controlScale(const Taau& taau) {
    DynamicResolution& state = dynamicResolution;
    if (!taau.frameBudgetMs) {
        state = {};
        return taau.renderScale;
    }
    // Another operating point restarts the window: no sample of the old one is comparable.
    if (state.nominal != taau.renderScale || state.budget != *taau.frameBudgetMs ||
        state.native != nativeExtent) {
        state = {.scale = taau.renderScale,
                 .nominal = taau.renderScale,
                 .budget = *taau.frameBudgetMs,
                 .native = nativeExtent};
    }
    // The published timings belong to a frame kFramesInFlight + 1 back. They count once, and
    // only if this operating point rendered that frame at the current extent (#96 A28).
    const std::uint64_t producer = graph.passTimingsFrame();
    DynamicResolution::Tag& tag = state.rendered.at(producer % state.rendered.size());
    const platform::Extent current{internalSize(nativeExtent.width, state.scale),
                                   internalSize(nativeExtent.height, state.scale)};
    if (tag.frame != producer + 1 || tag.extent != current) {
        return state.scale;
    }
    tag = {};
    if (const std::uint64_t ticks = graphicsTicks(graph.passTimings()); ticks != 0) {
        state.sumMs += static_cast<double>(ticks) * device->timestampPeriod() * 1e-6;
        state.sampleFrames.at(state.samples) = producer;
        ++state.samples;
    }
    if (state.samples < DynamicResolution::kSamples) {
        return state.scale;
    }
    const double ms = state.sumMs / state.samples;
    state.sumMs = 0.0;
    state.samples = 0;
    const double budget = state.budget;
    if (ms <= budget && ms >= kHysteresis * budget) {
        state.integral = 0.0;
        return state.scale;
    }
    // The cost mostly follows the pixel count, scale squared: the error in log-scale units. What
    // does not scale makes a step fall short; the next window closes the rest.
    const double error = 0.5 * std::log(kAim * budget / ms);
    state.integral = std::clamp(state.integral + error, -kIntegralLimit, kIntegralLimit);
    const double step = (kProportional * error) + (kIntegral * state.integral);
    const float least = std::min(neural() ? kMinNetworkScale : kMinScale, state.nominal);
    const float scale =
        std::clamp(static_cast<float>(state.scale * std::exp(step)), least, state.nominal);
    const platform::Extent n = nativeExtent;
    if (internalSize(n.width, scale) != internalSize(n.width, state.scale) ||
        internalSize(n.height, scale) != internalSize(n.height, state.scale)) {
        state.integral = 0.0;
    }
    state.scale = scale;
    return scale;
}

void Renderer::Impl::updateJitter(std::uint32_t phases) {
    if (upscaled) {
        jitterIndex = (jitterIndex + 1) % phases;
        jitter = {halton(jitterIndex + 1, 2) - 0.5F, halton(jitterIndex + 1, 3) - 0.5F};
    }
}

std::uint32_t Renderer::Impl::estimateFitSteps(platform::Extent native, bool nativeTaau,
                                               double tolerance) const {
    if (fitUse.bytes == 0) {
        return kNativeFitSteps;
    }
    const double budget = (tolerance * (static_cast<double>(transientMemory(*device).budget) -
                                        static_cast<double>(fitOtherBytes))) -
                          kFitFixedBytes;
    // The memory of a texture stands for its extent, padding included. TAAU's two histories have
    // the native extent; the other targets are taken to follow the internal one.
    const auto textureBytes = [this](platform::Extent extent) {
        const auto requirements = device->memoryRequirements(taauHistoryDesc(extent));
        return requirements ? static_cast<double>(requirements->size) : 0.0;
    };
    const platform::Extent internal = fitUse.extents.internal;
    const platform::Extent measured = fitUse.extents.native;
    const double taauBytes = fitUse.taau ? 2.0 * textureBytes(measured) : 0.0;
    const double perByte =
        (static_cast<double>(fitUse.bytes) - kFitFixedBytes - taauBytes) / textureBytes(internal);
    const double room = budget - (2.0 * textureBytes(native));
    if (perByte * textureBytes(native) <= (nativeTaau ? room : budget)) {
        return kNativeFitSteps;
    }
    std::uint32_t steps = kNativeFitSteps - 1;
    while (steps > kNativeFitSteps / 2 &&
           perByte * textureBytes({.width = internalSize(native.width, fitScale(steps)),
                                   .height = internalSize(native.height, fitScale(steps))}) >
               room) {
        --steps;
    }
    return steps;
}

Result<void> Renderer::Impl::beginFitScale(const FrameDesc& frame, const FrameTarget& target) {
    // Other frames, such as a capture between two window frames, keep the scale found so far.
    if (!fitsMemory(frame, target) || sceneRect(target).extent == fitExtent) {
        return {};
    }
    // The old extent's targets go in any case. What the category holds without them is not
    // available to the new ones.
    if (auto r = releaseExtentTargets(); !r) {
        return r;
    }
    fitOtherBytes = transientMemory(*device).used;
    fitExtent = sceneRect(target).extent;
    fitSearching = true;
    fitSteps = estimateFitSteps(fitExtent, holdsFrameTime(frame), kFitTolerance);
    return {};
}

bool Renderer::Impl::finishFitSearch(const FrameDesc& frame, const FrameTarget& target,
                                     bool firstTry) {
    if (!fitSearching || !fitsMemory(frame, target)) {
        return false;
    }
    fitSearching = false;
    const std::uint64_t used = transientMemory(*device).used;
    fitUse = {
        .bytes = used - std::min(used, fitOtherBytes), .extents = targetExtents, .taau = upscaled};
    if (firstTry) {
        // The old measurement may have been too high. Below a scale that failed, the first to fit
        // is the highest.
        fitSteps =
            std::max(fitSteps, estimateFitSteps(fitExtent, holdsFrameTime(frame), kRefitTolerance));
    }
    return true;
}

std::optional<Taau> Renderer::Impl::resolveUpscaling(const FrameDesc& frame,
                                                     const FrameTarget& target) const {
    if (const auto* taau = std::get_if<Taau>(&frame.upscaling)) {
        return *taau;
    }
    if (!fitsMemory(frame, target) || (fitSteps == kNativeFitSteps && !holdsFrameTime(frame))) {
        return std::nullopt;
    }
    const auto& fit = std::get<FitMemory>(frame.upscaling);
    const bool network = fit.upscaler == Upscaler::Oidn &&
                         device->upscalerAvailable(rhi::VendorUpscaler::Oidn) &&
                         frame.camera.orthographicHeight == 0.0F;
    const float scale = fitScale(fitSteps);
    return Taau{.renderScale = network ? std::min(scale, kNetworkInputScale) : scale,
                .frameBudgetMs = fit.frameBudgetMs,
                .upscaler = fit.upscaler};
}

bool Renderer::Impl::lowerFitScale(const FrameDesc& frame, const FrameTarget& target) {
    if (!fitsMemory(frame, target)) {
        return false;
    }
    if (fitSteps == kNativeFitSteps / 2) {
        fitExtent = {}; // No scale fits: the next frame searches again.
        return false;
    }
    --fitSteps;
    return true;
}

Result<void> Renderer::Impl::ensureUpscalerHistory() {
    if (upscaler != historyUpscaler) {
        taauValid = false; // Another meaning of the same colour textures.
        diHistoryValid = diHistoryValid && historyUpscaler != Upscaler::Oidn; // Not written then.
        retireFsr3History();
        if (const auto vendor = vendorOf(historyUpscaler)) {
            if (auto released = device->releaseUpscaler(*vendor); !released) {
                return released;
            }
        }
        historyUpscaler = upscaler;
    }
    if (vendorOf(upscaler) && upscaler != Upscaler::Oidn) { // Keeps its own.
        retireHistoryTextures(*device, taauHistory);
        return {};
    }
    if (!taauHistory[0].texture.isValid()) {
        taauValid = false;
        auto next = allocateHistoryTextures<2>(
            *device, [&](std::size_t) { return taauHistoryDesc(nativeExtent); });
        if (!next) {
            return std::unexpected(next.error());
        }
        taauHistory = *next;
    }
    return upscaler == Upscaler::Fsr3 ? ensureFsr3History() : Result<void>{};
}

Result<void> Renderer::Impl::prepareUpscaler(const FrameDesc& frame, Readback readbacks) {
    // They derive positions from the depth of a perspective view.
    if ((upscaler == Upscaler::DlssRr || upscaler == Upscaler::Oidn) &&
        (has(readbacks, Readback::Denoiser) || frame.camera.orthographicHeight > 0.0F)) {
        upscaler = Upscaler::Taau;
    }
    if (const auto vendor = vendorOf(upscaler)) {
        vendorExtent = nativeExtent;
        if (upscaler == Upscaler::Oidn) {
            vendorExtent = {
                std::max(internalSize(nativeExtent.width, kNetworkScale), allocExtent.width),
                std::max(internalSize(nativeExtent.height, kNetworkScale), allocExtent.height)};
        }
        const auto prepared = device->prepareUpscaler(*vendor, allocExtent, vendorExtent);
        if (!prepared) {
            return std::unexpected(prepared.error());
        }
        if (!*prepared) {
            upscaler = Upscaler::Taau;
        }
    }
    reconstructs = upscaler == Upscaler::DlssRr || upscaler == Upscaler::Oidn;
    return {};
}

Result<void> Renderer::Impl::beginUpscaling(const FrameDesc& frame,
                                            const FrameTarget& frameTarget) {
    const platform::Extent target = sceneRect(frameTarget).extent;
    outputExtent = frameTarget.extent;
    nativeExtent = target;
    frameExtent = target;
    jitter = {};
    const std::optional<Taau> upscaling = resolveUpscaling(frame, frameTarget);
    upscaled = upscaling.has_value();
    std::uint32_t phases = 8;
    if (upscaled) {
        const Taau& taau = *upscaling;
        upscaler = isSolidView(frame.view) ? Upscaler::Taau : taau.upscaler;
        if (std::isnan(taau.renderScale) || taau.renderScale < kMinScale ||
            taau.renderScale > 1.0F) {
            return makeError(ErrorCode::InvalidArgument, "render scale must be in [0.5, 1]");
        }
        if (taau.frameBudgetMs &&
            (!std::isfinite(*taau.frameBudgetMs) || *taau.frameBudgetMs <= 0.0F)) {
            return makeError(ErrorCode::InvalidArgument, "frame budget must be positive");
        }
        if (frame.accumulation != Accumulation::Temporal) {
            return makeError(ErrorCode::InvalidArgument, "upscaling needs Temporal accumulation");
        }
        if (has(frameTarget.readbacks, kInternalReadbacks)) {
            return makeError(ErrorCode::InvalidArgument,
                             "internal-resolution readbacks need NoUpscale");
        }
        allocExtent = {internalSize(target.width, taau.renderScale),
                       internalSize(target.height, taau.renderScale)};
        if (auto r = prepareUpscaler(frame, frameTarget.readbacks); !r) {
            return r;
        }
        const float scale = controlScale(taau);
        frameExtent = {internalSize(target.width, scale), internalSize(target.height, scale)};
        if (taau.frameBudgetMs) {
            const std::uint64_t frameIndex = device->frameIndex();
            dynamicResolution.rendered.at(frameIndex % dynamicResolution.rendered.size()) = {
                .frame = frameIndex + 1, .extent = frameExtent};
        }
        // phaseCount = clamp(8 * (native / internal)^2, 8, 32), the ratio taken over the area.
        const double ratio = (static_cast<double>(target.width) * target.height) /
                             (static_cast<double>(frameExtent.width) * frameExtent.height);
        phases = std::clamp(static_cast<std::uint32_t>(std::lround(8.0 * ratio)), 8U, 32U);
        jitterPhases = static_cast<float>(phases);
        taauMaxHistory = static_cast<float>(std::max(16U, phases));
    }
    if (!upscaled) {
        reconstructs = false;
        dynamicResolution = {};
        allocExtent = frameExtent;
    }
    if (prevInternalExtent.width == 0) {
        prevInternalExtent = frameExtent;
    }
    groups = {(frameExtent.width + 7) / 8, (frameExtent.height + 7) / 8};
    nativeGroups = {(nativeExtent.width + 7) / 8, (nativeExtent.height + 7) / 8};
    updateJitter(phases);
    return {};
}

void Renderer::Impl::declareUpscaler(const CameraDesc& camera, bool reset, bool solid) {
    if (!upscaled) {
        ids.output = ids.radiance;
        return;
    }
    const bool valid = !reset && taauValid;
    ids.output = createNativeTarget(radianceFormat,
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                    "radiance_native");
    const bool vendor = !solid && vendorOf(upscaler);
    if (vendor && !neural()) {
        declareVendorUpscale(camera, valid);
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
    if (vendor) {
        declareVendorUpscale(camera, valid);
    } else if (!solid && upscaler == Upscaler::Fsr3) {
        declareFsr3(valid);
    } else {
        declareTaau(valid, solid ? TaauInput::Solid : TaauInput::Radiance);
    }
    graph.exportTexture(ids.taauHistoryIn, kSampled);
    graph.exportTexture(ids.taauHistoryOut, kSampled);
}

void Renderer::Impl::declareTaau(bool valid, TaauInput input) {
    const bool tint = input == TaauInput::Tint;
    const bool plain = input != TaauInput::Radiance;
    const rg::TextureId source = tint ? ids.tint : ids.radiance;
    const rg::TextureId motion = tint ? ids.vendorMotion : ids.motion;
    auto pass = graph.addPass(
        tint ? "tint_upscale" : "taau", rhi::QueueType::Graphics,
        [this, valid, tint, plain, source, motion](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.taau);
            c.commands().pushConstants(gpu::TaauParams{
                .frame = frameAddress,
                .radiance = storageSlot(c, source),
                .motion = storageSlot(c, motion),
                .reactive = storageSlot(c, ids.reactive),
                .depth = c.device().sampledIndex(c.texture(ids.depth)),
                .dynamic = plain ? 0U : storageSlot(c, ids.denoiserOut[kDnDynamic]),
                .surfaceHistory = plain ? 0U : storageSlot(c, ids.denoiserOut[kDnSlow]),
                .historyIn = c.device().sampledIndex(c.texture(ids.taauHistoryIn)),
                .historyOut = storageSlot(c, ids.taauHistoryOut),
                .output = tint ? gpu::kNoSignal : storageSlot(c, ids.output),
                .historyValid = valid ? 1U : 0U,
                .maxHistory = taauMaxHistory,
                .solid = plain ? 1U : 0U,
                .lightingDivisor = lightingDivisor});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {source, motion, ids.reactive}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    if (!plain) {
        pass.read(ids.denoiserOut[kDnDynamic], rg::Access::StorageRead, kCompute);
        pass.read(ids.denoiserOut[kDnSlow], rg::Access::StorageRead, kCompute);
    }
    pass.read(ids.depth, rg::Access::SampledRead, kCompute);
    pass.read(ids.taauHistoryIn, rg::Access::SampledRead, kCompute);
    ids.taauHistoryOut = pass.write(ids.taauHistoryOut, rg::Access::StorageWrite, kCompute);
    if (!tint) {
        ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
    }
}

} // namespace kagami::renderer
