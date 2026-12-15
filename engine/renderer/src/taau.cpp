// SPDX-License-Identifier: Apache-2.0
// TAAU (docs/rendering.md §7.1–§7.2): internal extent and jitter per frame, and the taau pass
// that upscales the scene radiance to the native extent.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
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

/// Per-axis internal size: `native * scale` rounded to a multiple of 8 px (§7.3).
[[nodiscard]] std::uint32_t internalSize(std::uint32_t native, float scale) {
    const auto blocks = std::lround(static_cast<double>(native) * scale / 8.0);
    return std::clamp(static_cast<std::uint32_t>(blocks) * 8U, std::min(8U, native), native);
}

/// Dynamic resolution (§7.3): a frame reads the timings of the frame kFramesInFlight + 1 back.
/// The controller averages DynamicResolution::kSamples frames rendered at the current extent
/// before it decides, holds the lighting time inside [kHysteresis, 1] × budget and aims at kAim ×
/// budget.
constexpr double kHysteresis = 0.9;
constexpr double kAim = 0.95;
constexpr double kProportional = 0.8;
constexpr double kIntegral = 0.2;
constexpr double kIntegralLimit = 1.0;
constexpr float kMinScale = 0.5F;

/// Stage 4 + 5a passes (§2), whose cost scales with the internal pixel count.
[[nodiscard]] bool isLightingPass(std::string_view name) {
    return name.starts_with("di_") || name.starts_with("gi_") || name.starts_with("cache_") ||
           name.starts_with("spec_") || name.starts_with("dn_");
}

} // namespace

float Renderer::Impl::controlScale(const Taau& taau) {
    DynamicResolution& state = dynamicResolution;
    if (!taau.lightingBudgetMs) {
        state = {};
        return taau.renderScale;
    }
    // Another operating point restarts the window: no sample of the old one is comparable.
    if (state.nominal != taau.renderScale || state.budget != *taau.lightingBudgetMs ||
        state.native != nativeExtent) {
        state = {.scale = taau.renderScale,
                 .nominal = taau.renderScale,
                 .budget = *taau.lightingBudgetMs,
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
    std::uint64_t begin = UINT64_MAX;
    std::uint64_t end = 0;
    // Forward translucency (§9.1) shades at the internal extent too, but runs after other passes:
    // its own durations, not part of the lighting span.
    std::uint64_t translucent = 0;
    for (const rg::PassTiming& pass : graph.passTimings()) {
        if (isLightingPass(pass.name)) {
            begin = std::min(begin, pass.begin);
            end = std::max(end, pass.end);
        } else if (pass.name.starts_with("translucent")) {
            translucent += pass.end - pass.begin;
        }
    }
    if (end > begin) {
        state.sumMs +=
            static_cast<double>(end - begin + translucent) * device->timestampPeriod() * 1e-6;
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
    // The lighting cost follows the pixel count, scale squared: the error in log-scale units.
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

Result<void> Renderer::Impl::beginUpscaling(const FrameDesc& frame,
                                            const FrameTarget& frameTarget) {
    const platform::Extent target = frameTarget.extent;
    nativeExtent = target;
    frameExtent = target;
    jitter = {};
    upscaled = std::holds_alternative<Taau>(frame.upscaling);
    std::uint32_t phases = 8;
    if (upscaled) {
        const Taau& taau = std::get<Taau>(frame.upscaling);
        if (std::isnan(taau.renderScale) || taau.renderScale < kMinScale ||
            taau.renderScale > 1.0F) {
            return makeError(ErrorCode::InvalidArgument, "TAAU render scale must be in [0.5, 1]");
        }
        if (taau.lightingBudgetMs &&
            (!std::isfinite(*taau.lightingBudgetMs) || *taau.lightingBudgetMs <= 0.0F)) {
            return makeError(ErrorCode::InvalidArgument, "lighting budget must be positive");
        }
        if (frame.accumulation != Accumulation::Temporal) {
            return makeError(ErrorCode::InvalidArgument, "TAAU needs Temporal accumulation");
        }
        const Readback internal = Readback::Motion | Readback::Visibility | Readback::Depth;
        if ((static_cast<std::uint8_t>(frameTarget.readbacks) &
             static_cast<std::uint8_t>(internal)) != 0) {
            return makeError(ErrorCode::InvalidArgument,
                             "internal-resolution readbacks need NoUpscale");
        }
        allocExtent = {internalSize(target.width, taau.renderScale),
                       internalSize(target.height, taau.renderScale)};
        const float scale = controlScale(taau);
        frameExtent = {internalSize(target.width, scale), internalSize(target.height, scale)};
        if (taau.lightingBudgetMs) {
            const std::uint64_t frameIndex = device->frameIndex();
            dynamicResolution.rendered.at(frameIndex % dynamicResolution.rendered.size()) = {
                .frame = frameIndex + 1, .extent = frameExtent};
        }
        // phaseCount = clamp(8 * (native / internal)^2, 8, 32), the ratio taken over the area.
        const double ratio = (static_cast<double>(target.width) * target.height) /
                             (static_cast<double>(frameExtent.width) * frameExtent.height);
        phases = std::clamp(static_cast<std::uint32_t>(std::lround(8.0 * ratio)), 8U, 32U);
        taauMaxHistory = static_cast<float>(std::max(16U, phases));
        if (!taauHistory[0].texture.isValid() || taauExtent.width != target.width ||
            taauExtent.height != target.height) {
            taauValid = false;
            taauExtent = {};
            if (auto drained = drainRetired(*device, retireHistoryTextures(*device, taauHistory));
                !drained) {
                return drained;
            }
            auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
                return rhi::TextureDesc{.width = target.width,
                                        .height = target.height,
                                        .format = rhi::Format::Rgba16Float,
                                        .usage =
                                            rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled,
                                        .category = rhi::MemoryCategory::TransientTargets,
                                        .debugName = "taau_history"};
            });
            if (!next) {
                return std::unexpected(next.error());
            }
            taauHistory = *next;
            taauExtent = target;
        }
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
