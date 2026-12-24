// SPDX-License-Identifier: Apache-2.0
// DLSS super resolution through NGX (docs/rendering.md §7.5).

#ifdef KAGAMI_HAS_NGX
#include "ngx.hpp"

#include <kagami/core/log.hpp>

#include <array>
#include <cmath>
#else
#include "device_impl.hpp"
#endif

namespace kagami::rhi {

#ifdef KAGAMI_HAS_NGX
namespace {

/// The mode picks a model. Dynamic resolution may render below its scale.
[[nodiscard]] NVSDK_NGX_PerfQuality_Value qualityFor(platform::Extent input,
                                                     platform::Extent output) {
    if (input == output) {
        return NVSDK_NGX_PerfQuality_Value_DLAA;
    }
    const float scale = static_cast<float>(input.width) / static_cast<float>(output.width);
    if (scale > 0.62F) {
        return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    }
    return scale > 0.54F ? NVSDK_NGX_PerfQuality_Value_Balanced
                         : NVSDK_NGX_PerfQuality_Value_MaxPerf;
}

} // namespace
#endif

bool Device::dlssAvailable() {
    if (!impl_->ngxExtensions) { // Also of a build without NGX.
        return false;
    }
#ifdef KAGAMI_HAS_NGX
    auto* ngx = Impl::NgxState::open(*impl_);
    return ngx != nullptr && Impl::NgxState::prepare(ngx->superResolution,
                                                     NVSDK_NGX_Parameter_SuperSampling_Available);
#else
    return false;
#endif
}

Result<bool> Device::prepareDlss([[maybe_unused]] platform::Extent input,
                                 [[maybe_unused]] platform::Extent output) {
    if (!dlssAvailable()) {
        return false;
    }
#ifdef KAGAMI_HAS_NGX
    auto& feature = impl_->ngx->superResolution;
    if (feature.input != input || feature.output != output) {
        if (feature.handle != nullptr) {
            if (auto idle = waitIdle(); !idle) {
                return std::unexpected(idle.error());
            }
        }
        Impl::NgxState::release(feature);
        if (!dlssAvailable()) {
            return false;
        }
        feature.input = input;
        feature.output = output;
    }
    return !feature.failed;
#else
    return false;
#endif
}

Result<void> Device::releaseDlss() {
    if (impl_->ngx == nullptr) {
        return {};
    }
#ifdef KAGAMI_HAS_NGX
    auto& feature = impl_->ngx->superResolution;
    if (feature.failed) { // Kept: these extents are not tried again.
        return {};
    }
    if (feature.handle != nullptr) {
        if (auto idle = waitIdle(); !idle) {
            return idle;
        }
    }
    Impl::NgxState::release(feature);
#endif
    return {};
}

bool CommandList::tryDlss(const Upscale& frame) {
    const auto& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "tryDlss() inside dynamic rendering");
#ifndef KAGAMI_HAS_NGX
    (void)s;
    (void)frame;
    return false;
#else
    const auto& d = *s.device;
    KAGAMI_ASSERT(d.ngx != nullptr && d.ngx->superResolution.params != nullptr,
                  "tryDlss() without a prepareDlss() that returned true");
    auto& feature = d.ngx->superResolution;
    if (feature.failed) {
        return false;
    }
    KAGAMI_ASSERT(std::isfinite(frame.exposure) && frame.exposure > 0.0F,
                  "tryDlss() needs a positive exposure");
    KAGAMI_ASSERT(frame.extent.width <= feature.input.width &&
                      frame.extent.height <= feature.input.height,
                  "tryDlss() above the prepared input extent");
    // NGX can replace both bind points, including on a failed evaluation.
    detail::openCommandList(state_, frame_).globalSetBound.fill(false);
    const bool first = feature.handle == nullptr;
    if (first) {
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth = feature.input.width;
        create.Feature.InHeight = feature.input.height;
        create.Feature.InTargetWidth = feature.output.width;
        create.Feature.InTargetHeight = feature.output.height;
        create.Feature.InPerfQualityValue = qualityFor(feature.input, feature.output);
        // Distinct bits of a signed parameter.
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR +
                                      NVSDK_NGX_DLSS_Feature_Flags_MVLowRes +
                                      NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        const auto created = NGX_VULKAN_CREATE_DLSS_EXT1(d.device, s.commandBuffer, 1, 1,
                                                         &feature.handle, feature.params, &create);
        if (NVSDK_NGX_FAILED(created)) {
            logWarn("rhi: creating DLSS for {}x{} to {}x{} failed with {:#x}", feature.input.width,
                    feature.input.height, feature.output.width, feature.output.height,
                    static_cast<std::uint32_t>(created));
            feature.failed = true;
            return false;
        }
    }
    // NGX clears the output before its dispatches write it.
    const VkMemoryBarrier2 clear{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                 .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT,
                                 .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .memoryBarrierCount = 1,
                                      .pMemoryBarriers = &clear};
    vkCmdPipelineBarrier2(s.commandBuffer, &dependency);
    NVSDK_NGX_Resource_VK color = ngxResource(d.texture(frame.color), false);
    NVSDK_NGX_Resource_VK depth = ngxResource(d.texture(frame.depth), false);
    NVSDK_NGX_Resource_VK motion = ngxResource(d.texture(frame.motion), false);
    NVSDK_NGX_Resource_VK reactive = ngxResource(d.texture(frame.reactive), false);
    NVSDK_NGX_Resource_VK output = ngxResource(d.texture(frame.output), true);
    NVSDK_NGX_VK_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = &color;
    eval.Feature.pInOutput = &output;
    eval.pInDepth = &depth;
    eval.pInMotionVectors = &motion;
    eval.pInBiasCurrentColorMask = &reactive;
    // NGX wants the offset of the image, the opposite of that of the sample.
    eval.InJitterOffsetX = -frame.jitter[0];
    eval.InJitterOffsetY = -frame.jitter[1];
    eval.InRenderSubrectDimensions = {frame.extent.width, frame.extent.height};
    eval.InReset = first || frame.reset ? 1 : 0;
    eval.InMVScaleX = 1.0F;
    eval.InMVScaleY = 1.0F;
    // The colours carry the exposure already: DLSS divides by the first and applies the second.
    eval.InPreExposure = frame.exposure;
    eval.InExposureScale = frame.exposure;
    const auto evaluated =
        NGX_VULKAN_EVALUATE_DLSS_EXT(s.commandBuffer, feature.handle, feature.params, &eval);
    if (NVSDK_NGX_FAILED(evaluated)) {
        logWarn("rhi: evaluating DLSS failed with {:#x}", static_cast<std::uint32_t>(evaluated));
        feature.failed = true;
        return false;
    }
    return true;
#endif
}

} // namespace kagami::rhi
