// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the libraries of the FSR SDK share (fsr4.cpp, fsr_frame_generation.cpp).

#include "device_impl.hpp"
#include "vendor_library.hpp"

#include <ffx_api.h>
#include <vk/ffx_api_vk.h>

#include <cstdint>
#include <optional>

namespace kagami::rhi {

struct FsrLibrary {
    PfnFfxCreateContext createContext = nullptr;
    PfnFfxDestroyContext destroyContext = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

/// Nullopt if the library `name` does not load or lacks an entry point.
[[nodiscard]] inline std::optional<FsrLibrary> openFsrLibrary(const wchar_t* name) {
    HMODULE module = loadVendorLibrary(name, KAGAMI_FSR_RUNTIME_DIR);
    if (module == nullptr) {
        return std::nullopt;
    }
    const FsrLibrary library{
        .createContext = entryPoint<PfnFfxCreateContext>(module, "ffxCreateContext"),
        .destroyContext = entryPoint<PfnFfxDestroyContext>(module, "ffxDestroyContext"),
        .configure = entryPoint<PfnFfxConfigure>(module, "ffxConfigure"),
        .query = entryPoint<PfnFfxQuery>(module, "ffxQuery"),
        .dispatch = entryPoint<PfnFfxDispatch>(module, "ffxDispatch")};
    if (library.createContext == nullptr || library.destroyContext == nullptr ||
        library.configure == nullptr || library.query == nullptr || library.dispatch == nullptr) {
        return std::nullopt;
    }
    return library;
}

[[nodiscard]] inline VkDeviceContext fsrDevice(const Device::Impl& d) {
    return {.vkDevice = d.device,
            .vkPhysicalDevice = d.physicalDevice,
            .vkDeviceProcAddr = vkGetDeviceProcAddr};
}

[[nodiscard]] inline FfxApiResource fsrResource(const TextureRecord& texture, std::uint32_t state) {
    const bool storage = state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    // Vulkan images are pointers here on every 64-bit target.
    return ffxApiGetResourceVK(
        texture.image,
        {.type = FFX_API_RESOURCE_TYPE_TEXTURE2D,
         .format = ffxApiGetSurfaceFormatVK(vk::toVk(texture.format)),
         .width = texture.width,
         .height = texture.height,
         .depth = 1,
         .mipCount = 1,
         .flags = FFX_API_RESOURCE_FLAGS_NONE,
         .usage = storage ? static_cast<std::uint32_t>(FFX_API_RESOURCE_USAGE_UAV)
                          : static_cast<std::uint32_t>(FFX_API_RESOURCE_USAGE_READ_ONLY)},
        state);
}

} // namespace kagami::rhi
