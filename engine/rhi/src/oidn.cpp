// SPDX-License-Identifier: Apache-2.0
// Open Image Denoise 3: the temporal network that denoises and upscales, on Vulkan compute.

#ifdef KAGAMI_HAS_OIDN
#include "vendor_upscalers.hpp"

#include <kagami/core/log.hpp>

#include <OpenImageDenoise/oidn.h>

#include <limits>
#include <memory>
#include <vector>

namespace kagami::rhi {

struct Device::Impl::OidnState {
    struct Texture {
        TextureHandle
            key; ///< With `alpha`. Unlike Vulkan's handles, never that of a later texture.
        bool alpha = false;
        VkImageView swizzled = VK_NULL_HANDLE; ///< Of `alpha`: the alpha channel as red.
        OIDNTexture handle = nullptr;
    };
    OIDNDevice device = nullptr;
    OIDNFilter filter = nullptr;
    /// Frames in flight use them, so that they live as long as the filter.
    std::vector<Texture> textures;
};

namespace {

using Impl = Device::Impl;
using OidnState = Impl::OidnState;

/// Of the output's extent, per axis.
constexpr int kNetworkPercent = 75;

[[nodiscard]] bool succeeded(const OidnState& state, const char* step) {
    const char* message = nullptr;
    if (oidnGetDeviceError(state.device, &message) == OIDN_ERROR_NONE) {
        return true;
    }
    logWarn("rhi: {} OIDN failed: {}", step, message != nullptr ? message : "");
    return false;
}

// NOLINTNEXTLINE(misc-const-correctness): signature fixed by VendorBackend.
[[nodiscard]] bool available(Impl& d, VendorUpscaler /*upscaler*/) {
    return d.oidnFeatures;
}

void release(const Impl& d, VendorUpscaler /*upscaler*/) {
    auto& state = *d.oidn;
    oidnReleaseFilter(state.filter);
    for (const auto& texture : state.textures) {
        oidnReleaseTexture(texture.handle);
        vkDestroyImageView(d.device, texture.swizzled, nullptr);
    }
    oidnReleaseDevice(state.device);
    state = {};
}

[[nodiscard]] bool create(Impl& d, const VendorFeature& feature) {
    d.oidn = std::make_shared<OidnState>();
    auto& state = *d.oidn;
    const auto& queue = d.queues.at(static_cast<std::size_t>(QueueType::Graphics));
    state.device =
        oidnNewVulkanDevice(d.instance, d.physicalDevice, d.device, queue.queue, queue.info.family);
    if (state.device == nullptr) {
        logWarn("rhi: creating OIDN failed");
        return false;
    }
    oidnSetDeviceBool(state.device, "vulkanIntegerDotProduct", true);
    oidnSetDeviceBool(state.device, "vulkanCooperativeMatrix", d.optional.cooperativeMatrix);
    oidnSetDeviceBool(state.device, "vulkanShaderFloat16", d.optional.cooperativeMatrix);
    oidnSetDeviceBool(state.device, "vulkanFloat16Input", d.optional.cooperativeMatrix);
    // The network runs at the extent of the input rather than of the output, for half the cost.
    oidnSetDeviceInt(state.device, "vulkanTemporalScale", kNetworkPercent);
    oidnCommitDevice(state.device);
    state.filter = oidnNewFilter(state.device, "RTViewportTemporalDenoiseUpscale");
    oidnSetFilterBool(state.filter, "hwDepth", true);
    oidnSetFilterBool(state.filter, "invertedDepth", true);
    oidnSetFilterBool(state.filter, "dynamicResolution", true);
    oidnSetFilterFloat(state.filter, "cameraFar", std::numeric_limits<float>::infinity());
    if (!succeeded(state, "creating")) {
        release(d, VendorUpscaler::Oidn);
        return false;
    }
    logInfo("rhi: OIDN 3, {}x{} to {}x{}", feature.input.width, feature.input.height,
            feature.output.width, feature.output.height);
    return true;
}

/// The first `channels` of `handle`, or its alpha channel for `alpha`. Null on a failure.
[[nodiscard]] OIDNTexture textureOf(const Impl& d, TextureHandle handle, int channels,
                                    bool alpha = false) {
    auto& state = *d.oidn;
    for (const auto& known : state.textures) {
        if (known.key == handle && known.alpha == alpha) {
            return known.handle;
        }
    }
    const TextureRecord& record = d.texture(handle);
    OidnState::Texture texture{.key = handle, .alpha = alpha};
    if (alpha) {
        const VkImageViewCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = record.image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = vk::toVk(record.format),
            .components = {.r = VK_COMPONENT_SWIZZLE_A},
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(d.device, &info, nullptr, &texture.swizzled) != VK_SUCCESS) {
            return nullptr;
        }
    }
    texture.handle = oidnNewSharedTextureFromVulkan(
        state.device, alpha ? texture.swizzled : record.view, record.image,
        static_cast<int>(vk::toVk(record.format)), record.width, record.height, channels);
    state.textures.push_back(texture);
    return texture.handle;
}

[[nodiscard]] bool upscale(Impl& d, VkCommandBuffer commandBuffer, VendorUpscaler upscaler,
                           const CommandList::Upscale& frame,
                           const CommandList::ReconstructionGuides* guides) {
    auto& feature = d.vendorFeature(upscaler);
    const bool first = !feature.created;
    if (first) {
        feature.created = create(d, feature);
        if (!feature.created) {
            return false;
        }
    }
    const auto& state = *d.oidn;
    const auto bind = [&](const char* name, OIDNTexture texture) {
        oidnSetFilterTexture(state.filter, name, texture, 0, 0, frame.extent.width,
                             frame.extent.height);
    };
    bind("color", textureOf(d, frame.color, 3));
    bind("diffuseAlbedo", textureOf(d, guides->diffuseAlbedo, 3));
    bind("specularAlbedo", textureOf(d, guides->specularAlbedo, 3));
    bind("normal", textureOf(d, guides->normalRoughness, 3));
    bind("roughness", textureOf(d, guides->normalRoughness, 1, true));
    bind("depth", textureOf(d, frame.depth, 1));
    bind("motion", textureOf(d, frame.motion, 3));
    oidnSetFilterTexture(state.filter, "output", textureOf(d, frame.output, 3), 0, 0, 0, 0);
    // From the sample to the pixel's centre, the opposite of the camera's jitter.
    oidnSetFilterFloat2(state.filter, "jitterOffset", -frame.jitter[0], -frame.jitter[1]);
    oidnSetFilterFloat(state.filter, "cameraNear", frame.nearPlane);
    oidnSetFilterBool(state.filter, "resetHistory", frame.reset || first);
    oidnCommitFilter(state.filter);
    if (!succeeded(state, "committing")) {
        return false;
    }
    oidnExecuteVulkanFilterAsync(state.filter, commandBuffer);
    return succeeded(state, "recording");
}

} // namespace

const VendorBackend kOidnBackend{.available = available, .upscale = upscale, .release = release};

} // namespace kagami::rhi
#endif
