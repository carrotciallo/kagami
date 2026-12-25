// SPDX-License-Identifier: Apache-2.0
// AMD FSR 4 through the signed library of the FSR SDK (docs/rendering.md §7.7).

#ifdef KAGAMI_HAS_FSR4
#include "fsr.hpp"
#include "vendor_upscalers.hpp"

#include <kagami/core/log.hpp>

#include <ffx_upscale.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string_view>

namespace kagami::rhi {

struct Device::Impl::Fsr4State {
    FsrLibrary library;
    VkDeviceContext device{}; ///< The library keeps pointers to it.
    ffxContext context = nullptr;
    bool supported = false;
};

namespace {

using Impl = Device::Impl;
using Fsr4State = Impl::Fsr4State;

/// The library also holds FSR 3.1 and 2, which it uses on GPUs that do not run FSR 4.
[[nodiscard]] bool isFsr4(const char* version) {
    return version != nullptr && std::string_view(version).starts_with("4.");
}

[[nodiscard]] bool offersFsr4(Fsr4State& state) {
    std::array<std::uint64_t, 16> ids{};
    std::array<const char*, 16> names{};
    std::uint64_t count = names.size();
    ffxQueryDescGetVersions versions{};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    versions.device = &state.device;
    versions.outputCount = &count;
    versions.versionIds = ids.data();
    versions.versionNames = names.data();
    return state.library.query(nullptr, &versions.header) == FFX_API_RETURN_OK &&
           std::ranges::any_of(names, isFsr4);
}

[[nodiscard]] std::shared_ptr<Fsr4State> open(const Impl& d) {
    auto state = std::make_shared<Fsr4State>();
    if (!d.fsr4Features) {
        logInfo("rhi: FSR 4 is off, the device lacks features that it needs");
        return state;
    }
    const auto library = openFsrLibrary(L"amd_fidelityfx_upscaler_vk.dll");
    if (!library) {
        logInfo("rhi: FSR 4 is off, its library did not load");
        return state;
    }
    state->library = *library;
    state->device = fsrDevice(d);
    state->supported = offersFsr4(*state);
    if (!state->supported) {
        logInfo("rhi: the FSR library offers no FSR 4 for this GPU and driver");
    }
    return state;
}

[[nodiscard]] bool available(Impl& d, VendorUpscaler /*upscaler*/) {
    if (d.fsr4 == nullptr) {
        d.fsr4 = open(d);
    }
    return d.fsr4->supported;
}

#ifndef KAGAMI_SHIPPING
void logMessage(std::uint32_t type, const wchar_t* message) {
    const auto text = std::filesystem::path(message).string();
    if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        logError("rhi: FSR 4: {}", text);
    } else {
        logWarn("rhi: FSR 4: {}", text);
    }
}
#endif

[[nodiscard]] bool createContext(Fsr4State& state, const VendorFeature& feature) {
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext = state.device;
    ffxCreateContextDescUpscaleVersion version{};
    version.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION,
                      .pNext = &backend.header};
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale create{};
    create.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, .pNext = &version.header};
    create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
                   FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION |
                   FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    create.maxRenderSize = {feature.input.width, feature.input.height};
    create.maxUpscaleSize = {feature.output.width, feature.output.height};
#ifndef KAGAMI_SHIPPING
    create.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    create.fpMessage = logMessage;
#endif
    if (const auto code = state.library.createContext(&state.context, &create.header, nullptr);
        code != FFX_API_RETURN_OK) {
        logWarn("rhi: creating an FSR 4 context failed with {}", code);
        state.context = nullptr;
        return false;
    }
    ffxQueryGetProviderVersion provider{};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (state.library.query(&state.context, &provider.header) != FFX_API_RETURN_OK ||
        !isFsr4(provider.versionName)) {
        logWarn("rhi: the FSR library chose a version before 4");
        state.library.destroyContext(&state.context, nullptr);
        state.context = nullptr;
        return false;
    }
    logInfo("rhi: FSR {}, {}x{} to {}x{}", provider.versionName, feature.input.width,
            feature.input.height, feature.output.width, feature.output.height);
    return true;
}

[[nodiscard]] bool upscale(Impl& d, VkCommandBuffer commandBuffer, VendorUpscaler upscaler,
                           const CommandList::Upscale& frame,
                           const CommandList::ReconstructionGuides* /*guides*/) {
    auto& state = *d.fsr4;
    auto& feature = d.vendorFeature(upscaler);
    const bool first = !feature.created;
    if (first) {
        feature.created = createContext(state, feature);
        if (!feature.created) {
            return false;
        }
    }
    const auto input = [&d](TextureHandle texture) {
        return fsrResource(d.texture(texture), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    };
    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = commandBuffer;
    dispatch.color = input(frame.color);
    dispatch.depth = input(frame.depth);
    dispatch.motionVectors = input(frame.motion);
    dispatch.reactive = input(frame.reactive);
    dispatch.output = fsrResource(d.texture(frame.output), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    // The offset of the image, the opposite of that of the sample.
    dispatch.jitterOffset = {.x = -frame.jitter[0], .y = -frame.jitter[1]};
    dispatch.motionVectorScale = {.x = 1.0F, .y = 1.0F};
    dispatch.renderSize = {frame.extent.width, frame.extent.height};
    dispatch.upscaleSize = {feature.output.width, feature.output.height};
    dispatch.frameTimeDelta = 1000.0F / 60.0F; // Only smooths the automatic exposure.
    dispatch.preExposure = frame.exposure;
    dispatch.reset = frame.reset || first;
    // Reversed depth swaps the planes.
    dispatch.cameraNear = std::numeric_limits<float>::max();
    dispatch.cameraFar = frame.nearPlane;
    dispatch.cameraFovAngleVertical = frame.verticalFov;
    dispatch.viewSpaceToMetersFactor = 1.0F;
    if (const auto code = state.library.dispatch(&state.context, &dispatch.header);
        code != FFX_API_RETURN_OK) {
        logWarn("rhi: evaluating FSR 4 failed with {}", code);
        return false;
    }
    return true;
}

void release(const Impl& d, VendorUpscaler /*upscaler*/) {
    d.fsr4->library.destroyContext(&d.fsr4->context, nullptr);
    d.fsr4->context = nullptr;
}

} // namespace

const VendorBackend kFsr4Backend{.available = available, .upscale = upscale, .release = release};

} // namespace kagami::rhi
#endif
