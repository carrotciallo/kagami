// SPDX-License-Identifier: Apache-2.0
// TAAU (docs/rendering.md §7.1–§7.2): internal extent and jitter per frame, and the taau pass
// that upscales the scene radiance to the native extent.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/log.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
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

/// Readbacks at the internal extent, which upscaled frames do not offer.
constexpr Readback kInternalReadbacks = Readback::Motion | Readback::Visibility | Readback::Depth;

/// Whether FitMemory may lower the scale of this frame: only frames that TAAU can render.
[[nodiscard]] bool fitScales(const FrameDesc& frame, const FrameTarget& target) {
    return frame.accumulation == Accumulation::Temporal && !frame.rayReconstruction &&
           !has(target.readbacks, kInternalReadbacks | Readback::Denoiser);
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
    const float scale =
        std::clamp(static_cast<float>(state.scale * std::exp(step)), kMinScale, state.nominal);
    const platform::Extent n = nativeExtent;
    if (internalSize(n.width, scale) != internalSize(n.width, state.scale) ||
        internalSize(n.height, scale) != internalSize(n.height, state.scale)) {
        state.integral = 0.0;
    }
    state.scale = scale;
    return scale;
}

void Renderer::Impl::updateJitter(const FrameDesc& frame, Readback readbacks,
                                  std::uint32_t phases) {
    rrRequested = frame.rayReconstruction && frame.accumulation == Accumulation::Temporal &&
                  !upscaled && device->adapter().vendorId == 0x10deU &&
                  !has(readbacks, Readback::Denoiser);
    if (upscaled || rrRequested) {
        jitterIndex = (jitterIndex + 1) % phases;
        jitter = {halton(jitterIndex + 1, 2) - 0.5F, halton(jitterIndex + 1, 3) - 0.5F};
    }
}

void Renderer::Impl::beginFitScale(const FrameDesc& frame, const FrameTarget& target) {
    if (!std::holds_alternative<FitMemory>(frame.upscaling) || !fitScales(frame, target)) {
        return; // Such a frame (a capture between two window frames) keeps the scale found so far.
    }
    if (target.extent != fitExtent) {
        if (fitSteps != kNativeFitSteps) {
            const float lastScale =
                static_cast<float>(fitSteps) / static_cast<float>(kNativeFitSteps);
            // Preserve roughly the last fitting internal size, not the last scale: copying the
            // scale can still overshoot on a growing window. Round to the nearest step so a series
            // of small increases does not repeatedly round the scale down; the budget still
            // decides.
            const auto stepsFor = [lastScale](std::uint32_t prior, std::uint32_t next) {
                const auto scaled = std::uint64_t{internalSize(prior, lastScale)} * kNativeFitSteps;
                return (scaled + (next / 2U)) / next;
            };
            const auto steps = std::min(stepsFor(fitExtent.width, target.extent.width),
                                        stepsFor(fitExtent.height, target.extent.height));
            fitSteps = static_cast<std::uint32_t>(
                std::clamp<std::uint64_t>(steps, kNativeFitSteps / 2, kNativeFitSteps));
            // Let the drag advance before starting the quality search, highest scale first.
            fitRecoveryFrames = fitSteps != kNativeFitSteps ? 4U : 0U;
            fitProbeSteps = kNativeFitSteps;
        }
        fitExtent = target.extent;
        fitFallbackSteps = 0;
        return;
    }
    if (fitRecoveryFrames == 0) {
        return;
    }
    --fitRecoveryFrames;
    if (fitRecoveryFrames != 0) {
        return;
    }
    const auto firstProbe = fitProbeSteps;
    for (; fitProbeSteps > fitSteps; --fitProbeSteps) {
        const bool usesTaau = fitProbeSteps != kNativeFitSteps;
        const auto scale = static_cast<float>(fitProbeSteps) / static_cast<float>(kNativeFitSteps);
        const auto internal =
            usesTaau ? platform::Extent{.width = internalSize(target.extent.width, scale),
                                        .height = internalSize(target.extent.height, scale)}
                     : target.extent;
        if (!requiredFitMemoryExceedsBudget(internal, target.extent, usesTaau)) {
            break;
        }
    }
    if (fitProbeSteps != firstProbe) {
        logInfo("{}x{} FitMemory skipped {} over-budget quality probe(s)", target.extent.width,
                target.extent.height, firstProbe - fitProbeSteps);
    }
    if (fitProbeSteps > fitSteps) {
        fitFallbackSteps = fitSteps;
        fitSteps = fitProbeSteps;
    }
}

std::optional<Taau> Renderer::Impl::resolveUpscaling(const FrameDesc& frame,
                                                     const FrameTarget& target) const {
    if (const auto* taau = std::get_if<Taau>(&frame.upscaling)) {
        return *taau;
    }
    if (std::holds_alternative<NoUpscale>(frame.upscaling) || !fitScales(frame, target)) {
        return std::nullopt;
    }
    if (fitSteps == kNativeFitSteps) {
        return std::nullopt;
    }
    return Taau{.renderScale = static_cast<float>(fitSteps) / static_cast<float>(kNativeFitSteps)};
}

bool Renderer::Impl::lowerFitScale(const FrameDesc& frame, const FrameTarget& target) {
    if (!std::holds_alternative<FitMemory>(frame.upscaling) || !fitScales(frame, target)) {
        return false;
    }
    if (fitSteps == kNativeFitSteps / 2) {
        // No scale fits, so the next frame has no prior fit to start from.
        fitSteps = kNativeFitSteps;
        fitExtent = {};
        fitRecoveryFrames = 0;
        return false;
    }
    if (fitFallbackSteps != 0) {
        // Show the last working scale now rather than making every trial stall this one frame.
        fitProbeSteps = fitSteps - 1;
        fitSteps = std::exchange(fitFallbackSteps, 0U);
        fitRecoveryFrames = fitProbeSteps > fitSteps ? 2U : 0U;
    } else {
        // The first scale to fit below a failed one is the highest: nothing is left to probe.
        --fitSteps;
        fitRecoveryFrames = 0;
    }
    return true;
}

Result<void> Renderer::Impl::ensureTaauHistory() {
    if (taauHistory[0].texture.isValid()) {
        return {};
    }
    taauValid = false;
    auto next = allocateHistoryTextures<2>(
        *device, [&](std::size_t) { return taauHistoryDesc(nativeExtent); });
    if (!next) {
        return std::unexpected(next.error());
    }
    taauHistory = *next;
    return {};
}

Result<void> Renderer::Impl::beginUpscaling(const FrameDesc& frame,
                                            const FrameTarget& frameTarget) {
    const platform::Extent target = frameTarget.extent;
    nativeExtent = target;
    frameExtent = target;
    jitter = {};
    const std::optional<Taau> upscaling = resolveUpscaling(frame, frameTarget);
    upscaled = upscaling.has_value();
    std::uint32_t phases = 8;
    if (upscaled) {
        const Taau& taau = *upscaling;
        if (std::isnan(taau.renderScale) || taau.renderScale < kMinScale ||
            taau.renderScale > 1.0F) {
            return makeError(ErrorCode::InvalidArgument, "TAAU render scale must be in [0.5, 1]");
        }
        if (taau.frameBudgetMs &&
            (!std::isfinite(*taau.frameBudgetMs) || *taau.frameBudgetMs <= 0.0F)) {
            return makeError(ErrorCode::InvalidArgument, "frame budget must be positive");
        }
        if (frame.accumulation != Accumulation::Temporal) {
            return makeError(ErrorCode::InvalidArgument, "TAAU needs Temporal accumulation");
        }
        if (has(frameTarget.readbacks, kInternalReadbacks)) {
            return makeError(ErrorCode::InvalidArgument,
                             "internal-resolution readbacks need NoUpscale");
        }
        allocExtent = {internalSize(target.width, taau.renderScale),
                       internalSize(target.height, taau.renderScale)};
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
        taauMaxHistory = static_cast<float>(std::max(16U, phases));
    }
    if (!upscaled) {
        dynamicResolution = {};
        allocExtent = frameExtent;
    }
    if (prevInternalExtent.width == 0) {
        prevInternalExtent = frameExtent;
    }
    groups = {(frameExtent.width + 7) / 8, (frameExtent.height + 7) / 8};
    nativeGroups = {(nativeExtent.width + 7) / 8, (nativeExtent.height + 7) / 8};
    updateJitter(frame, frameTarget.readbacks, phases);
    return {};
}

void Renderer::Impl::declareTaau(bool reset) {
    if (!upscaled) {
        ids.output = ids.radiance;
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
    ids.output = createNativeTarget(rhi::Format::Rgba32Float,
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                    "radiance_native");
    const std::uint32_t valid = reset || !taauValid ? 0U : 1U;
    auto pass = graph.addPass("taau", rhi::QueueType::Graphics, [this, valid](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.taau);
        c.commands().pushConstants(
            gpu::TaauParams{.frame = frameAddress,
                            .radiance = storageSlot(c, ids.radiance),
                            .motion = storageSlot(c, ids.motion),
                            .reactive = storageSlot(c, ids.reactive),
                            .position = storageSlot(c, ids.gbuffer[0]),
                            .historyIn = c.device().sampledIndex(c.texture(ids.taauHistoryIn)),
                            .historyOut = storageSlot(c, ids.taauHistoryOut),
                            .output = storageSlot(c, ids.output),
                            .historyValid = valid,
                            .maxHistory = taauMaxHistory});
        c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {ids.radiance, ids.motion, ids.reactive, ids.gbuffer[0]}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    pass.read(ids.taauHistoryIn, rg::Access::SampledRead, kCompute);
    ids.taauHistoryOut = pass.write(ids.taauHistoryOut, rg::Access::StorageWrite, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
    graph.exportTexture(ids.taauHistoryIn, kSampled);
    graph.exportTexture(ids.taauHistoryOut, kSampled);
}

} // namespace kagami::renderer
