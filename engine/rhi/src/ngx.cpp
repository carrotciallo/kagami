// SPDX-License-Identifier: Apache-2.0
#ifdef KAGAMI_HAS_NGX
#include "ngx.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/directories.hpp>

#include <cstdint>
#include <memory>
#include <string>
#else
#include "device_impl.hpp"
#endif

namespace kagami::rhi {

#ifdef KAGAMI_HAS_NGX
Device::Impl::NgxState* Device::Impl::NgxState::open(Device::Impl& device) {
    if (!device.ngxExtensions) {
        return nullptr;
    }
    if (device.ngx == nullptr) {
        device.ngx = std::make_shared<NgxState>();
#ifdef KAGAMI_SHIPPING
        // Packages have the feature libraries next to the program.
        const auto directory = platform::executableDirectory();
        if (!directory) {
            logWarn("rhi: NGX is off, {}", directory.error().message);
            return nullptr;
        }
        const std::wstring features = directory->wstring();
        const wchar_t* featurePath = features.c_str();
#else
        const wchar_t* featurePath = KAGAMI_NGX_FEATURE_DIR;
#endif
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo.Path = &featurePath;
        info.PathListInfo.Length = 1;
        const auto result = NVSDK_NGX_VULKAN_Init_with_ProjectID(
            "a763ed46-672b-4110-b3a7-442d6fe1c153", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "Kagami", L".",
            device.instance, device.physicalDevice, device.device, vkGetInstanceProcAddr,
            vkGetDeviceProcAddr, &info);
        device.ngx->initialized = NVSDK_NGX_SUCCEED(result);
        if (!device.ngx->initialized) {
            logWarn("rhi: NGX is off, starting it failed with {:#x}",
                    static_cast<std::uint32_t>(result));
        }
    }
    return device.ngx->initialized ? device.ngx.get() : nullptr;
}

bool Device::Impl::NgxState::prepare(const char* availableKey) {
    if (params == nullptr && !unsupported) {
        int available = 0;
        unsupported = NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&params)) ||
                      NVSDK_NGX_FAILED(params->Get(availableKey, &available)) || available == 0;
        if (unsupported) {
            logInfo("rhi: NGX reports no {}", availableKey);
        }
    }
    return !unsupported;
}

void Device::Impl::NgxState::release() {
    if (handle != nullptr) {
        NVSDK_NGX_VULKAN_ReleaseFeature(handle);
    }
    if (params != nullptr) {
        NVSDK_NGX_VULKAN_DestroyParameters(params);
    }
    handle = nullptr;
    params = nullptr;
}

NVSDK_NGX_Resource_VK ngxResource(const TextureRecord& texture, bool write) {
    return NVSDK_NGX_Create_ImageView_Resource_VK(
        texture.view, texture.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        vk::toVk(texture.format), texture.width, texture.height, write);
}
#endif

void Device::Impl::releaseNgx() {
#ifdef KAGAMI_HAS_NGX
    if (ngx == nullptr) {
        return;
    }
    ngx->release();
    if (ngx->initialized) {
        NVSDK_NGX_VULKAN_Shutdown1(device);
    }
    ngx.reset();
#endif
}

} // namespace kagami::rhi
