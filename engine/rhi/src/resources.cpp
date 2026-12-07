// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <bit>
#include <format>

namespace kagami::rhi {

// --- Budgets ------------------------------------------------------------------------------------

Result<void> Device::Impl::charge(MemoryCategory category, std::uint64_t bytes) {
    const auto index = static_cast<std::size_t>(category);
    const std::uint64_t budget = desc.memoryBudgets[index];
    if (bytes > budget || memoryUsed[index] > budget - bytes) { // overflow-safe
        return makeError(ErrorCode::OutOfMemory,
                         std::format("memory budget '{}' exceeded: {} + {} > {} bytes",
                                     toString(category), memoryUsed[index], bytes, budget));
    }
    memoryUsed[index] += bytes;
    return {};
}

void Device::Impl::refund(MemoryCategory category, std::uint64_t bytes) {
    const auto index = static_cast<std::size_t>(category);
    memoryUsed[index] -= std::min(memoryUsed[index], bytes);
}

MemoryStats Device::memoryStats() const {
    const Impl& d = *impl_;
    MemoryStats stats;
    for (std::size_t i = 0; i < kMemoryCategoryCount; ++i) {
        stats.categories[i] =
            MemoryCategoryStats{.used = d.memoryUsed[i], .budget = d.desc.memoryBudgets[i]};
    }
    const VkPhysicalDeviceMemoryProperties* memory = nullptr;
    vmaGetMemoryProperties(d.allocator, &memory);
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(d.allocator, budgets.data());
    for (std::uint32_t heap = 0; heap < memory->memoryHeapCount; ++heap) {
        if ((memory->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
            stats.deviceLocalUsage += budgets[heap].usage;
            stats.deviceLocalBudget += budgets[heap].budget;
        }
    }
    return stats;
}

// --- Buffers ------------------------------------------------------------------------------------

Result<BufferHandle> Device::Impl::createBufferInternal(const BufferDesc& bufferDesc,
                                                        VkBufferUsageFlags extraUsage,
                                                        std::uint64_t alignment, bool concurrent) {
    if (auto lost = lostError()) {
        return std::unexpected(*lost);
    }
    if (bufferDesc.size == 0) {
        return makeError(ErrorCode::InvalidArgument, "buffer size must be positive");
    }
    VkBufferCreateInfo bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bufferDesc.size,
        .usage = vk::toVk(bufferDesc.usage) | extraUsage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    // Concurrent buffers are shared by every used queue family without ownership transfers.
    if (concurrent && sharingFamilyCount > 1) {
        bufferInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bufferInfo.queueFamilyIndexCount = sharingFamilyCount;
        bufferInfo.pQueueFamilyIndices = sharingFamilies.data();
    }
    VmaAllocationCreateInfo allocationInfo{.usage = VMA_MEMORY_USAGE_AUTO};
    switch (bufferDesc.location) {
    case MemoryLocation::Device:
        allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        break;
    case MemoryLocation::Upload:
        allocationInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                               VMA_ALLOCATION_CREATE_MAPPED_BIT;
        allocationInfo.requiredFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        break;
    case MemoryLocation::Readback:
        allocationInfo.flags =
            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        allocationInfo.requiredFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        allocationInfo.preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        break;
    }

    BufferRecord record{.category = bufferDesc.category};
    VmaAllocationInfo info{};
    const VkResult result =
        vmaCreateBufferWithAlignment(allocator, &bufferInfo, &allocationInfo, alignment,
                                     &record.buffer, &record.allocation, &info);
    if (result != VK_SUCCESS) {
        return std::unexpected(fail(result, "vmaCreateBuffer"));
    }
    if (auto charged = charge(bufferDesc.category, info.size); !charged) {
        vmaDestroyBuffer(allocator, record.buffer, record.allocation);
        return std::unexpected(charged.error());
    }
    record.charged = info.size;
    record.size = bufferDesc.size;
    record.mapped = static_cast<std::byte*>(info.pMappedData);
    const VkBufferDeviceAddressInfo addressInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = record.buffer};
    record.address = vkGetBufferDeviceAddress(device, &addressInfo);
    setDebugName(VK_OBJECT_TYPE_BUFFER, record.buffer, bufferDesc.debugName);

    auto handle = buffers.emplace(record);
    if (!handle) {
        refund(record.category, record.charged);
        vmaDestroyBuffer(allocator, record.buffer, record.allocation);
    }
    return handle;
}

const BufferRecord& Device::Impl::buffer(BufferHandle handle) const {
    const BufferRecord* record = buffers.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid BufferHandle");
    return *record;
}

std::uint64_t Device::Impl::bufferAlignment(BufferUsage usage) const {
    // Device addresses stay 16-byte aligned; build scratch needs the scratch offset alignment.
    std::uint64_t alignment = 16;
    if (hasAny(usage, BufferUsage::AccelerationStructureScratch)) {
        alignment = std::max(alignment, scratchAlignment());
    }
    return alignment;
}

Result<BufferHandle> Device::createBuffer(const BufferDesc& desc) {
    return impl_->createBufferInternal(desc, 0, impl_->bufferAlignment(desc.usage));
}

Result<BufferHandle> Device::createBuffer(const BufferDesc& desc,
                                          const MemoryPlacement& placement) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (desc.size == 0 || desc.location != MemoryLocation::Device) {
        return makeError(ErrorCode::InvalidArgument, "placed buffers are device-local and sized");
    }
    const MemoryBlockRecord* block = d.memoryBlocks.get(placement.block);
    KAGAMI_ASSERT(block != nullptr, "stale or invalid MemoryBlockHandle");
    const VkBufferCreateInfo bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = desc.size,
        .usage = vk::toVk(desc.usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const auto requirements = memoryRequirements(desc);
    if (!requirements) {
        return std::unexpected(requirements.error());
    }
    KAGAMI_ASSERT(placement.offset % requirements->alignment == 0 &&
                      placement.offset + requirements->size <= block->size,
                  "placement outside the memory block or misaligned");
    BufferRecord record{.category = block->category};
    if (const VkResult result = vmaCreateAliasingBuffer2(
            d.allocator, block->allocation, placement.offset, &bufferInfo, &record.buffer);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vmaCreateAliasingBuffer2"));
    }
    record.size = desc.size;
    const VkBufferDeviceAddressInfo addressInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = record.buffer};
    record.address = vkGetBufferDeviceAddress(d.device, &addressInfo);
    d.setDebugName(VK_OBJECT_TYPE_BUFFER, record.buffer, desc.debugName);
    auto handle = d.buffers.emplace(record);
    if (!handle) {
        vkDestroyBuffer(d.device, record.buffer, nullptr);
    }
    return handle;
}

Result<MemoryRequirements> Device::memoryRequirements(const BufferDesc& desc) const {
    const Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (desc.size == 0) {
        return makeError(ErrorCode::InvalidArgument, "buffer size must be positive");
    }
    const VkBufferCreateInfo bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = desc.size,
        .usage = vk::toVk(desc.usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VkDeviceBufferMemoryRequirements query{
        .sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS, .pCreateInfo = &bufferInfo};
    VkMemoryRequirements2 result{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    vkGetDeviceBufferMemoryRequirements(d.device, &query, &result);
    return MemoryRequirements{.size = result.memoryRequirements.size,
                              .alignment =
                                  std::max<std::uint64_t>(result.memoryRequirements.alignment,
                                                          d.bufferAlignment(desc.usage)),
                              .memoryTypeBits = result.memoryRequirements.memoryTypeBits};
}

void Device::destroyBuffer(BufferHandle handle) {
    Impl& d = *impl_;
    const BufferRecord* record = d.buffers.get(handle);
    if (record == nullptr) {
        return;
    }
    d.retire(RetiredObject{.buffer = record->buffer,
                           .allocation = record->allocation,
                           .category = record->category,
                           .charged = record->charged});
    d.buffers.remove(handle);
}

std::uint64_t Device::bufferAddress(BufferHandle handle) const {
    return impl_->buffer(handle).address;
}

std::span<std::byte> Device::mappedBytes(BufferHandle handle) const {
    const BufferRecord& record = impl_->buffer(handle);
    if (record.mapped == nullptr) {
        return {};
    }
    return {record.mapped, static_cast<std::size_t>(record.size)};
}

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
        writes[count] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = bindlessSet,
                                             .dstBinding = gpu::kBindingSampledTextures,
                                             .dstArrayElement = record.sampledSlot,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                             .pImageInfo = &images[count]};
        ++count;
    }
    if (record.storageSlot != 0) {
        images[count] =
            VkDescriptorImageInfo{.imageView = record.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        writes[count] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = bindlessSet,
                                             .dstBinding = gpu::kBindingStorageTextures,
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

namespace {

VkImageCreateInfo makeImageInfo(const TextureDesc& desc) {
    return VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vk::toVk(desc.format),
        .extent = {desc.width, desc.height, 1},
        .mipLevels = desc.mipLevels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = vk::toVk(desc.usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
}

} // namespace

Result<void> Device::Impl::validateTexture(const TextureDesc& textureDesc) const {
    if (auto lost = lostError()) {
        return std::unexpected(*lost);
    }
    const auto mipLimit =
        static_cast<std::uint32_t>(std::bit_width(std::max(textureDesc.width, textureDesc.height)));
    if (textureDesc.width == 0 || textureDesc.height == 0 || textureDesc.mipLevels == 0 ||
        textureDesc.mipLevels > mipLimit || textureDesc.usage == TextureUsage::None ||
        textureDesc.format == Format::Undefined || textureDesc.format == Format::Rgb32Float) {
        return makeError(ErrorCode::InvalidArgument, "invalid texture descriptor");
    }
    VkImageFormatProperties limits{};
    if (vkGetPhysicalDeviceImageFormatProperties(
            physicalDevice, vk::toVk(textureDesc.format), VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            vk::toVk(textureDesc.usage), 0, &limits) != VK_SUCCESS ||
        textureDesc.width > limits.maxExtent.width ||
        textureDesc.height > limits.maxExtent.height ||
        textureDesc.mipLevels > limits.maxMipLevels) {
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
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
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
        sampledSlots.release(record.sampledSlot);
        storageSlots.release(record.storageSlot);
    };
    if (const VkResult result = vkCreateImageView(device, &viewInfo, nullptr, &record.view);
        result != VK_SUCCESS) {
        cleanup();
        return std::unexpected(fail(result, "vkCreateImageView"));
    }
    if (hasAny(textureDesc.usage, TextureUsage::Sampled)) {
        const auto slot = sampledSlots.allocate();
        if (!slot) {
            cleanup();
            return makeError(ErrorCode::OutOfMemory, "no free sampled-texture slot");
        }
        record.sampledSlot = *slot;
    }
    if (hasAny(textureDesc.usage, TextureUsage::Storage)) {
        const auto slot = storageSlots.allocate();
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
    const VkImageCreateInfo imageInfo = makeImageInfo(desc);
    const VmaAllocationCreateInfo allocationInfo{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    TextureRecord record{.format = desc.format,
                         .width = desc.width,
                         .height = desc.height,
                         .mipLevels = desc.mipLevels,
                         .usage = desc.usage,
                         .category = desc.category};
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
    const VkImageCreateInfo imageInfo = makeImageInfo(desc);
    VkMemoryRequirements requirements{};
    {
        const VkDeviceImageMemoryRequirements query{
            .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &imageInfo};
        VkMemoryRequirements2 result{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceImageMemoryRequirements(d.device, &query, &result);
        requirements = result.memoryRequirements;
    }
    KAGAMI_ASSERT(placement.offset % requirements.alignment == 0 &&
                      placement.offset + requirements.size <= block->size,
                  "placement outside the memory block or misaligned");
    TextureRecord record{.placed = true,
                         .format = desc.format,
                         .width = desc.width,
                         .height = desc.height,
                         .mipLevels = desc.mipLevels,
                         .usage = desc.usage,
                         .category = block->category};
    if (const VkResult result = vmaCreateAliasingImage2(
            d.allocator, block->allocation, placement.offset, &imageInfo, &record.image);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vmaCreateAliasingImage2"));
    }
    return d.finishTexture(record, desc);
}

Result<MemoryRequirements> Device::memoryRequirements(const TextureDesc& desc) const {
    const Impl& d = *impl_;
    if (auto valid = d.validateTexture(desc); !valid) {
        return std::unexpected(valid.error());
    }
    const VkImageCreateInfo imageInfo = makeImageInfo(desc);
    const VkDeviceImageMemoryRequirements query{
        .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &imageInfo};
    VkMemoryRequirements2 result{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    vkGetDeviceImageMemoryRequirements(d.device, &query, &result);
    return MemoryRequirements{.size = result.memoryRequirements.size,
                              .alignment = result.memoryRequirements.alignment,
                              .memoryTypeBits = result.memoryRequirements.memoryTypeBits};
}

// --- Memory blocks ------------------------------------------------------------------------------

Result<MemoryBlockHandle> Device::createMemoryBlock(const MemoryBlockDesc& desc) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (desc.size == 0 || desc.memoryTypeBits == 0) {
        return makeError(ErrorCode::InvalidArgument, "memory block needs a size and memory types");
    }
    const VkMemoryRequirements requirements{
        .size = desc.size, .alignment = 1, .memoryTypeBits = desc.memoryTypeBits};
    // Dedicated: the block starts at offset 0 of its own allocation, so every placement
    // alignment the caller honours is also absolute.
    const VmaAllocationCreateInfo allocationInfo{
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
        .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    MemoryBlockRecord record{.size = desc.size, .category = desc.category};
    VmaAllocationInfo info{};
    if (const VkResult result = vmaAllocateMemory(d.allocator, &requirements, &allocationInfo,
                                                  &record.allocation, &info);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vmaAllocateMemory(block)"));
    }
    if (auto charged = d.charge(desc.category, info.size); !charged) {
        vmaFreeMemory(d.allocator, record.allocation);
        return std::unexpected(charged.error());
    }
    record.charged = info.size;
    if (!desc.debugName.empty()) {
        const std::string name(desc.debugName);
        vmaSetAllocationName(d.allocator, record.allocation, name.c_str());
    }
    auto handle = d.memoryBlocks.emplace(record);
    if (!handle) {
        d.refund(record.category, record.charged);
        vmaFreeMemory(d.allocator, record.allocation);
    }
    return handle;
}

void Device::destroyMemoryBlock(MemoryBlockHandle handle) {
    Impl& d = *impl_;
    const MemoryBlockRecord* record = d.memoryBlocks.get(handle);
    if (record == nullptr) {
        return;
    }
    d.retire(RetiredObject{.allocation = record->allocation,
                           .category = record->category,
                           .charged = record->charged});
    d.memoryBlocks.remove(handle);
}

void Device::destroyTexture(TextureHandle handle) {
    Impl& d = *impl_;
    const TextureRecord* record = d.textures.get(handle);
    if (record == nullptr) {
        return;
    }
    KAGAMI_ASSERT(record->allocation != VK_NULL_HANDLE || record->placed,
                  "swapchain images are owned by their swapchain");
    d.retire(RetiredObject{
        .image = record->image,
        .view = record->view,
        .allocation = record->allocation,
        .slotKinds = {RetiredObject::SlotKind::Sampled, RetiredObject::SlotKind::Storage},
        .slots = {record->sampledSlot, record->storageSlot},
        .category = record->category,
        .charged = record->charged});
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
    const bool anisotropic = desc.maxAnisotropy > 1.0F;
    const VkSamplerCreateInfo samplerInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = vk::toVkFilter(desc.magFilter),
        .minFilter = vk::toVkFilter(desc.minFilter),
        .mipmapMode = vk::toVkMipmap(desc.mipFilter),
        .addressModeU = vk::toVk(desc.addressU),
        .addressModeV = vk::toVk(desc.addressV),
        .addressModeW = vk::toVk(desc.addressW),
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0F,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    if (anisotropic) {
        return makeError(ErrorCode::Unsupported,
                         "anisotropic filtering is not enabled on the device yet");
    }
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
    d.retire(RetiredObject{.sampler = record->sampler,
                           .slotKinds = {RetiredObject::SlotKind::Sampler},
                           .slots = {record->slot}});
    d.samplers.remove(handle);
}

std::uint32_t Device::samplerIndex(SamplerHandle handle) const {
    const SamplerRecord* record = impl_->samplers.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid SamplerHandle");
    return record->slot;
}

} // namespace kagami::rhi
