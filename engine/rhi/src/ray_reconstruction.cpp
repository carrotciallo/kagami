// SPDX-License-Identifier: Apache-2.0
#ifdef KAGAMI_HAS_NGX
#include "ngx.hpp"

// The RR helper uses the Vulkan resource types and checks of ngx.hpp.
#include <nvsdk_ngx_helpers_dlssd_vk.h>

#include <array>
#include <cmath>
#else
#include "device_impl.hpp"
#endif

namespace kagami::rhi {

Result<void> Device::resetRayReconstruction() {
    if (impl_->ngx == nullptr) {
        return {};
    }
    if (auto idle = waitIdle(); !idle) {
        return idle;
    }
#ifdef KAGAMI_HAS_NGX
    Impl::NgxState::release(impl_->ngx->rayReconstruction);
#endif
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
        frame.preExposure <= 0) {
        return false;
    }
    auto* ngx = Device::Impl::NgxState::open(d);
    if (ngx == nullptr ||
        !Device::Impl::NgxState::prepare(ngx->rayReconstruction,
                                         NVSDK_NGX_Parameter_SuperSamplingDenoising_Available)) {
        return false;
    }
    auto& state = ngx->rayReconstruction;
    if (state.failed) {
        return false;
    }
    const auto& out = d.texture(frame.output);
    const auto w = out.width;
    const auto h = out.height;
    const bool first = state.handle == nullptr;
    if (!first && (w != state.output.width || h != state.output.height)) {
        return false;
    }
    const std::array handles{frame.color,           frame.diffuseAlbedo, frame.specularAlbedo,
                             frame.normalRoughness, frame.depth,         frame.motion,
                             frame.output};
    std::array<NVSDK_NGX_Resource_VK, 7> resources{};
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto& t = d.texture(handles[i]);
        const bool write = i == 6;
        if (t.width != w || t.height != h || t.volume || t.mipLevels != 1 ||
            (!write && t.image == out.image)) {
            return false;
        }
        resources[i] = ngxResource(t, write);
    }
    // NGX can replace both bind points, including on a failed evaluation.
    detail::openCommandList(state_, frame_).globalSetBound.fill(false);
    if (first) {
        NVSDK_NGX_DLSSD_Create_Params cp{};
        cp.InWidth = cp.InTargetWidth = w;
        cp.InHeight = cp.InTargetHeight = h;
        cp.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
        cp.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
        cp.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_Linear;
        // Distinct bits of a signed parameter.
        cp.InFeatureCreateFlags =
            NVSDK_NGX_DLSS_Feature_Flags_IsHDR + NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        state.input = state.output = {.width = w, .height = h};
        if (NVSDK_NGX_FAILED(NGX_VULKAN_CREATE_DLSSD_EXT1(d.device, s.commandBuffer, 1, 1,
                                                          &state.handle, state.params, &cp))) {
            state.failed = true;
            return false;
        }
    }
    NVSDK_NGX_VK_DLSSD_Eval_Params eval{};
    eval.pInColor = resources.data();
    eval.pInDiffuseAlbedo = &resources[1];
    eval.pInSpecularAlbedo = &resources[2];
    eval.pInNormals = &resources[3];
    eval.pInDepth = &resources[4];
    eval.pInMotionVectors = &resources[5];
    eval.pInOutput = &resources[6];
    eval.InRenderSubrectDimensions = {w, h};
    eval.InReset = first || frame.reset ? 1 : 0;
    // NGX wants the offset of the image, the opposite of that of the sample.
    eval.InJitterOffsetX = -frame.jitterX;
    eval.InJitterOffsetY = -frame.jitterY;
    eval.InPreExposure = frame.preExposure;
    eval.InExposureScale = 1;
    eval.InMVScaleX = eval.InMVScaleY = 1;
    auto view = frame.worldToView;
    auto clip = frame.viewToClip;
    eval.pInWorldToViewMatrix = view.data();
    eval.pInViewToClipMatrix = clip.data();
    state.failed = NVSDK_NGX_FAILED(
        NGX_VULKAN_EVALUATE_DLSSD_EXT(s.commandBuffer, state.handle, state.params, &eval));
    return !state.failed;
#endif
}
} // namespace kagami::rhi
