// SPDX-License-Identifier: Apache-2.0
// Memory-category budgets, buffers (standalone and placed) and memory blocks.

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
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
    KAGAMI_ASSERT(memoryUsed[index] >= bytes, "memory category accounting underflow");
    memoryUsed[index] -= bytes;
}

MemoryStats Device::memoryStats() const {
    const Impl& d = *impl_;
    MemoryStats stats;
    for (std::size_t i = 0; i < kMemoryCategoryCount; ++i) {
        stats.categories[i] = MemoryCategoryStats{.used = d.memoryUsed[i],
                                                  .retiring = d.memoryRetiring[i],
                                                  .budget = d.desc.memoryBudgets[i]};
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

void Device::destroyBuffer(BufferHandle handle, Retire when) {
    Impl& d = *impl_;
    const BufferRecord* record = d.buffers.get(handle);
    if (record == nullptr) {
        return;
    }
    d.retire(RetiredObject{.payload = RetiredBuffer{.buffer = record->buffer,
                                                    .allocation = record->allocation},
                           .category = record->category,
                           .charged = record->charged},
             when);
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
    d.retire(RetiredObject{.payload = RetiredMemoryBlock{.allocation = record->allocation},
                           .category = record->category,
                           .charged = record->charged});
    d.memoryBlocks.remove(handle);
}

} // namespace kagami::rhi
