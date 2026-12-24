// SPDX-License-Identifier: Apache-2.0
// Intel XeSS super resolution through the library of the XeSS SDK (docs/rendering.md §7.8).

#ifdef KAGAMI_HAS_XESS
#include "vendor_library.hpp"
#include "vendor_upscalers.hpp"

#include <kagami/core/log.hpp>

#include <xess/xess_vk.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::rhi {

struct Device::Impl::XessState {
    decltype(&xessVKCreateContext) createContext = nullptr;
    decltype(&xessDestroyContext) destroyContext = nullptr;
    decltype(&xessSetLoggingCallback) setLoggingCallback = nullptr;
    decltype(&xessVKInit) init = nullptr;
    decltype(&xessVKExecute) execute = nullptr;
    xess_context_handle_t context = nullptr;
};

namespace {

using Impl = Device::Impl;

/// Positive codes are warnings.
[[nodiscard]] bool succeeded(xess_result_t result, std::string_view step) {
    if (result >= XESS_RESULT_SUCCESS) {
        return true;
    }
    logWarn("rhi: {} XeSS failed with {}", step, static_cast<int>(result));
    return false;
}

#ifndef KAGAMI_SHIPPING
void logMessage(const char* message, xess_logging_level_t level) {
    if (level == XESS_LOGGING_LEVEL_ERROR) {
        logError("rhi: XeSS: {}", message);
    } else {
        logWarn("rhi: XeSS: {}", message);
    }
}
#endif

[[nodiscard]] xess_vk_image_view_info view(const TextureRecord& texture) {
    return {.imageView = texture.view,
            .image = texture.image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            .format = vk::toVk(texture.format),
            .width = texture.width,
            .height = texture.height};
}

[[nodiscard]] bool available(Impl& d, VendorUpscaler /*upscaler*/) {
    return d.xess != nullptr;
}

[[nodiscard]] bool create(const Impl& d, const VendorFeature& feature) {
    auto& state = *d.xess;
    if (!succeeded(state.createContext(d.instance, d.physicalDevice, d.device, &state.context),
                   "creating")) {
        return false;
    }
#ifndef KAGAMI_SHIPPING
    state.setLoggingCallback(state.context, XESS_LOGGING_LEVEL_WARNING, logMessage);
#endif
    xess_vk_init_params_t init{};
    init.outputResolution = {feature.output.width, feature.output.height};
    // Accepts every input from half the output extent to all of it, as dynamic resolution needs.
    // The setting does not change the image.
    init.qualitySetting = XESS_QUALITY_SETTING_BALANCED;
    init.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
    if (!succeeded(state.init(state.context, &init), "initializing")) {
        state.destroyContext(state.context);
        return false;
    }
    return true;
}

[[nodiscard]] bool upscale(Impl& d, VkCommandBuffer commandBuffer, VendorUpscaler upscaler,
                           const CommandList::Upscale& frame,
                           const CommandList::ReconstructionGuides* /*guides*/) {
    auto& feature = d.vendorFeature(upscaler);
    const bool first = !feature.created;
    if (first) {
        feature.created = create(d, feature);
        if (!feature.created) {
            return false;
        }
    }
    xess_vk_execute_params_t execute{};
    execute.colorTexture = view(d.texture(frame.color));
    execute.velocityTexture = view(d.texture(frame.motion));
    execute.depthTexture = view(d.texture(frame.depth));
    execute.responsivePixelMaskTexture = view(d.texture(frame.reactive));
    execute.outputTexture = view(d.texture(frame.output));
    // The offset of the image, the opposite of that of the sample.
    execute.jitterOffsetX = -frame.jitter[0];
    execute.jitterOffsetY = -frame.jitter[1];
    execute.exposureScale = 1.0F; // The colors carry it already.
    execute.resetHistory = frame.reset || first ? 1 : 0;
    execute.inputWidth = frame.extent.width;
    execute.inputHeight = frame.extent.height;
    return succeeded(d.xess->execute(d.xess->context, commandBuffer, &execute), "evaluating");
}

void release(const Impl& d, VendorUpscaler /*upscaler*/) {
    d.xess->destroyContext(d.xess->context);
}

} // namespace

void Device::Impl::openXess(void* features, std::vector<const char*>& extensions) {
    HMODULE library = loadVendorLibrary(L"libxess.dll", KAGAMI_XESS_RUNTIME_DIR);
    if (library == nullptr) {
        logInfo("rhi: XeSS is off, its library did not load");
        return;
    }
    const auto instanceExtensions = entryPoint<decltype(&xessVKGetRequiredInstanceExtensions)>(
        library, "xessVKGetRequiredInstanceExtensions");
    const auto deviceExtensions = entryPoint<decltype(&xessVKGetRequiredDeviceExtensions)>(
        library, "xessVKGetRequiredDeviceExtensions");
    const auto deviceFeatures = entryPoint<decltype(&xessVKGetRequiredDeviceFeatures)>(
        library, "xessVKGetRequiredDeviceFeatures");
    const XessState state{
        .createContext = entryPoint<decltype(&xessVKCreateContext)>(library, "xessVKCreateContext"),
        .destroyContext = entryPoint<decltype(&xessDestroyContext)>(library, "xessDestroyContext"),
        .setLoggingCallback =
            entryPoint<decltype(&xessSetLoggingCallback)>(library, "xessSetLoggingCallback"),
        .init = entryPoint<decltype(&xessVKInit)>(library, "xessVKInit"),
        .execute = entryPoint<decltype(&xessVKExecute)>(library, "xessVKExecute")};
    if (instanceExtensions == nullptr || deviceExtensions == nullptr || deviceFeatures == nullptr ||
        state.createContext == nullptr || state.destroyContext == nullptr ||
        state.setLoggingCallback == nullptr || state.init == nullptr || state.execute == nullptr) {
        logWarn("rhi: XeSS is off, its library lacks entry points");
        return;
    }
    // Version 2.0.2 needs no instance extension; the instance exists by now.
    std::uint32_t count = 0;
    std::uint32_t apiVersion = 0;
    const char* const* names = nullptr;
    if (instanceExtensions(&count, &names, &apiVersion) != XESS_RESULT_SUCCESS || count != 0 ||
        apiVersion > VK_API_VERSION_1_4 ||
        deviceExtensions(instance, physicalDevice, &count, &names) != XESS_RESULT_SUCCESS ||
        deviceFeatures(instance, physicalDevice, &features) != XESS_RESULT_SUCCESS) {
        logInfo("rhi: XeSS does not support this GPU or driver");
        return;
    }
    for (const char* name : std::span(names, count)) {
        if (!std::ranges::contains(extensions, std::string_view(name))) {
            extensions.push_back(name);
        }
    }
    xess = std::make_shared<XessState>(state);
}

const VendorBackend kXessBackend{.available = available, .upscale = upscale, .release = release};

} // namespace kagami::rhi
#endif
