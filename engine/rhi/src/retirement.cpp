// SPDX-License-Identifier: Apache-2.0
// Global bindless descriptor set, bindless slot allocator and timeline-gated deferred retirement.

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <array>
#include <type_traits>
#include <utility>

namespace kagami::rhi {

// --- SlotAllocator ------------------------------------------------------------------------------

std::optional<std::uint32_t> SlotAllocator::allocate() {
    if (!free_.empty()) {
        const std::uint32_t slot = free_.back();
        free_.pop_back();
        return slot;
    }
    if (next_ >= capacity_) {
        return std::nullopt;
    }
    return next_++;
}

void SlotAllocator::release(std::uint32_t slot) {
    if (slot != 0) {
        free_.push_back(slot);
    }
}

// --- Bindless descriptor set --------------------------------------------------------------------

Result<void> Device::Impl::createBindlessSet() {
    constexpr auto kBindingFlags =
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT} |
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT} |
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT};
    const std::array<VkDescriptorSetLayoutBinding, 7> bindings{{
        {gpu::kBindingSampledTextures, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaxSampledTextures,
         VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingSamplers, VK_DESCRIPTOR_TYPE_SAMPLER, gpu::kMaxSamplers, VK_SHADER_STAGE_ALL,
         nullptr},
        {gpu::kBindingStorageTextures, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpu::kMaxStorageTextures,
         VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingAccelerationStructures, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
         gpu::kMaxAccelerationStructures, VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingStorageTexturesUint, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         gpu::kMaxStorageTextures, VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingSampledTextures3D, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaxTextures3D,
         VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingStorageTextures3D, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpu::kMaxTextures3D,
         VK_SHADER_STAGE_ALL, nullptr},
    }};
    std::array<VkDescriptorBindingFlags, bindings.size()> flags{};
    flags.fill(kBindingFlags);
    const VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(flags.size()),
        .pBindingFlags = flags.data(),
    };
    const VkDescriptorSetLayoutCreateInfo layoutInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsInfo,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = static_cast<std::uint32_t>(bindings.size()),
        .pBindings = bindings.data(),
    };
    if (const VkResult result =
            vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &bindlessLayout);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreateDescriptorSetLayout"));
    }

    const std::array<VkDescriptorPoolSize, 4> sizes{{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaxSampledTextures + gpu::kMaxTextures3D},
        {VK_DESCRIPTOR_TYPE_SAMPLER, gpu::kMaxSamplers},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, (2 * gpu::kMaxStorageTextures) + gpu::kMaxTextures3D},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, gpu::kMaxAccelerationStructures},
    }};
    const VkDescriptorPoolCreateInfo poolInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = static_cast<std::uint32_t>(sizes.size()),
        .pPoolSizes = sizes.data(),
    };
    if (const VkResult result = vkCreateDescriptorPool(device, &poolInfo, nullptr, &bindlessPool);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreateDescriptorPool"));
    }
    const VkDescriptorSetAllocateInfo allocateInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = bindlessPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &bindlessLayout,
    };
    if (const VkResult result = vkAllocateDescriptorSets(device, &allocateInfo, &bindlessSet);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkAllocateDescriptorSets"));
    }
    setDebugName(VK_OBJECT_TYPE_DESCRIPTOR_SET, bindlessSet, "bindless");

    const VkPushConstantRange pushRange{
        .stageFlags = VK_SHADER_STAGE_ALL, .offset = 0, .size = gpu::kPushConstantSize};
    const VkPipelineLayoutCreateInfo pipelineLayoutInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &bindlessLayout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pushRange,
    };
    if (const VkResult result =
            vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreatePipelineLayout"));
    }
    return {};
}

// --- Deferred retirement ------------------------------------------------------------------------

void Device::Impl::refreshCompleted() {
    for (QueueState& queue : queues) {
        std::uint64_t value = 0;
        if (vkGetSemaphoreCounterValue(device, queue.timeline, &value) == VK_SUCCESS) {
            queue.completed = std::max(queue.completed, value);
        }
    }
}

std::array<std::uint64_t, kQueueTypeCount> Device::Impl::retireFence() const {
    std::array<std::uint64_t, kQueueTypeCount> fence{};
    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        fence[q] = queues[q].submitted;
    }
    return fence;
}

void Device::Impl::retire(RetiredObject object, Retire when) {
    object.after = retireFence();
    memoryRetiring.at(static_cast<std::size_t>(object.category)) += object.charged;
    if (when == Retire::Now) {
        destroyRetired(object);
        return;
    }
    retired.push_back(object);
}

void Device::Impl::collectRetired() {
    // Fences are captured from monotonic counters, so the deque is ordered by readiness.
    while (!retired.empty()) {
        RetiredObject& front = retired.front();
        bool ready = true;
        for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
            ready = ready && front.after[q] <= queues[q].completed;
        }
        if (!ready) {
            break;
        }
        destroyRetired(front);
        retired.pop_front();
    }
}

void Device::Impl::destroyRetired(RetiredObject& object) {
    const auto destroyPayload = [this](const auto& item) noexcept {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, RetiredBuffer>) {
            if (item.allocation != VK_NULL_HANDLE) {
                vmaDestroyBuffer(allocator, item.buffer, item.allocation);
            } else {
                vkDestroyBuffer(device, item.buffer, nullptr); // placed
            }
        } else if constexpr (std::is_same_v<T, RetiredTexture>) {
            vkDestroyImageView(device, item.view, nullptr);
            if (item.allocation != VK_NULL_HANDLE) {
                vmaDestroyImage(allocator, item.image, item.allocation);
            } else {
                vkDestroyImage(device, item.image, nullptr); // placed
            }
            (item.volume ? sampledSlots3D : sampledSlots).release(item.sampledSlot);
            (item.volume ? storageSlots3D : storageSlots).release(item.storageSlot);
        } else if constexpr (std::is_same_v<T, RetiredMemoryBlock>) {
            vmaFreeMemory(allocator, item.allocation);
        } else if constexpr (std::is_same_v<T, RetiredSampler>) {
            vkDestroySampler(device, item.sampler, nullptr);
            samplerSlots.release(item.slot);
        } else if constexpr (std::is_same_v<T, RetiredPipeline>) {
            vkDestroyPipeline(device, item.pipeline, nullptr);
        } else {
            static_assert(std::is_same_v<T, RetiredAccelerationStructure>);
            vkDestroyAccelerationStructureKHR(device, item.structure, nullptr);
            accelerationSlots.release(item.slot);
            compactionSlots.release(item.compactionQuery);
        }
    };
    const bool destroyed = [&]<std::size_t... I>(std::index_sequence<I...>) noexcept {
        return ((std::get_if<I>(&object.payload) != nullptr
                     ? (destroyPayload(*std::get_if<I>(&object.payload)), true)
                     : false) ||
                ...);
    }(std::make_index_sequence<std::variant_size_v<RetiredPayload>>{});
    KAGAMI_ASSERT(destroyed, "RetiredObject payload was valueless");
    memoryRetiring.at(static_cast<std::size_t>(object.category)) -= object.charged;
    refund(object.category, object.charged);
}

} // namespace kagami::rhi
