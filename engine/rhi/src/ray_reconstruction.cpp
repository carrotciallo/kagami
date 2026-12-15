// SPDX-License-Identifier: Apache-2.0
#include "device_impl.hpp"

#ifdef KAGAMI_HAS_NGX
#include <nvsdk_ngx_helpers_vk.h>

// The RR helper uses the Vulkan resource types and checks above.
#include <nvsdk_ngx_helpers_dlssd_vk.h>

#include <array>
#include <cmath>
#include <new>
#endif

namespace kagami::rhi {
#ifdef KAGAMI_HAS_NGX
struct Device::Impl::NgxState {
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    unsigned width = 0, height = 0;
    bool initialized = false;
    bool failed = false;
};
#endif

void Device::Impl::releaseNgx() {
#ifdef KAGAMI_HAS_NGX
    if (!ngx)
        return;
    if (ngx->feature)
        NVSDK_NGX_VULKAN_ReleaseFeature(ngx->feature);
    if (ngx->params)
        NVSDK_NGX_VULKAN_DestroyParameters(ngx->params);
    if (ngx->initialized)
        NVSDK_NGX_VULKAN_Shutdown1(device);
    delete ngx;
    ngx = nullptr;
#endif
}

Result<void> Device::resetRayReconstruction() {
    if (impl_->ngx == nullptr) {
        return {};
    }
    if (auto idle = waitIdle(); !idle) {
        return idle;
    }
    impl_->releaseNgx();
    return {};
}

bool CommandList::tryRayReconstruction(const RayReconstruction& frame) {
    const auto& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "tryRayReconstruction() inside dynamic rendering");
#ifndef KAGAMI_HAS_NGX
    (void)s;
    (void)frame;
    return false;
#else
    auto& d = *s.device;
    if (s.queue != QueueType::Graphics || !std::isfinite(frame.preExposure) ||
        frame.preExposure <= 0)
        return false;
    if (!d.ngxExtensions)
        return false;
    if (!d.ngx) {
        d.ngx = new (std::nothrow) Device::Impl::NgxState{};
        if (!d.ngx)
            return false;
        auto& state = *d.ngx;
        // The externally installed feature library is not part of the executable.
        const wchar_t* featurePath = KAGAMI_NGX_FEATURE_DIR;
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo.Path = &featurePath;
        info.PathListInfo.Length = 1;
        const auto init = NVSDK_NGX_VULKAN_Init_with_ProjectID(
            "a763ed46-672b-4110-b3a7-442d6fe1c153", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "Kagami", L".",
            d.instance, d.physicalDevice, d.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr,
            &info);
        state.initialized = NVSDK_NGX_SUCCEED(init);
        int available = 0;
        state.failed = !state.initialized ||
                       NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&state.params)) ||
                       NVSDK_NGX_FAILED(state.params->Get(
                           NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &available)) ||
                       !available;
    }
    auto& state = *d.ngx;
    if (state.failed)
        return false;
    const auto& out = d.texture(frame.output);
    const auto w = out.width, h = out.height;
    if (state.feature && (w != state.width || h != state.height))
        return false;
    const std::array handles{frame.color,           frame.diffuseAlbedo, frame.specularAlbedo,
                             frame.normalRoughness, frame.depth,         frame.motion,
                             frame.output};
    std::array<NVSDK_NGX_Resource_VK, 7> resources{};
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto& t = d.texture(handles[i]);
        const bool write = i == 6;
        if (t.width != w || t.height != h || t.volume || t.mipLevels != 1 ||
            (!write && t.image == out.image))
            return false;
        resources[i] = NVSDK_NGX_Create_ImageView_Resource_VK(
            t.view, t.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, vk::toVk(t.format), w, h,
            write);
    }
    // NGX can replace both bind points, including on a failed evaluation.
    detail::openCommandList(state_, frame_).globalSetBound.fill(false);
    const bool first = !state.feature;
    if (first) {
        NVSDK_NGX_DLSSD_Create_Params cp{};
        cp.InWidth = cp.InTargetWidth = w;
        cp.InHeight = cp.InTargetHeight = h;
        cp.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        cp.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
        cp.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_Linear;
        cp.InFeatureCreateFlags =
            NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        state.width = w;
        state.height = h;
        if (NVSDK_NGX_FAILED(NGX_VULKAN_CREATE_DLSSD_EXT1(d.device, s.commandBuffer, 1, 1,
                                                          &state.feature, state.params, &cp))) {
            state.failed = true;
            return false;
        }
    }
    NVSDK_NGX_VK_DLSSD_Eval_Params eval{};
    eval.pInColor = &resources[0];
    eval.pInDiffuseAlbedo = &resources[1];
    eval.pInSpecularAlbedo = &resources[2];
    eval.pInNormals = &resources[3];
    eval.pInDepth = &resources[4];
    eval.pInMotionVectors = &resources[5];
    eval.pInOutput = &resources[6];
    eval.InRenderSubrectDimensions = {w, h};
    eval.InReset = first || frame.reset;
    eval.InJitterOffsetX = frame.jitterX;
    eval.InJitterOffsetY = frame.jitterY;
    eval.InPreExposure = frame.preExposure;
    eval.InExposureScale = 1;
    eval.InMVScaleX = eval.InMVScaleY = 1;
    auto view = frame.worldToView;
    auto clip = frame.viewToClip;
    eval.pInWorldToViewMatrix = view.data();
    eval.pInViewToClipMatrix = clip.data();
    state.failed = NVSDK_NGX_FAILED(
        NGX_VULKAN_EVALUATE_DLSSD_EXT(s.commandBuffer, state.feature, state.params, &eval));
    return !state.failed;
#endif
}
} // namespace kagami::rhi
