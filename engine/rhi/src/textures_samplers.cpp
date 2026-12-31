// SPDX-License-Identifier: Apache-2.0
// Textures (standalone and placed), bindless texture descriptors and samplers.

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <format>

namespace kagami::rhi {
namespace {

VkImageCreateInfo makeImageInfo(const TextureDesc& desc) {
    return VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = desc.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
        .format = vk::toVk(desc.format),
        .extent = {desc.width, desc.height, desc.depth},
        .mipLevels = desc.mipLevels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = vk::toVk(desc.usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
}

VkMemoryRequirements queryImageRequirements(VkDevice device, const VkImageCreateInfo& imageInfo) {
    const VkDeviceImageMemoryRequirements query{
        .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &imageInfo};
    VkMemoryRequirements2 result{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    vkGetDeviceImageMemoryRequirements(device, &query, &result);
    return result.memoryRequirements;
}

} // namespace

// --- Textures -----------------------------------------------------------------------------------

const TextureRecord& Device::Impl::texture(TextureHandle handle) const {
    const TextureRecord* record = textures.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid TextureHandle");
    return *record;
}

void Device::Impl::writeTextureDescriptors(const TextureRecord& record) {
    std::array<VkDescriptorImageInfo, 2> images{};
    std::array<VkWriteDescriptorSet, 2> writes{};
    std::uint32_t count = 0;
    if (record.sampledSlot != 0) {
        images[count] = VkDescriptorImageInfo{
            .imageView = record.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[count] =
            VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                 .dstSet = bindlessSet,
                                 .dstBinding = record.volume ? gpu::kBindingSampledTextures3D
                                                             : gpu::kBindingSampledTextures,
                                 .dstArrayElement = record.sampledSlot,
                                 .descriptorCount = 1,
                                 .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                 .pImageInfo = &images[count]};
        ++count;
    }
    if (record.storageSlot != 0) {
        // Integer formats need an integer element type in the shader, so they live in their own
        // array (same slot numbering).
        const bool integer = record.format == Format::R32Uint ||
                             record.format == Format::Rg32Uint ||
                             record.format == Format::Rgba32Uint;
        std::uint32_t binding =
            integer ? gpu::kBindingStorageTexturesUint : gpu::kBindingStorageTextures;
        if (record.volume) {
            binding = gpu::kBindingStorageTextures3D;
        }
        images[count] =
            VkDescriptorImageInfo{.imageView = record.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        writes[count] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = bindlessSet,
                                             .dstBinding = binding,
                                             .dstArrayElement = record.storageSlot,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                             .pImageInfo = &images[count]};
        ++count;
    }
    if (count > 0) {
        vkUpdateDescriptorSets(device, count, writes.data(), 0, nullptr);
    }
}

Result<void> Device::Impl::validateTexture(const TextureDesc& textureDesc) const {
    if (auto lost = lostError()) {
        return std::unexpected(*lost);
    }
    const auto mipLimit =
        static_cast<std::uint32_t>(std::bit_width(std::max(textureDesc.width, textureDesc.height)));
    if (textureDesc.width == 0 || textureDesc.height == 0 || textureDesc.mipLevels == 0 ||
        textureDesc.mipLevels > mipLimit || textureDesc.usage == TextureUsage::None ||
        textureDesc.format == Format::Undefined || textureDesc.format == Format::Rgb32Float ||
        textureDesc.depth == 0) {
        return makeError(ErrorCode::InvalidArgument, "invalid texture descriptor");
    }
    const bool volume = textureDesc.depth > 1;
    constexpr TextureUsage kVolumeUsage = TextureUsage::Sampled | TextureUsage::Storage |
                                          TextureUsage::TransferSrc | TextureUsage::TransferDst;
    if (volume &&
        (textureDesc.mipLevels != 1 || (textureDesc.usage | kVolumeUsage) != kVolumeUsage ||
         isDepthFormat(textureDesc.format))) {
        return makeError(ErrorCode::InvalidArgument,
                         "3D textures take one mip and sampled, storage or transfer usage");
    }
    VkImageFormatProperties limits{};
    if (vkGetPhysicalDeviceImageFormatProperties(
            physicalDevice, vk::toVk(textureDesc.format),
            volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            vk::toVk(textureDesc.usage), 0, &limits) != VK_SUCCESS ||
        textureDesc.width > limits.maxExtent.width ||
        textureDesc.height > limits.maxExtent.height ||
        textureDesc.depth > limits.maxExtent.depth || textureDesc.mipLevels > limits.maxMipLevels) {
        return makeError(ErrorCode::Unsupported,
                         std::format("format {} does not support the requested usage or size",
                                     toString(textureDesc.format)));
    }
    return {};
}

Result<TextureHandle> Device::Impl::finishTexture(TextureRecord& record,
                                                  const TextureDesc& textureDesc) {
    const VkImageViewCreateInfo viewInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = record.image,
        .viewType = record.volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
        .format = vk::toVk(textureDesc.format),
        .subresourceRange = {isDepthFormat(textureDesc.format)
                                 ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
                                 : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT},
                             0, textureDesc.mipLevels, 0, 1},
    };
    const auto cleanup = [&] {
        refund(record.category, record.charged);
        vkDestroyImageView(device, record.view, nullptr);
        if (record.allocation != VK_NULL_HANDLE) {
            vmaDestroyImage(allocator, record.image, record.allocation);
        } else {
            vkDestroyImage(device, record.image, nullptr);
        }
        (record.volume ? sampledSlots3D : sampledSlots).release(record.sampledSlot);
        (record.volume ? storageSlots3D : storageSlots).release(record.storageSlot);
    };
    if (const VkResult result = vkCreateImageView(device, &viewInfo, nullptr, &record.view);
        result != VK_SUCCESS) {
        cleanup();
        return std::unexpected(fail(result, "vkCreateImageView"));
    }
    if (hasAny(textureDesc.usage, TextureUsage::Sampled)) {
        const auto slot = (record.volume ? sampledSlots3D : sampledSlots).allocate();
        if (!slot) {
            cleanup();
            return makeError(ErrorCode::OutOfMemory, "no free sampled-texture slot");
        }
        record.sampledSlot = *slot;
    }
    if (hasAny(textureDesc.usage, TextureUsage::Storage)) {
        const auto slot = (record.volume ? storageSlots3D : storageSlots).allocate();
        if (!slot) {
            cleanup();
            return makeError(ErrorCode::OutOfMemory, "no free storage-texture slot");
        }
        record.storageSlot = *slot;
    }
    writeTextureDescriptors(record);
    setDebugName(VK_OBJECT_TYPE_IMAGE, record.image, textureDesc.debugName);
    setDebugName(VK_OBJECT_TYPE_IMAGE_VIEW, record.view, textureDesc.debugName);

    auto handle = textures.emplace(record);
    if (!handle) {
        cleanup();
    }
    return handle;
}

Result<TextureHandle> Device::createTexture(const TextureDesc& desc) {
    Impl& d = *impl_;
    if (auto valid = d.validateTexture(desc); !valid) {
        return std::unexpected(valid.error());
    }
    VkImageCreateInfo imageInfo = makeImageInfo(desc);
    d.share(imageInfo, desc.concurrent);
    const VmaAllocationCreateInfo allocationInfo{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    TextureRecord record{.format = desc.format,
                         .width = desc.width,
                         .height = desc.height,
                         .depth = desc.depth,
                         .mipLevels = desc.mipLevels,
                         .volume = desc.depth > 1,
                         .usage = desc.usage,
                         .category = desc.category,
                         .concurrent = desc.concurrent};
    VmaAllocationInfo info{};
    if (const VkResult result = vmaCreateImage(d.allocator, &imageInfo, &allocationInfo,
                                               &record.image, &record.allocation, &info);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vmaCreateImage"));
    }
    if (auto charged = d.charge(desc.category, info.size); !charged) {
        vmaDestroyImage(d.allocator, record.image, record.allocation);
        return std::unexpected(charged.error());
    }
    record.charged = info.size;
    return d.finishTexture(record, desc);
}

Result<TextureHandle> Device::createTexture(const TextureDesc& desc,
                                            const MemoryPlacement& placement) {
    Impl& d = *impl_;
    if (auto valid = d.validateTexture(desc); !valid) {
        return std::unexpected(valid.error());
    }
    const MemoryBlockRecord* block = d.memoryBlocks.get(placement.block);
    KAGAMI_ASSERT(block != nullptr, "stale or invalid MemoryBlockHandle");
    VkImageCreateInfo imageInfo = makeImageInfo(desc);
    d.share(imageInfo, desc.concurrent);
    const VkMemoryRequirements requirements = queryImageRequirements(d.device, imageInfo);
    KAGAMI_ASSERT(placement.offset % requirements.alignment == 0 &&
                      placement.offset + requirements.size <= block->size,
                  "placement outside the memory block or misaligned");
    TextureRecord record{.placed = true,
                         .format = desc.format,
                         .width = desc.width,
                         .height = desc.height,
                         .depth = desc.depth,
                         .mipLevels = desc.mipLevels,
                         .volume = desc.depth > 1,
                         .usage = desc.usage,
                         .category = block->category,
                         .concurrent = desc.concurrent};
    if (const VkResult result = vmaCreateAliasingImage2(
            d.allocator, block->allocation, placement.offset, &imageInfo, &record.image);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vmaCreateAliasingImage2"));
    }
    return d.finishTexture(record, desc);
}

bool Device::concurrent(TextureHandle handle) const {
    return impl_->texture(handle).concurrent;
}

Result<MemoryRequirements> Device::memoryRequirements(const TextureDesc& desc) const {
    const Impl& d = *impl_;
    if (auto valid = d.validateTexture(desc); !valid) {
        return std::unexpected(valid.error());
    }
    VkImageCreateInfo imageInfo = makeImageInfo(desc);
    d.share(imageInfo, desc.concurrent);
    const VkMemoryRequirements requirements = queryImageRequirements(d.device, imageInfo);
    return MemoryRequirements{.size = requirements.size,
                              .alignment = requirements.alignment,
                              .memoryTypeBits = requirements.memoryTypeBits};
}

void Device::destroyTexture(TextureHandle handle, Retire when) {
    Impl& d = *impl_;
    const TextureRecord* record = d.textures.get(handle);
    if (record == nullptr) {
        return;
    }
    KAGAMI_ASSERT(record->allocation != VK_NULL_HANDLE || record->placed,
                  "swapchain images are owned by their swapchain");
    d.retire(RetiredObject{.payload = RetiredTexture{.image = record->image,
                                                     .view = record->view,
                                                     .allocation = record->allocation,
                                                     .sampledSlot = record->sampledSlot,
                                                     .storageSlot = record->storageSlot,
                                                     .volume = record->volume},
                           .category = record->category,
                           .charged = record->charged},
             when);
    d.textures.remove(handle);
}

std::uint32_t Device::sampledIndex(TextureHandle handle) const {
    return impl_->texture(handle).sampledSlot;
}

std::uint32_t Device::storageIndex(TextureHandle handle) const {
    return impl_->texture(handle).storageSlot;
}

// --- Samplers -----------------------------------------------------------------------------------

Result<SamplerHandle> Device::createSampler(const SamplerDesc& desc) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    // 16 is the minimum maxSamplerAnisotropy of every Charter §1 desktop adapter.
    constexpr float kMaxAnisotropy = 16.0F;
    if (desc.maxAnisotropy < 1.0F || desc.maxAnisotropy > kMaxAnisotropy) {
        return makeError(ErrorCode::InvalidArgument, "maxAnisotropy must be in [1, 16]");
    }
    const VkSamplerCreateInfo samplerInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = vk::toVkFilter(desc.magFilter),
        .minFilter = vk::toVkFilter(desc.minFilter),
        .mipmapMode = vk::toVkMipmap(desc.mipFilter),
        .addressModeU = vk::toVk(desc.addressU),
        .addressModeV = vk::toVk(desc.addressV),
        .addressModeW = vk::toVk(desc.addressW),
        .anisotropyEnable = desc.maxAnisotropy > 1.0F ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = desc.maxAnisotropy,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    SamplerRecord record;
    if (const VkResult result = vkCreateSampler(d.device, &samplerInfo, nullptr, &record.sampler);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkCreateSampler"));
    }
    const auto slot = d.samplerSlots.allocate();
    if (!slot) {
        vkDestroySampler(d.device, record.sampler, nullptr);
        return makeError(ErrorCode::OutOfMemory, "no free sampler slot");
    }
    record.slot = *slot;
    const VkDescriptorImageInfo image{.sampler = record.sampler};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                     .dstSet = d.bindlessSet,
                                     .dstBinding = gpu::kBindingSamplers,
                                     .dstArrayElement = record.slot,
                                     .descriptorCount = 1,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                                     .pImageInfo = &image};
    vkUpdateDescriptorSets(d.device, 1, &write, 0, nullptr);
    auto handle = d.samplers.emplace(record);
    if (!handle) {
        d.samplerSlots.release(record.slot);
        vkDestroySampler(d.device, record.sampler, nullptr);
    }
    return handle;
}

void Device::destroySampler(SamplerHandle handle) {
    Impl& d = *impl_;
    const SamplerRecord* record = d.samplers.get(handle);
    if (record == nullptr) {
        return;
    }
    d.retire(
        RetiredObject{.payload = RetiredSampler{.sampler = record->sampler, .slot = record->slot}});
    d.samplers.remove(handle);
}

std::uint32_t Device::samplerIndex(SamplerHandle handle) const {
    const SamplerRecord* record = impl_->samplers.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SamplerHandle");
    return record->slot;
}

} // namespace kagami::rhi
