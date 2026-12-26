// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"
#include "frame_generation.hpp"
#include "queue_selection.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>

#include <algorithm>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <vector>

namespace kagami::rhi {
namespace {

Result<VkSurfaceKHR> createSurface(VkInstance instance,
                                   const platform::NativeWindowHandle& window) {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
#ifdef _WIN32
    if (window.backend != platform::WindowBackend::Win32) {
        return makeError(ErrorCode::Unsupported, "only Win32 windows can present on Windows");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): Vulkan proc pointer
    auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
        vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
    const VkWin32SurfaceCreateInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance = static_cast<HINSTANCE>(window.display),
        .hwnd = static_cast<HWND>(window.surface),
    };
#else
    if (window.backend != platform::WindowBackend::Wayland) {
        return makeError(ErrorCode::Unsupported, "only Wayland windows can present on Linux");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): Vulkan proc pointer
    auto create = reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(
        vkGetInstanceProcAddr(instance, "vkCreateWaylandSurfaceKHR"));
    const VkWaylandSurfaceCreateInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = static_cast<wl_display*>(window.display),
        .surface = static_cast<wl_surface*>(window.surface),
    };
#endif
    if (create == nullptr) {
        return makeError(ErrorCode::Unsupported, "surface creation entry point is missing");
    }
    if (const VkResult result = create(instance, &info, nullptr, &surface); result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreate*SurfaceKHR"));
    }
    return surface;
}

/// Encoded-output formats in order of preference. SDR prefers 10-bit UNORM to reduce banding;
/// the renderer writes already-encoded values, so no *_SRGB format is used.
std::optional<VkSurfaceFormatKHR> chooseFormat(std::span<const VkSurfaceFormatKHR> available,
                                               DisplayEncoding encoding) {
    const auto find = [&](VkFormat format,
                          VkColorSpaceKHR space) -> std::optional<VkSurfaceFormatKHR> {
        for (const VkSurfaceFormatKHR& candidate : available) {
            if (candidate.format == format && candidate.colorSpace == space) {
                return candidate;
            }
        }
        return std::nullopt;
    };
    // Only formats rhi::Format can describe.
    switch (encoding) {
    case DisplayEncoding::Hdr10:
        return find(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT);
    case DisplayEncoding::Scrgb:
        return find(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
    case DisplayEncoding::Sdr:
        break;
    }
    for (const VkFormat format :
         {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        if (auto match = find(format, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
            return match;
        }
    }
    return std::nullopt;
}

VkPresentModeKHR choosePresentMode(std::span<const VkPresentModeKHR> modes, bool vsync) {
    if (!vsync) {
        for (const VkPresentModeKHR candidate :
             {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
            if (std::ranges::find(modes, candidate) != modes.end()) {
                return candidate;
            }
        }
    }
    return VK_PRESENT_MODE_FIFO_KHR;
}

VkCompositeAlphaFlagBitsKHR chooseCompositeAlpha(VkCompositeAlphaFlagsKHR supported) {
    for (const VkCompositeAlphaFlagBitsKHR candidate :
         {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
          VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
        if ((supported & static_cast<VkCompositeAlphaFlagsKHR>(candidate)) != 0) {
            return candidate;
        }
    }
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; // The spec requires at least one bit.
}

VkExtent2D chooseExtent(const VkSurfaceCapabilitiesKHR& capabilities, platform::Extent extent) {
    // Wayland reports currentExtent 0xFFFFFFFF: the client chooses within the limits.
    if (capabilities.currentExtent.width != 0xFFFFFFFFU) {
        return capabilities.currentExtent;
    }
    return VkExtent2D{std::clamp(extent.width, capabilities.minImageExtent.width,
                                 capabilities.maxImageExtent.width),
                      std::clamp(extent.height, capabilities.minImageExtent.height,
                                 capabilities.maxImageExtent.height)};
}

/// Runs a Vulkan two-call enumeration until the list stops growing between the calls.
template <typename T, typename Query>
VkResult enumerate(std::vector<T>& out, Query query) {
    VkResult result = VK_INCOMPLETE;
    while (result == VK_INCOMPLETE) {
        std::uint32_t count = 0;
        result = query(&count, nullptr);
        if (result != VK_SUCCESS) {
            return result;
        }
        out.resize(count);
        result = query(&count, out.data());
        out.resize(count);
    }
    return result;
}

std::string describeFormats(std::span<const VkSurfaceFormatKHR> formats) {
    std::string text;
    for (const VkSurfaceFormatKHR& format : formats) {
        text += std::format("{}{}/{}", text.empty() ? "" : ", ", static_cast<int>(format.format),
                            static_cast<int>(format.colorSpace));
    }
    return text.empty() ? "none" : text;
}

} // namespace

Result<void> Device::Impl::createSwapchainImages(SwapchainRecord& record, VkSurfaceFormatKHR format,
                                                 VkExtent2D size, VkImageUsageFlags usage,
                                                 bool storage) {
    std::uint32_t count = 0;
    if (const VkResult result =
            record.functions.getImages(device, record.swapchain, &count, nullptr);
        result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkGetSwapchainImagesKHR(count)"));
    }
    std::vector<VkImage> images(count);
    // VK_INCOMPLETE is a failure too: the chain's image count cannot change after creation.
    if (const VkResult result =
            record.functions.getImages(device, record.swapchain, &count, images.data());
        result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkGetSwapchainImagesKHR"));
    }
    // Takes the injected fault if it fires at `point`.
    const auto injected = [&](SwapchainFault point) {
        if (record.fault != point) {
            return false;
        }
        record.fault = SwapchainFault::None;
        return true;
    };
    TextureUsage textureUsage = TextureUsage::ColorAttachment | TextureUsage::TransferDst;
    if ((usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0) {
        textureUsage |= TextureUsage::TransferSrc;
    }
    for (VkImage image : images) {
        TextureRecord texture{.image = image,
                              .format = vk::fromVk(format.format),
                              .width = size.width,
                              .height = size.height,
                              // The library that generates frames samples them.
                              .presentLayout = record.generator != nullptr
                                                   ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                   : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                              .usage = textureUsage,
                              .category = MemoryCategory::TransientTargets};
        const VkImageViewCreateInfo viewInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format.format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        if (!record.images.empty() && injected(SwapchainFault::AfterFirstImage)) {
            return makeError(ErrorCode::OutOfMemory, "injected swapchain fault: image view");
        }
        if (const VkResult result = vkCreateImageView(device, &viewInfo, nullptr, &texture.view);
            result != VK_SUCCESS) {
            return std::unexpected(fail(result, "vkCreateImageView(swapchain)"));
        }
        if (storage) {
            if (const auto slot = storageSlots.allocate()) {
                texture.storageSlot = *slot;
                texture.usage |= TextureUsage::Storage;
                writeTextureDescriptors(texture);
            }
        }
        auto handle = textures.emplace(texture);
        if (!handle) {
            vkDestroyImageView(device, texture.view, nullptr);
            storageSlots.release(texture.storageSlot);
            return std::unexpected(handle.error());
        }
        record.images.push_back(*handle);

        if (record.images.size() == images.size() &&
            injected(SwapchainFault::BeforeLastSemaphore)) {
            return makeError(ErrorCode::OutOfMemory, "injected swapchain fault: present semaphore");
        }
        VkSemaphore semaphore = VK_NULL_HANDLE;
        const VkSemaphoreCreateInfo semaphoreInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (const VkResult result = vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore);
            result != VK_SUCCESS) {
            return std::unexpected(fail(result, "vkCreateSemaphore(present)"));
        }
        record.presentReady.push_back(semaphore);
    }
    return {};
}

void Device::Impl::releaseSwapchainImages(SwapchainRecord& record) {
    for (const TextureHandle handle : record.images) {
        if (const TextureRecord* texture = textures.get(handle)) {
            vkDestroyImageView(device, texture->view, nullptr);
            storageSlots.release(texture->storageSlot);
            textures.remove(handle);
        }
    }
    record.images.clear();
    for (VkSemaphore semaphore : record.presentReady) {
        vkDestroySemaphore(device, semaphore, nullptr);
    }
    record.presentReady.clear();
}

Result<void> Device::Impl::createChain(SwapchainRecord& record, VkSwapchainCreateInfoKHR info,
                                       DisplayEncoding encoding) {
    // A library's chain neither takes over from another one nor hands over to one.
    if (record.generator != nullptr || record.desc.frameGeneration) {
        releaseSwapchainImages(record);
        destroyChain(record);
        if (record.desc.frameGeneration) {
            if (createGeneratedChain(*this, record, info, encoding)) {
                return {};
            }
            record.desc.frameGeneration = false; // Not tried again.
        }
    }
    VkSwapchainKHR old = record.swapchain;
    info.oldSwapchain = old;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkResult result = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
    if (result == VK_SUCCESS && record.fault == SwapchainFault::CreateChain) {
        record.fault = SwapchainFault::None;
        vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    // The old chain is retired even when creation fails, and a retired chain cannot be passed as
    // oldSwapchain again: drop it either way.
    releaseSwapchainImages(record);
    vkDestroySwapchainKHR(device, old, nullptr);
    record.swapchain = swapchain;
    if (result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkCreateSwapchainKHR"));
    }
    record.functions = {.getImages = vkGetSwapchainImagesKHR,
                        .acquire = vkAcquireNextImageKHR,
                        .present = vkQueuePresentKHR,
                        .setHdrMetadata = vkSetHdrMetadataEXT};
    setDebugName(VK_OBJECT_TYPE_SWAPCHAIN_KHR, swapchain, record.debugName);
    return {};
}

void Device::Impl::destroyChain(SwapchainRecord& record) {
    if (record.generator != nullptr) {
        destroyGeneratedChain(*this, record);
    }
    vkDestroySwapchainKHR(device, record.swapchain, nullptr);
    record.swapchain = VK_NULL_HANDLE;
}

VkResult Device::Impl::waitDevice() {
    swapchains.forEach([](SwapchainHandle, const SwapchainRecord& record) {
        if (record.generator != nullptr) {
            waitForPresents(*record.generator);
        }
    });
    return vkDeviceWaitIdle(device);
}

Result<bool> Device::Impl::buildSwapchain(SwapchainRecord& record, platform::Extent extent) {
    // Unacquirable until the chain, its images, their semaphores and the info agree (#96 A27):
    // every failure below leaves outOfDate set, so the next acquire rebuilds at any extent.
    record.requestedExtent = extent;
    record.outOfDate = true;
    VkSurfaceCapabilitiesKHR capabilities{.currentTransform =
                                              VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
    if (const VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
            physicalDevice, record.surface, &capabilities);
        result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    }
    // An unchecked failure here reads as an empty list and hides the real error (#79).
    std::vector<VkSurfaceFormatKHR> formats;
    if (const VkResult result = enumerate(formats,
                                          [&](std::uint32_t* count, VkSurfaceFormatKHR* data) {
                                              return vkGetPhysicalDeviceSurfaceFormatsKHR(
                                                  physicalDevice, record.surface, count, data);
                                          });
        result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkGetPhysicalDeviceSurfaceFormatsKHR"));
    }
    std::vector<VkPresentModeKHR> modes;
    if (const VkResult result = enumerate(modes,
                                          [&](std::uint32_t* count, VkPresentModeKHR* data) {
                                              return vkGetPhysicalDeviceSurfacePresentModesKHR(
                                                  physicalDevice, record.surface, count, data);
                                          });
        result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vkGetPhysicalDeviceSurfacePresentModesKHR"));
    }

    // HDR color spaces need VK_EXT_swapchain_colorspace.
    const auto offered = [&](DisplayEncoding encoding) -> std::optional<VkSurfaceFormatKHR> {
        if (encoding != DisplayEncoding::Sdr && !optional.swapchainColorspace) {
            return std::nullopt;
        }
        return chooseFormat(formats, encoding);
    };
    const DisplayEncoding preferred = record.desc.preferredEncoding;
    const std::optional<DisplayEncoding> selected =
        detail::selectEncoding(preferred, record.desc.forceEncoding,
                               {.hdr10 = offered(DisplayEncoding::Hdr10).has_value(),
                                .scrgb = offered(DisplayEncoding::Scrgb).has_value(),
                                .sdr = offered(DisplayEncoding::Sdr).has_value()});
    if (!selected) {
        return makeError(ErrorCode::Unsupported,
                         record.desc.forceEncoding
                             ? std::format("the surface does not offer the forced {} output",
                                           toString(preferred))
                             : std::format("the surface offers no supported output format "
                                           "(format/color space pairs offered: {})",
                                           describeFormats(formats)));
    }
    if (*selected != preferred) {
        logInfo("rhi: {} output unavailable on this surface; falling back to {}",
                toString(preferred), toString(*selected));
    }
    const DisplayEncoding encoding = *selected;
    const std::optional<VkSurfaceFormatKHR> format = offered(encoding);
    KAGAMI_ASSERT(format.has_value(), "selectEncoding returned an encoding the surface lacks");

    const VkPresentModeKHR presentMode = choosePresentMode(modes, record.desc.vsync);

    const VkExtent2D size = chooseExtent(capabilities, extent);
    if (size.width == 0 || size.height == 0) {
        // Minimized (Win32 reports a zero currentExtent): no swapchain can be created.
        record.outOfDate = true;
        return false;
    }
    std::uint32_t imageCount = std::max(record.desc.minImageCount, capabilities.minImageCount);
    if (capabilities.maxImageCount != 0) {
        imageCount = std::min(imageCount, capabilities.maxImageCount);
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkFormatProperties formatProperties{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, format->format, &formatProperties);
    const bool storage =
        (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_STORAGE_BIT) != 0 &&
        (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    if (storage) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if ((capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0) {
        usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // HDR-aware capture (Charter §21)
    }

    const VkSwapchainCreateInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = record.surface,
        .minImageCount = imageCount,
        .imageFormat = format->format,
        .imageColorSpace = format->colorSpace,
        .imageExtent = size,
        .imageArrayLayers = 1,
        .imageUsage = usage,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = capabilities.currentTransform,
        .compositeAlpha = chooseCompositeAlpha(capabilities.supportedCompositeAlpha),
        .presentMode = presentMode,
        .clipped = VK_TRUE,
    };
    if (auto created = createChain(record, info, encoding); !created) {
        return std::unexpected(created.error());
    }

    if (auto created = createSwapchainImages(record, *format, size, usage, storage); !created) {
        releaseSwapchainImages(record);
        return std::unexpected(created.error());
    }
    // Storage slots are allocated per image and may run out: report storage only when every
    // image has one.
    const bool storageSlotted =
        storage && std::ranges::all_of(record.images, [&](TextureHandle image) {
            return texture(image).storageSlot != 0;
        });

    record.info = SwapchainInfo{.encoding = encoding,
                                .format = vk::fromVk(format->format),
                                .extent = {size.width, size.height},
                                .imageCount = static_cast<std::uint32_t>(record.images.size()),
                                .storageUsage = storageSlotted,
                                .frameGeneration = record.generator != nullptr};
    record.outOfDate = false;
    record.acquired = false;
    record.submitted = false;
    applyHdrMetadata(record);
    return true;
}

namespace {

[[nodiscard]] Result<void> resetAcquireSemaphores(Device::Impl& d, SwapchainRecord& record) {
    const VkSemaphoreCreateInfo semaphoreInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& acquire : record.acquireReady) {
        if (acquire != VK_NULL_HANDLE) {
            vkDestroySemaphore(d.device, acquire, nullptr);
            acquire = VK_NULL_HANDLE;
        }
        if (const VkResult result = vkCreateSemaphore(d.device, &semaphoreInfo, nullptr, &acquire);
            result != VK_SUCCESS) {
            return std::unexpected(d.fail(result, "vkCreateSemaphore(acquire)"));
        }
    }
    return {};
}

} // namespace

Result<SwapchainHandle> Device::createSwapchain(const SwapchainDesc& desc) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (!d.desc.presentation) {
        return makeError(ErrorCode::InvalidArgument,
                         "the device was created without presentation support");
    }
    const bool generates = desc.frameGeneration && frameGenerationAvailable();
    auto surface = createSurface(d.instance, desc.window);
    if (!surface) {
        return std::unexpected(surface.error());
    }
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(d.physicalDevice, d.queues[0].info.family, *surface,
                                         &supported);
    if (supported == VK_FALSE) {
        vkDestroySurfaceKHR(d.instance, *surface, nullptr);
        return makeError(ErrorCode::Unsupported,
                         "the graphics queue cannot present to this surface");
    }

    auto handle = d.swapchains.emplace();
    if (!handle) {
        vkDestroySurfaceKHR(d.instance, *surface, nullptr);
        return handle;
    }
    SwapchainRecord& record = *d.swapchains.get(*handle);
    record.desc = desc;
    record.desc.frameGeneration = generates;
    record.debugName = std::string(desc.debugName);
    record.desc.debugName = record.debugName;
    record.surface = *surface;
    if (auto created = resetAcquireSemaphores(d, record); !created) {
        destroySwapchain(*handle);
        return std::unexpected(created.error());
    }
    if (auto built = d.buildSwapchain(record, desc.extent); !built) {
        destroySwapchain(*handle);
        return std::unexpected(built.error());
    }
    return handle;
}

void Device::Impl::destroySwapchainRecord(SwapchainRecord& record) {
    releaseSwapchainImages(record);
    for (VkSemaphore semaphore : record.acquireReady) {
        vkDestroySemaphore(device, semaphore, nullptr);
    }
    destroyChain(record);
    vkDestroySurfaceKHR(instance, record.surface, nullptr);
}

void Device::destroySwapchain(SwapchainHandle handle) {
    Impl& d = *impl_;
    SwapchainRecord* record = d.swapchains.get(handle);
    if (record == nullptr) {
        return;
    }
    // Presentation engine use of the images is not tracked by the timelines, so wait for the
    // queues before releasing them. Swapchains are destroyed at window close, not per frame.
    (void)d.waitDevice();
    d.destroySwapchainRecord(*record);
    d.swapchains.remove(handle);
}

SwapchainInfo Device::swapchainInfo(SwapchainHandle handle) const {
    const SwapchainRecord* record = impl_->swapchains.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    return record->info;
}

void Device::injectSwapchainFault(SwapchainHandle swapchain, SwapchainFault fault) {
    SwapchainRecord* record = impl_->swapchains.get(swapchain);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    record->fault = fault;
}

Result<std::optional<AcquiredImage>> Device::acquireNextImage(SwapchainHandle handle,
                                                              platform::Extent extent) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    SwapchainRecord* record = d.swapchains.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    KAGAMI_ASSERT(!record->acquired, "acquireNextImage() twice without submit() and present()");
    KAGAMI_ASSERT(d.frameOpen, "acquireNextImage() requires beginFrame()");
    if (extent.width == 0 || extent.height == 0) {
        return std::optional<AcquiredImage>{};
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (record->outOfDate || extent != record->requestedExtent) {
            // Recreation is a resize hitch, not steady state; the old images may still be
            // presented, so wait for the queues before retiring them.
            if (const VkResult result = d.waitDevice(); result != VK_SUCCESS) {
                return std::unexpected(d.fail(result, "vkDeviceWaitIdle(resize)"));
            }
            // Recreate acquire semaphores after waitDevice() so an abandoned acquire never leaves
            // a signaled semaphore on any slot (VUID-vkAcquireNextImageKHR-semaphore-01286).
            if (auto reset = resetAcquireSemaphores(d, *record); !reset) {
                return std::unexpected(reset.error());
            }
            auto built = d.buildSwapchain(*record, extent);
            if (!built) {
                return std::unexpected(built.error());
            }
            if (!*built) {
                return std::optional<AcquiredImage>{}; // Surface is zero-sized.
            }
        }
        // The acquire semaphore of this frame slot was last waited on kFramesInFlight frames ago,
        // and beginFrame() has waited for that submission.
        VkSemaphore semaphore = record->acquireReady[d.frameIndex % kFramesInFlight];
        std::uint32_t index = 0;
        const VkResult result = record->functions.acquire(
            d.device, record->swapchain, ~std::uint64_t{0}, semaphore, VK_NULL_HANDLE, &index);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            record->outOfDate = true;
            continue;
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            return std::unexpected(d.fail(result, "vkAcquireNextImageKHR"));
        }
        // Suboptimal still delivered an image (and signals the semaphore): use it, rebuild next.
        record->outOfDate = result == VK_SUBOPTIMAL_KHR;
        record->acquired = true;
        record->submitted = false;
        record->acquiredIndex = index;
        record->acquireSemaphore = semaphore;
        return std::optional<AcquiredImage>{AcquiredImage{.texture = record->images[index]}};
    }
    return std::optional<AcquiredImage>{};
}

void Device::abandonAcquiredImage(SwapchainHandle handle) {
    Impl& d = *impl_;
    SwapchainRecord* record = d.swapchains.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    if (record->acquired && !record->submitted) {
        record->acquired = false;
        record->outOfDate = true;
    }
}

Result<void> Device::present(SwapchainHandle handle) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    SwapchainRecord* record = d.swapchains.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    KAGAMI_ASSERT(record->acquired && record->submitted,
                  "present() needs an acquired image whose submission named the swapchain");
    const VkPresentInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &record->presentReady[record->acquiredIndex],
        .swapchainCount = 1,
        .pSwapchains = &record->swapchain,
        .pImageIndices = &record->acquiredIndex,
    };
    if (d.antiLagFrame == d.frameIndex) {
        d.updateAntiLag(VK_ANTI_LAG_STAGE_PRESENT_AMD, d.frameIndex);
    }
    const VkResult result = record->generator != nullptr
                                ? presentGenerated(*record, d.queues[0].queue, info)
                                : record->functions.present(d.queues[0].queue, &info);
    record->acquired = false;
    record->submitted = false;
    if (record->generator != nullptr) {
        // It worked on the graphics queue. Frames and retired objects wait for that too.
        if (auto signaled = submit({.queue = QueueType::Graphics}); !signaled) {
            return std::unexpected(signaled.error());
        }
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        record->outOfDate = true;
        return {};
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkQueuePresentKHR"));
    }
    return {};
}

void Device::Impl::applyHdrMetadata(const SwapchainRecord& record) const {
    if (!record.hdrMetadata || !optional.hdrMetadata ||
        record.info.encoding != DisplayEncoding::Hdr10) {
        return;
    }
    const HdrMetadata& metadata = *record.hdrMetadata;
    const auto xy = [](const color::Chromaticity& c) {
        return VkXYColorEXT{static_cast<float>(c.x), static_cast<float>(c.y)};
    };
    const VkHdrMetadataEXT info{
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .displayPrimaryRed = xy(metadata.primaries.red),
        .displayPrimaryGreen = xy(metadata.primaries.green),
        .displayPrimaryBlue = xy(metadata.primaries.blue),
        .whitePoint = xy(metadata.primaries.white),
        .maxLuminance = metadata.maxLuminance,
        .minLuminance = metadata.minLuminance,
        .maxContentLightLevel = metadata.maxContentLightLevel,
        .maxFrameAverageLightLevel = metadata.maxFrameAverageLightLevel,
    };
    record.functions.setHdrMetadata(device, 1, &record.swapchain, &info);
}

void Device::setHdrMetadata(SwapchainHandle handle, const HdrMetadata& metadata) {
    Impl& d = *impl_;
    SwapchainRecord* record = d.swapchains.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SwapchainHandle");
    if (record->hdrMetadata == metadata) {
        return;
    }
    record->hdrMetadata = metadata;
    // Without a chain, after a failed rebuild, the next one takes it.
    if (record->swapchain != VK_NULL_HANDLE) {
        d.applyHdrMetadata(*record);
    }
}

} // namespace kagami::rhi
