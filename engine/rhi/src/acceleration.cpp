// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <format>
#include <vector>

namespace kagami::rhi {
namespace {

// The spec requires acceleration-structure storage offsets to be multiples of 256.
constexpr std::uint64_t kStorageAlignment = 256;

VkAccelerationStructureGeometryKHR triangleGeometry(const BlasGeometryShape& shape,
                                                    VkDeviceAddress vertices, std::uint32_t stride,
                                                    VkDeviceAddress indices, bool opaque) {
    return VkAccelerationStructureGeometryKHR{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .geometry =
            {.triangles = {.sType =
                               VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                           .vertexFormat = shape.vertexFormat,
                           .vertexData = {.deviceAddress = vertices},
                           .vertexStride = stride,
                           .maxVertex = shape.maxVertex,
                           .indexType = shape.indexType,
                           .indexData = {.deviceAddress = indices}}},
        .flags = opaque ? VkGeometryFlagsKHR{VK_GEOMETRY_OPAQUE_BIT_KHR} : VkGeometryFlagsKHR{0},
    };
}

VkAccelerationStructureGeometryKHR instanceGeometry(VkDeviceAddress instances) {
    return VkAccelerationStructureGeometryKHR{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry =
            {.instances = {.sType =
                               VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                           .arrayOfPointers = VK_FALSE,
                           .data = {.deviceAddress = instances}}},
    };
}

} // namespace

namespace {

Result<AccelerationStructureHandle>
createStructure(Device::Impl& d, AccelerationStructureRecord record,
                std::span<const VkAccelerationStructureGeometryKHR> geometries,
                std::span<const std::uint32_t> maxPrimitives, std::string_view debugName) {
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    const VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = record.topLevel ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                                : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = vk::toVk(record.flags),
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = static_cast<std::uint32_t>(geometries.size()),
        .pGeometries = geometries.data(),
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(d.device,
                                            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &buildInfo, maxPrimitives.data(), &sizes);
    record.sizes = AccelerationStructureSizes{.storage = sizes.accelerationStructureSize,
                                              .buildScratch = sizes.buildScratchSize,
                                              .updateScratch = sizes.updateScratchSize};

    auto storage = d.createBufferInternal(
        BufferDesc{.size = sizes.accelerationStructureSize,
                   .usage = BufferUsage::None,
                   .location = MemoryLocation::Device,
                   .category = MemoryCategory::AccelerationStructures,
                   .debugName = debugName},
        // Concurrent: structures built on one queue and traced on another need no ownership
        // transfer, only the graph's timeline waits (docs/render_graph.md).
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, kStorageAlignment, true);
    if (!storage) {
        return std::unexpected(storage.error());
    }
    record.storage = *storage;
    const VkAccelerationStructureCreateInfoKHR createInfo{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = d.buffer(record.storage).buffer,
        .size = sizes.accelerationStructureSize,
        .type = buildInfo.type,
    };
    // Captures the handle, not the record: the record is moved into the pool below.
    const auto releaseStorage = [&d, storageHandle = record.storage] {
        const BufferRecord& buffer = d.buffer(storageHandle);
        d.refund(buffer.category, buffer.charged);
        vmaDestroyBuffer(d.allocator, buffer.buffer, buffer.allocation);
        d.buffers.remove(storageHandle);
    };
    if (const VkResult result =
            vkCreateAccelerationStructureKHR(d.device, &createInfo, nullptr, &record.structure);
        result != VK_SUCCESS) {
        releaseStorage();
        return std::unexpected(d.fail(result, "vkCreateAccelerationStructureKHR"));
    }
    const VkAccelerationStructureDeviceAddressInfoKHR addressInfo{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = record.structure,
    };
    record.address = vkGetAccelerationStructureDeviceAddressKHR(d.device, &addressInfo);
    d.setDebugName(VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR, record.structure, debugName);

    // Only top-level structures are traced, so only they occupy bindless slots.
    if (record.topLevel) {
        const auto slot = d.accelerationSlots.allocate();
        if (!slot) {
            vkDestroyAccelerationStructureKHR(d.device, record.structure, nullptr);
            releaseStorage();
            return makeError(ErrorCode::OutOfMemory, "no free acceleration-structure slot");
        }
        record.slot = *slot;
        const VkWriteDescriptorSetAccelerationStructureKHR structureWrite{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1,
            .pAccelerationStructures = &record.structure,
        };
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &structureWrite,
            .dstSet = d.bindlessSet,
            .dstBinding = gpu::kBindingAccelerationStructures,
            .dstArrayElement = record.slot,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        };
        vkUpdateDescriptorSets(d.device, 1, &write, 0, nullptr);
    }

    VkAccelerationStructureKHR structure = record.structure;
    const std::uint32_t slot = record.slot;
    auto handle = d.accelerationStructures.emplace(std::move(record));
    if (!handle) {
        d.accelerationSlots.release(slot);
        vkDestroyAccelerationStructureKHR(d.device, structure, nullptr);
        releaseStorage();
    }
    return handle;
}

} // namespace

Result<AccelerationStructureHandle> Device::createBlas(const BlasDesc& desc) {
    Impl& d = *impl_;
    if (desc.geometries.empty()) {
        return makeError(ErrorCode::InvalidArgument, "a BLAS needs at least one geometry");
    }
    AccelerationStructureRecord record{.topLevel = false, .flags = desc.flags};
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<std::uint32_t> maxPrimitives;
    for (const BlasTriangles& triangles : desc.geometries) {
        if (triangles.vertexCount == 0 || triangles.triangleCount == 0 ||
            triangles.vertexFormat != Format::Rgb32Float) {
            return makeError(ErrorCode::InvalidArgument,
                             "BLAS geometry needs Rgb32Float vertices and at least one triangle");
        }
        const BlasGeometryShape shape{
            .vertexFormat = vk::toVk(triangles.vertexFormat),
            .indexType = triangles.indexBuffer.isValid() ? vk::toVk(triangles.indexType)
                                                         : VK_INDEX_TYPE_NONE_KHR,
            .maxVertex = triangles.vertexCount - 1,
            .maxTriangles = triangles.triangleCount,
        };
        record.geometries.push_back(shape);
        geometries.push_back(
            triangleGeometry(shape, 0, triangles.vertexStride, 0, triangles.opaque));
        maxPrimitives.push_back(triangles.triangleCount);
    }
    return createStructure(d, std::move(record), geometries, maxPrimitives, desc.debugName);
}

Result<AccelerationStructureHandle> Device::createTlas(const TlasDesc& desc) {
    if (desc.maxInstances == 0) {
        return makeError(ErrorCode::InvalidArgument, "a TLAS needs maxInstances > 0");
    }
    AccelerationStructureRecord record{
        .topLevel = true, .flags = desc.flags, .maxInstances = desc.maxInstances};
    const std::array<VkAccelerationStructureGeometryKHR, 1> geometries{instanceGeometry(0)};
    const std::array<std::uint32_t, 1> maxPrimitives{desc.maxInstances};
    return createStructure(*impl_, std::move(record), geometries, maxPrimitives, desc.debugName);
}

void Device::destroyAccelerationStructure(AccelerationStructureHandle handle) {
    Impl& d = *impl_;
    const AccelerationStructureRecord* record = d.accelerationStructures.get(handle);
    if (record == nullptr) {
        return;
    }
    const BufferHandle storage = record->storage;
    d.retire(RetiredObject{.structure = record->structure,
                           .slotKinds = {record->topLevel
                                             ? RetiredObject::SlotKind::AccelerationStructure
                                             : RetiredObject::SlotKind::None},
                           .slots = {record->slot}});
    d.accelerationStructures.remove(handle);
    // Retired after the structure, so it outlives it.
    destroyBuffer(storage);
}

AccelerationStructureSizes
Device::accelerationStructureSizes(AccelerationStructureHandle handle) const {
    const AccelerationStructureRecord* record = impl_->accelerationStructures.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid AccelerationStructureHandle");
    return record->sizes;
}

std::uint64_t Device::accelerationStructureAddress(AccelerationStructureHandle handle) const {
    const AccelerationStructureRecord* record = impl_->accelerationStructures.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid AccelerationStructureHandle");
    return record->address;
}

std::uint64_t Device::accelerationStructureScratchAlignment() const noexcept {
    return impl_->scratchAlignment();
}

std::uint32_t Device::accelerationStructureIndex(AccelerationStructureHandle handle) const {
    const AccelerationStructureRecord* record = impl_->accelerationStructures.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid AccelerationStructureHandle");
    return record->slot;
}

// --- Builds (recorded through CommandList) ------------------------------------------------------

void CommandList::buildBlas(AccelerationStructureHandle blas,
                            std::span<const BlasTriangles> geometries, BuildMode mode,
                            BufferHandle scratch, std::uint64_t scratchOffset) {
    KAGAMI_ASSERT(state_ != nullptr && state_->open && state_->frame == frame_,
                  "recording into a submitted command list or one from an earlier frame");
    Device::Impl& d = *state_->device;
    KAGAMI_ASSERT(scratchOffset % d.scratchAlignment() == 0,
                  "scratch offset must honour accelerationStructureScratchAlignment()");
    const AccelerationStructureRecord* record = d.accelerationStructures.get(blas);
    KAGAMI_ASSERT(record != nullptr && !record->topLevel, "buildBlas() needs a live BLAS");
    KAGAMI_ASSERT(geometries.size() == record->geometries.size(),
                  "BLAS builds must use the geometry count it was created with");
    KAGAMI_ASSERT(mode == BuildMode::Build ||
                      hasAny(record->flags, AccelerationStructureFlags::AllowUpdate),
                  "BLAS update requires AllowUpdate");

    std::vector<VkAccelerationStructureGeometryKHR>& vkGeometries = state_->scratch.geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR>& ranges = state_->scratch.buildRanges;
    vkGeometries.clear();
    ranges.clear();
    for (std::size_t i = 0; i < geometries.size(); ++i) {
        const BlasTriangles& triangles = geometries[i];
        BlasGeometryShape shape = record->geometries[i];
        KAGAMI_ASSERT(triangles.triangleCount <= shape.maxTriangles &&
                          triangles.vertexCount - 1 <= shape.maxVertex,
                      "BLAS geometry exceeds the size it was created with");
        shape.maxVertex = triangles.vertexCount - 1;
        const VkDeviceAddress vertices =
            d.buffer(triangles.vertexBuffer).address + triangles.vertexOffset;
        const VkDeviceAddress indices =
            triangles.indexBuffer.isValid()
                ? d.buffer(triangles.indexBuffer).address + triangles.indexOffset
                : 0;
        vkGeometries.push_back(
            triangleGeometry(shape, vertices, triangles.vertexStride, indices, triangles.opaque));
        ranges.push_back(
            VkAccelerationStructureBuildRangeInfoKHR{.primitiveCount = triangles.triangleCount});
    }
    const VkAccelerationStructureBuildGeometryInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = vk::toVk(record->flags),
        .mode = mode == BuildMode::Update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                                          : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .srcAccelerationStructure = mode == BuildMode::Update ? record->structure : VK_NULL_HANDLE,
        .dstAccelerationStructure = record->structure,
        .geometryCount = static_cast<std::uint32_t>(vkGeometries.size()),
        .pGeometries = vkGeometries.data(),
        .scratchData = {.deviceAddress = d.buffer(scratch).address + scratchOffset},
    };
    const VkAccelerationStructureBuildRangeInfoKHR* rangePointer = ranges.data();
    vkCmdBuildAccelerationStructuresKHR(state_->commandBuffer, 1, &info, &rangePointer);
}

void CommandList::buildTlas(AccelerationStructureHandle tlas, BufferHandle instances,
                            std::uint64_t instancesOffset, std::uint32_t instanceCount,
                            BuildMode mode, BufferHandle scratch, std::uint64_t scratchOffset) {
    KAGAMI_ASSERT(state_ != nullptr && state_->open && state_->frame == frame_,
                  "recording into a submitted command list or one from an earlier frame");
    Device::Impl& d = *state_->device;
    KAGAMI_ASSERT(scratchOffset % d.scratchAlignment() == 0,
                  "scratch offset must honour accelerationStructureScratchAlignment()");
    const AccelerationStructureRecord* record = d.accelerationStructures.get(tlas);
    KAGAMI_ASSERT(record != nullptr && record->topLevel, "buildTlas() needs a live TLAS");
    KAGAMI_ASSERT(instancesOffset % 16 == 0, "TLAS instance data must be 16-byte aligned");
    KAGAMI_ASSERT(instanceCount <= record->maxInstances, "TLAS instance count exceeds its maximum");
    KAGAMI_ASSERT(mode == BuildMode::Build ||
                      hasAny(record->flags, AccelerationStructureFlags::AllowUpdate),
                  "TLAS update requires AllowUpdate");
    const VkAccelerationStructureGeometryKHR geometry =
        instanceGeometry(d.buffer(instances).address + instancesOffset);
    const VkAccelerationStructureBuildGeometryInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = vk::toVk(record->flags),
        .mode = mode == BuildMode::Update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                                          : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .srcAccelerationStructure = mode == BuildMode::Update ? record->structure : VK_NULL_HANDLE,
        .dstAccelerationStructure = record->structure,
        .geometryCount = 1,
        .pGeometries = &geometry,
        .scratchData = {.deviceAddress = d.buffer(scratch).address + scratchOffset},
    };
    const VkAccelerationStructureBuildRangeInfoKHR range{.primitiveCount = instanceCount};
    const VkAccelerationStructureBuildRangeInfoKHR* rangePointer = &range;
    vkCmdBuildAccelerationStructuresKHR(state_->commandBuffer, 1, &info, &rangePointer);
}

} // namespace kagami::rhi
