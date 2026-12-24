// SPDX-License-Identifier: Apache-2.0
// DLSS super resolution and ray reconstruction through NGX (docs/rendering.md §7.5–§7.6).

#ifdef KAGAMI_HAS_NGX
#include "ngx.hpp"

// The ray reconstruction helper uses the Vulkan resource types and checks of ngx.hpp.
#include <kagami/core/log.hpp>

#include <nvsdk_ngx_helpers_dlssd_vk.h>

#include <cmath>
#else
#include "device_impl.hpp"
#endif

namespace kagami::rhi {

#ifdef KAGAMI_HAS_NGX
namespace {

using Feature = Device::Impl::NgxState::Feature;

// Distinct bits of a signed parameter.
constexpr int kCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR +
                             NVSDK_NGX_DLSS_Feature_Flags_MVLowRes +
                             NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;

[[nodiscard]] const char* availableKey(DlssFeature feature) {
    switch (feature) {
    case DlssFeature::SuperResolution:
        return NVSDK_NGX_Parameter_SuperSampling_Available;
    case DlssFeature::RayReconstruction:
        return NVSDK_NGX_Parameter_SuperSamplingDenoising_Available;
    }
    return "";
}

/// The mode picks a model. Dynamic resolution may render below its scale.
[[nodiscard]] NVSDK_NGX_PerfQuality_Value qualityFor(const Feature& feature) {
    if (feature.input == feature.output) {
        return NVSDK_NGX_PerfQuality_Value_DLAA;
    }
    const float scale =
        static_cast<float>(feature.input.width) / static_cast<float>(feature.output.width);
    if (scale > 0.62F) {
        return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    }
    return scale > 0.54F ? NVSDK_NGX_PerfQuality_Value_Balanced
                         : NVSDK_NGX_PerfQuality_Value_MaxPerf;
}

/// Records a failure of `feature`, if `result` is one. Returns whether it succeeded.
[[nodiscard]] bool succeeded(NVSDK_NGX_Result result, std::string_view step, Feature& feature) {
    if (NVSDK_NGX_SUCCEED(result)) {
        return true;
    }
    logWarn("rhi: {} DLSS for {}x{} to {}x{} failed with {:#x}", step, feature.input.width,
            feature.input.height, feature.output.width, feature.output.height,
            static_cast<std::uint32_t>(result));
    feature.failed = true;
    return false;
}

/// Before its dispatches, NGX clears the output and, at a new render extent, copies weights again
/// into buffers that earlier evaluations filled and read.
void allowTransfers(VkCommandBuffer commandBuffer) {
    const VkMemoryBarrier2 transfers{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .memoryBarrierCount = 1,
                                      .pMemoryBarriers = &transfers};
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

/// The resources of an Upscale, which the evaluation parameters point to.
struct UpscaleResources {
    NVSDK_NGX_Resource_VK color;
    NVSDK_NGX_Resource_VK depth;
    NVSDK_NGX_Resource_VK motion;
    NVSDK_NGX_Resource_VK reactive;
    NVSDK_NGX_Resource_VK output;

    UpscaleResources(const Device::Impl& d, const CommandList::Upscale& frame)
        : color(ngxResource(d.texture(frame.color), false)),
          depth(ngxResource(d.texture(frame.depth), false)),
          motion(ngxResource(d.texture(frame.motion), false)),
          reactive(ngxResource(d.texture(frame.reactive), false)),
          output(ngxResource(d.texture(frame.output), true)) {}
};

/// What the evaluation parameters of both features share.
template <typename Eval>
void fillShared(Eval& eval, UpscaleResources& resources, const CommandList::Upscale& frame,
                bool reset) {
    eval.pInDepth = &resources.depth;
    eval.pInMotionVectors = &resources.motion;
    eval.pInBiasCurrentColorMask = &resources.reactive;
    // NGX wants the offset of the image, the opposite of that of the sample.
    eval.InJitterOffsetX = -frame.jitter[0];
    eval.InJitterOffsetY = -frame.jitter[1];
    eval.InRenderSubrectDimensions = {frame.extent.width, frame.extent.height};
    eval.InReset = reset ? 1 : 0;
    eval.InMVScaleX = 1.0F;
    eval.InMVScaleY = 1.0F;
    // The colours carry the exposure already: DLSS divides by the first and applies the second.
    eval.InPreExposure = frame.exposure;
    eval.InExposureScale = frame.exposure;
}

/// The prepared feature of a frame; null after a failure.
[[nodiscard]] Feature* preparedFeature(const Device::Impl& d, DlssFeature kind,
                                       const CommandList::Upscale& frame) {
    KAGAMI_ASSERT(d.ngx != nullptr && d.ngx->feature(kind).params != nullptr,
                  "DLSS without a prepareDlss() that returned true");
    auto& feature = d.ngx->feature(kind);
    KAGAMI_ASSERT(std::isfinite(frame.exposure) && frame.exposure > 0.0F,
                  "DLSS needs a positive exposure");
    KAGAMI_ASSERT(frame.extent.width <= feature.input.width &&
                      frame.extent.height <= feature.input.height,
                  "DLSS above the prepared input extent");
    return feature.failed ? nullptr : &feature;
}

} // namespace
#endif

bool Device::dlssAvailable([[maybe_unused]] DlssFeature feature) {
    if (!impl_->ngxExtensions) { // Also of a build without NGX.
        return false;
    }
#ifdef KAGAMI_HAS_NGX
    auto* ngx = Impl::NgxState::open(*impl_);
    return ngx != nullptr && Impl::NgxState::prepare(ngx->feature(feature), availableKey(feature));
#else
    return false;
#endif
}

Result<bool> Device::prepareDlss(DlssFeature feature, [[maybe_unused]] platform::Extent input,
                                 [[maybe_unused]] platform::Extent output) {
    if (!dlssAvailable(feature)) {
        return false;
    }
#ifdef KAGAMI_HAS_NGX
    auto& state = impl_->ngx->feature(feature);
    if (state.input != input || state.output != output) {
        if (state.handle != nullptr) {
            if (auto idle = waitIdle(); !idle) {
                return std::unexpected(idle.error());
            }
        }
        Impl::NgxState::release(state);
        if (!dlssAvailable(feature)) {
            return false;
        }
        state.input = input;
        state.output = output;
    }
    return !state.failed;
#else
    return false;
#endif
}

Result<void> Device::releaseDlss([[maybe_unused]] DlssFeature feature) {
    if (impl_->ngx == nullptr) {
        return {};
    }
#ifdef KAGAMI_HAS_NGX
    auto& state = impl_->ngx->feature(feature);
    if (state.failed) { // Kept: these extents are not tried again.
        return {};
    }
    if (state.handle != nullptr) {
        if (auto idle = waitIdle(); !idle) {
            return idle;
        }
    }
    Impl::NgxState::release(state);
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
    auto* feature = preparedFeature(d, DlssFeature::SuperResolution, frame);
    if (feature == nullptr) {
        return false;
    }
    // NGX can replace both bind points, including on a failed evaluation.
    detail::openCommandList(state_, frame_).globalSetBound.fill(false);
    const bool first = feature->handle == nullptr;
    if (first) {
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth = feature->input.width;
        create.Feature.InHeight = feature->input.height;
        create.Feature.InTargetWidth = feature->output.width;
        create.Feature.InTargetHeight = feature->output.height;
        create.Feature.InPerfQualityValue = qualityFor(*feature);
        create.InFeatureCreateFlags = kCreateFlags;
        if (!succeeded(NGX_VULKAN_CREATE_DLSS_EXT1(d.device, s.commandBuffer, 1, 1,
                                                   &feature->handle, feature->params, &create),
                       "creating", *feature)) {
            return false;
        }
    }
    allowTransfers(s.commandBuffer);
    UpscaleResources resources(d, frame);
    NVSDK_NGX_VK_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = &resources.color;
    eval.Feature.pInOutput = &resources.output;
    fillShared(eval, resources, frame, first || frame.reset);
    return succeeded(
        NGX_VULKAN_EVALUATE_DLSS_EXT(s.commandBuffer, feature->handle, feature->params, &eval),
        "evaluating", *feature);
#endif
}

bool CommandList::tryRayReconstruction(const Upscale& frame, const ReconstructionGuides& guides) {
    const auto& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "tryRayReconstruction() inside dynamic rendering");
#ifndef KAGAMI_HAS_NGX
    (void)s;
    (void)frame;
    (void)guides;
    return false;
#else
    const auto& d = *s.device;
    auto* feature = preparedFeature(d, DlssFeature::RayReconstruction, frame);
    if (feature == nullptr) {
        return false;
    }
    // NGX can replace both bind points, including on a failed evaluation.
    detail::openCommandList(state_, frame_).globalSetBound.fill(false);
    const bool first = feature->handle == nullptr;
    if (first) {
        NVSDK_NGX_DLSSD_Create_Params create{};
        create.InWidth = feature->input.width;
        create.InHeight = feature->input.height;
        create.InTargetWidth = feature->output.width;
        create.InTargetHeight = feature->output.height;
        create.InPerfQualityValue = qualityFor(*feature);
        create.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        create.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
        create.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_HW;
        create.InFeatureCreateFlags = kCreateFlags;
        if (!succeeded(NGX_VULKAN_CREATE_DLSSD_EXT1(d.device, s.commandBuffer, 1, 1,
                                                    &feature->handle, feature->params, &create),
                       "creating", *feature)) {
            return false;
        }
    }
    allowTransfers(s.commandBuffer);
    UpscaleResources resources(d, frame);
    NVSDK_NGX_Resource_VK diffuse = ngxResource(d.texture(guides.diffuseAlbedo), false);
    NVSDK_NGX_Resource_VK specular = ngxResource(d.texture(guides.specularAlbedo), false);
    NVSDK_NGX_Resource_VK normal = ngxResource(d.texture(guides.normalRoughness), false);
    auto view = guides.worldToView;
    auto clip = guides.viewToClip;
    NVSDK_NGX_VK_DLSSD_Eval_Params eval{};
    eval.pInColor = &resources.color;
    eval.pInOutput = &resources.output;
    eval.pInDiffuseAlbedo = &diffuse;
    eval.pInSpecularAlbedo = &specular;
    eval.pInNormals = &normal;
    eval.pInWorldToViewMatrix = view.data();
    eval.pInViewToClipMatrix = clip.data();
    fillShared(eval, resources, frame, first || frame.reset);
    return succeeded(
        NGX_VULKAN_EVALUATE_DLSSD_EXT(s.commandBuffer, feature->handle, feature->params, &eval),
        "evaluating", *feature);
#endif
}

} // namespace kagami::rhi
