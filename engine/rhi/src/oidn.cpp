// SPDX-License-Identifier: Apache-2.0
// Open Image Denoise 3: the temporal network that denoises and upscales, on Vulkan compute.

#include "upscalers.hpp"

#include <kagami/core/log.hpp>

#include <OpenImageDenoise/oidn.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace kagami::rhi {

struct Device::Impl::OidnState {
    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        bool alpha = false;
        VkImageView swizzled = VK_NULL_HANDLE; ///< Of `alpha`: the alpha channel as red.
        OIDNTexture handle = nullptr;
    };
    OIDNDevice device = nullptr;
    OIDNFilter filter = nullptr;
    /// Each lives until its image is destroyed (forgetOidnImage), which no frame in flight uses.
    std::vector<Texture> textures;
};

namespace {

using Impl = Device::Impl;
using OidnState = Impl::OidnState;

/// The least extent of the network in percent of the output's, per axis; otherwise the input's. At
/// 75 it took 1.8 ms longer for frames of 1440x810 at 3840x2160, and the image was the same.
constexpr int kNetworkPercent = 50;

[[nodiscard]] bool succeeded(const OidnState& state, UpscalerFeature& feature, const char* step) {
    const char* message = nullptr;
    const OIDNError error = oidnGetDeviceError(state.device, &message);
    if (error == OIDN_ERROR_NONE) {
        return true;
    }
    feature.outOfMemory = error == OIDN_ERROR_OUT_OF_MEMORY;
    logWarn("rhi: {} OIDN failed: {}", step, message != nullptr ? message : "");
    return false;
}

/// Charges what the library allocates, as the engine's own targets: it uses Vulkan directly.
/// Signature fixed by OIDNMemoryFunction.
[[nodiscard]] bool chargeMemory(void* impl, std::int64_t bytes) {
    auto& d = *static_cast<Impl*>(impl);
    if (bytes < 0) {
        d.refund(MemoryCategory::TransientTargets, static_cast<std::uint64_t>(-bytes));
        return true;
    }
    return d.charge(MemoryCategory::TransientTargets, static_cast<std::uint64_t>(bytes))
        .has_value();
}

// NOLINTNEXTLINE(misc-const-correctness): signature fixed by UpscalerBackend.
[[nodiscard]] bool available(Impl& /*d*/, Upscaler /*upscaler*/) {
    return true;
}

void release(const Impl& d, Upscaler /*upscaler*/) {
    auto& state = *d.oidn;
    oidnReleaseFilter(state.filter);
    for (const auto& texture : state.textures) {
        oidnReleaseTexture(texture.handle);
        vkDestroyImageView(d.device, texture.swizzled, nullptr);
    }
    oidnReleaseDevice(state.device);
    state = {};
}

[[nodiscard]] bool create(Impl& d, UpscalerFeature& feature) {
    d.oidn = std::make_shared<OidnState>();
    auto& state = *d.oidn;
    const auto& queue = d.queues.at(static_cast<std::size_t>(QueueType::Graphics));
    state.device =
        oidnNewVulkanDevice(d.instance, d.physicalDevice, d.device, queue.queue, queue.info.family);
    if (state.device == nullptr) {
        logWarn("rhi: creating OIDN failed");
        return false;
    }
    oidnSetDeviceMemoryFunction(state.device, chargeMemory, &d);
    oidnSetDeviceBool(state.device, "vulkanIntegerDotProduct", true);
    // Cooperative matrices only make it faster: the result is the same to the bit. Instrumented by
    // GPU-assisted validation (layer 1.4.363, RADV 26.3.3) their kernels compute something else.
    const bool matrices = d.optional.cooperativeMatrix && !d.gpuAssisted;
    oidnSetDeviceBool(state.device, "vulkanCooperativeMatrix", matrices);
    oidnSetDeviceBool(state.device, "vulkanShaderFloat16", matrices);
    oidnSetDeviceBool(state.device, "vulkanFloat16Input", matrices);
    oidnSetDeviceInt(state.device, "vulkanTemporalScale", kNetworkPercent);
    oidnCommitDevice(state.device);
    state.filter = oidnNewFilter(state.device, "RTViewportTemporalDenoiseUpscale");
    oidnSetFilterBool(state.filter, "hwDepth", true);
    oidnSetFilterBool(state.filter, "invertedDepth", true);
    oidnSetFilterBool(state.filter, "dynamicResolution", true);
    oidnSetFilterFloat(state.filter, "cameraFar", std::numeric_limits<float>::infinity());
    if (!succeeded(state, feature, "creating")) {
        release(d, Upscaler::Oidn);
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
    const TextureRecord& record = d.texture(handle);
    for (const auto& known : state.textures) {
        if (known.image == record.image && known.alpha == alpha) {
            return known.handle;
        }
    }
    OidnState::Texture texture{.image = record.image, .alpha = alpha};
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

[[nodiscard]] bool upscale(Impl& d, VkCommandBuffer commandBuffer, Upscaler upscaler,
                           const CommandList::Upscale& frame,
                           const CommandList::ReconstructionGuides& guides) {
    auto& feature = d.upscalerFeature(upscaler);
    const bool first = !feature.created;
    if (first) {
        feature.created = create(d, feature);
        if (!feature.created) {
            return false;
        }
    }
    const auto& state = *d.oidn;
    const auto bindImages = [&](platform::Extent extent) {
        const auto bind = [&](const char* name, TextureHandle texture, int channels,
                              bool alpha = false) {
            oidnSetFilterTexture(state.filter, name, textureOf(d, texture, channels, alpha), 0, 0,
                                 extent.width, extent.height);
        };
        bind("color", frame.color, 3);
        bind("diffuseAlbedo", guides.diffuseAlbedo, 3);
        bind("specularAlbedo", guides.specularAlbedo, 3);
        bind("normal", guides.normalRoughness, 3);
        bind("roughness", guides.normalRoughness, 1, true);
        bind("depth", frame.depth, 1);
        bind("motion", frame.motion, 3);
    };
    oidnSetFilterTexture(state.filter, "output", textureOf(d, frame.output, 3), 0, 0, 0, 0);
    oidnSetFilterFloat(state.filter, "cameraNear", frame.nearPlane);
    if (first) {
        // Built for the largest input, the filter keeps its memory, which frames in flight use.
        bindImages(feature.input);
        oidnCommitFilter(state.filter);
    }
    bindImages(frame.extent);
    // From the sample to the pixel's centre, the opposite of the camera's jitter.
    oidnSetFilterFloat2(state.filter, "jitterOffset", -frame.jitter[0], -frame.jitter[1]);
    oidnSetFilterBool(state.filter, "resetHistory", frame.reset || first);
    oidnCommitFilter(state.filter);
    if (!succeeded(state, feature, "committing")) {
        if (first) { // No frame has used what it allocated before it failed.
            release(d, upscaler);
            feature.created = false;
        }
        return false;
    }
    oidnExecuteVulkanFilterAsync(state.filter, commandBuffer);
    return succeeded(state, feature, "recording");
}

} // namespace

void forgetOidnImage(const Device::Impl& device, VkImage image) {
    if (!device.oidn) {
        return;
    }
    std::erase_if(device.oidn->textures, [&](const OidnState::Texture& texture) {
        if (texture.image != image) {
            return false;
        }
        oidnReleaseTexture(texture.handle);
        vkDestroyImageView(device.device, texture.swizzled, nullptr);
        return true;
    });
}

const UpscalerBackend kOidnBackend{.available = available, .upscale = upscale, .release = release};

} // namespace kagami::rhi
