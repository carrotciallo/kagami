// SPDX-License-Identifier: Apache-2.0
// DLSS super resolution and ray reconstruction through NGX (docs/rendering.md §7.5–§7.6).

#ifdef KAGAMI_HAS_NGX
#include "ngx.hpp"
#include "vendor_upscalers.hpp"

// The ray reconstruction helper uses the Vulkan resource types and checks of ngx.hpp.
#include <kagami/core/log.hpp>

#include <nvsdk_ngx_helpers_dlssd_vk.h>

namespace kagami::rhi {
namespace {

using Impl = Device::Impl;

// Distinct bits of a signed parameter.
constexpr int kCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR +
                             NVSDK_NGX_DLSS_Feature_Flags_MVLowRes +
                             NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;

[[nodiscard]] const char* availableKey(VendorUpscaler upscaler) {
    return upscaler == VendorUpscaler::Dlss ? NVSDK_NGX_Parameter_SuperSampling_Available
                                            : NVSDK_NGX_Parameter_SuperSamplingDenoising_Available;
}

/// The mode picks a model. Dynamic resolution may render below its scale.
[[nodiscard]] NVSDK_NGX_PerfQuality_Value qualityFor(const VendorFeature& feature) {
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

/// Logs `result` if it is a failure.
[[nodiscard]] bool succeeded(NVSDK_NGX_Result result, std::string_view step) {
    if (NVSDK_NGX_SUCCEED(result)) {
        return true;
    }
    logWarn("rhi: {} a DLSS feature failed with {:#x}", step, static_cast<std::uint32_t>(result));
    return false;
}

/// The resources of an Upscale, which the evaluation parameters point to.
struct UpscaleResources {
    NVSDK_NGX_Resource_VK color;
    NVSDK_NGX_Resource_VK depth;
    NVSDK_NGX_Resource_VK motion;
    NVSDK_NGX_Resource_VK reactive;
    NVSDK_NGX_Resource_VK output;

    UpscaleResources(const Impl& d, const CommandList::Upscale& frame)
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

/// NGX clears its output before its dispatches. When it is created and at a new render extent, it
/// also copies its weights, into buffers that earlier commands filled and read.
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

[[nodiscard]] bool superResolution(Impl& d, VkCommandBuffer commandBuffer, bool reset,
                                   const CommandList::Upscale& frame) {
    auto& feature = d.ngx->feature(VendorUpscaler::Dlss);
    auto& shared = d.vendorFeature(VendorUpscaler::Dlss);
    if (!shared.created) {
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth = shared.input.width;
        create.Feature.InHeight = shared.input.height;
        create.Feature.InTargetWidth = shared.output.width;
        create.Feature.InTargetHeight = shared.output.height;
        create.Feature.InPerfQualityValue = qualityFor(shared);
        create.InFeatureCreateFlags = kCreateFlags;
        shared.created =
            succeeded(NGX_VULKAN_CREATE_DLSS_EXT1(d.device, commandBuffer, 1, 1, &feature.handle,
                                                  feature.params, &create),
                      "creating");
        if (!shared.created) {
            return false;
        }
    }
    UpscaleResources resources(d, frame);
    allowTransfers(commandBuffer);
    NVSDK_NGX_VK_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = &resources.color;
    eval.Feature.pInOutput = &resources.output;
    fillShared(eval, resources, frame, reset);
    return succeeded(
        NGX_VULKAN_EVALUATE_DLSS_EXT(commandBuffer, feature.handle, feature.params, &eval),
        "evaluating");
}

[[nodiscard]] bool rayReconstruction(Impl& d, VkCommandBuffer commandBuffer, bool reset,
                                     const CommandList::Upscale& frame,
                                     const CommandList::ReconstructionGuides& guides) {
    auto& feature = d.ngx->feature(VendorUpscaler::DlssRayReconstruction);
    auto& shared = d.vendorFeature(VendorUpscaler::DlssRayReconstruction);
    if (!shared.created) {
        NVSDK_NGX_DLSSD_Create_Params create{};
        create.InWidth = shared.input.width;
        create.InHeight = shared.input.height;
        create.InTargetWidth = shared.output.width;
        create.InTargetHeight = shared.output.height;
        create.InPerfQualityValue = qualityFor(shared);
        create.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        create.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
        create.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_HW;
        create.InFeatureCreateFlags = kCreateFlags;
        shared.created =
            succeeded(NGX_VULKAN_CREATE_DLSSD_EXT1(d.device, commandBuffer, 1, 1, &feature.handle,
                                                   feature.params, &create),
                      "creating");
        if (!shared.created) {
            return false;
        }
    }
    UpscaleResources resources(d, frame);
    allowTransfers(commandBuffer);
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
    fillShared(eval, resources, frame, reset);
    return succeeded(
        NGX_VULKAN_EVALUATE_DLSSD_EXT(commandBuffer, feature.handle, feature.params, &eval),
        "evaluating");
}

[[nodiscard]] bool available(Impl& d, VendorUpscaler upscaler) {
    auto* ngx = Impl::NgxState::open(d);
    return ngx != nullptr &&
           Impl::NgxState::prepare(ngx->feature(upscaler), availableKey(upscaler));
}

[[nodiscard]] bool upscale(Impl& d, VkCommandBuffer commandBuffer, VendorUpscaler upscaler,
                           const CommandList::Upscale& frame,
                           const CommandList::ReconstructionGuides* guides) {
    const bool reset = frame.reset || !d.vendorFeature(upscaler).created;
    return guides == nullptr ? superResolution(d, commandBuffer, reset, frame)
                             : rayReconstruction(d, commandBuffer, reset, frame, *guides);
}

void release(const Impl& d, VendorUpscaler upscaler) {
    Impl::NgxState::release(d.ngx->feature(upscaler));
}

} // namespace

const VendorBackend kNgxBackend{.available = available, .upscale = upscale, .release = release};

} // namespace kagami::rhi
#endif
