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

/// The geometry of a BLAS create or size query, without addresses.
struct BlasGeometries {
    std::vector<BlasGeometryShape> shapes;
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<std::uint32_t> maxPrimitives;
};

Result<BlasGeometries> blasGeometries(const BlasDesc& desc) {
    if (desc.geometries.empty()) {
        return makeError(ErrorCode::InvalidArgument, "a BLAS needs at least one geometry");
    }
    BlasGeometries out;
    for (const BlasTriangles& triangles : desc.geometries) {
        if (triangles.vertexCount == 0 || triangles.triangleCount == 0 ||
            triangles.vertexFormat != Format::Rgb32Float) {
            return makeError(ErrorCode::InvalidArgument,
                             "BLAS geometry needs Rgb32Float vertices and at least one triangle");
        }
        const BlasGeometryShape shape{
            .vertexFormat = vk::toVk(triangles.vertexFormat),
            .indexType =
                triangles.indexBuffer.isValid() ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_NONE_KHR,
            .maxVertex = triangles.vertexCount - 1,
            .maxTriangles = triangles.triangleCount,
        };
        out.shapes.push_back(shape);
        out.geometries.push_back(
            triangleGeometry(shape, 0, triangles.vertexStride, 0, triangles.opaque));
        out.maxPrimitives.push_back(triangles.triangleCount);
    }
    return out;
}

VkAccelerationStructureBuildGeometryInfoKHR
buildInfoOf(bool topLevel, AccelerationStructureFlags flags,
            std::span<const VkAccelerationStructureGeometryKHR> geometries) {
    return {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = topLevel ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                             : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            .flags = vk::toVk(flags),
            .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = static_cast<std::uint32_t>(geometries.size()),
            .pGeometries = geometries.data()};
}

AccelerationStructureSizes buildSizes(const Device::Impl& d,
                                      const VkAccelerationStructureBuildGeometryInfoKHR& buildInfo,
                                      std::span<const std::uint32_t> maxPrimitives) {
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(d.device,
                                            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &buildInfo, maxPrimitives.data(), &sizes);
    return {.storage = sizes.accelerationStructureSize,
            .buildScratch = sizes.buildScratchSize,
            .updateScratch = sizes.updateScratchSize};
}

Result<AccelerationStructureHandle>
createStructure(Device::Impl& d, AccelerationStructureRecord record,
                std::span<const VkAccelerationStructureGeometryKHR> geometries,
                std::span<const std::uint32_t> maxPrimitives, std::string_view debugName,
                std::uint64_t storageSize = 0) {
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    const VkAccelerationStructureBuildGeometryInfoKHR buildInfo =
        buildInfoOf(record.topLevel, record.flags, geometries);
    record.sizes = buildSizes(d, buildInfo, maxPrimitives);
    // A compacted copy needs only its queried size; scratch sizes still describe later updates.
    if (storageSize != 0) {
        record.sizes.storage = storageSize;
    }

    auto storage = d.createBufferInternal(
        BufferDesc{.size = record.sizes.storage,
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
        .size = record.sizes.storage,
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

    if (hasAny(record.flags, AccelerationStructureFlags::AllowCompaction)) {
        const auto query = d.allocateCompactionQuery();
        if (!query) {
            vkDestroyAccelerationStructureKHR(d.device, record.structure, nullptr);
            releaseStorage();
            return std::unexpected(query.error());
        }
        record.compactionQuery = *query;
    }

    // Only top-level structures are traced, so only they occupy bindless slots.
    if (record.topLevel) {
        const auto slot = d.accelerationSlots.allocate();
        if (!slot) {
            if (record.compactionQuery != 0) {
                d.compactionSlots.release(record.compactionQuery);
            }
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
    const std::uint32_t query = record.compactionQuery;
    auto handle = d.accelerationStructures.emplace(std::move(record));
    if (!handle) {
        d.accelerationSlots.release(slot);
        d.compactionSlots.release(query);
        vkDestroyAccelerationStructureKHR(d.device, structure, nullptr);
        releaseStorage();
    }
    return handle;
}

} // namespace

Result<std::uint32_t> Device::Impl::allocateCompactionQuery() {
    if (compactionQueries == VK_NULL_HANDLE) {
        const VkQueryPoolCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
            .queryCount = kMaxCompactionQueries,
        };
        if (const VkResult result = vkCreateQueryPool(device, &info, nullptr, &compactionQueries);
            result != VK_SUCCESS) {
            return std::unexpected(fail(result, "vkCreateQueryPool"));
        }
    }
    const auto slot = compactionSlots.allocate();
    if (!slot) {
        return makeError(ErrorCode::OutOfMemory, "no free compacted-size query");
    }
    // Unavailable until writeCompactedSize() runs; a released slot's last write has retired.
    vkResetQueryPool(device, compactionQueries, *slot, 1);
    return *slot;
}

Result<AccelerationStructureHandle> Device::createBlas(const BlasDesc& desc) {
    Impl& d = *impl_;
    auto shape = blasGeometries(desc);
    if (!shape) {
        return std::unexpected(shape.error());
    }
    if (hasAny(desc.flags, AccelerationStructureFlags::AllowCompaction) &&
        !hasAny(desc.flags, AccelerationStructureFlags::PreferFastTrace)) {
        // Not a Vulkan rule: compaction only pays for structures kept and traced for a while.
        return makeError(ErrorCode::InvalidArgument, "compactable BLASes are PreferFastTrace");
    }
    AccelerationStructureRecord record{
        .topLevel = false, .flags = desc.flags, .geometries = std::move(shape->shapes)};
    return createStructure(d, std::move(record), shape->geometries, shape->maxPrimitives,
                           desc.debugName);
}

Result<AccelerationStructureSizes> Device::blasSizes(const BlasDesc& desc) const {
    const auto shape = blasGeometries(desc);
    if (!shape) {
        return std::unexpected(shape.error());
    }
    return buildSizes(*impl_, buildInfoOf(false, desc.flags, shape->geometries),
                      shape->maxPrimitives);
}

Result<AccelerationStructureHandle> Device::createTlas(const TlasDesc& desc) {
    if (desc.maxInstances == 0) {
        return makeError(ErrorCode::InvalidArgument, "a TLAS needs maxInstances > 0");
    }
    if (hasAny(desc.flags, AccelerationStructureFlags::AllowCompaction)) {
        return makeError(ErrorCode::InvalidArgument, "a TLAS does not support AllowCompaction");
    }
    AccelerationStructureRecord record{
        .topLevel = true, .flags = desc.flags, .maxInstances = desc.maxInstances};
    const std::array<VkAccelerationStructureGeometryKHR, 1> geometries{instanceGeometry(0)};
    const std::array<std::uint32_t, 1> maxPrimitives{desc.maxInstances};
    return createStructure(*impl_, std::move(record), geometries, maxPrimitives, desc.debugName);
}

Result<AccelerationStructureHandle> Device::createCompactedBlas(AccelerationStructureHandle source,
                                                                std::uint64_t compactedSize,
                                                                std::string_view debugName) {
    Impl& d = *impl_;
    const AccelerationStructureRecord* from = d.accelerationStructures.get(source);
    KAGAMI_ASSERT(from != nullptr && !from->topLevel &&
                      hasAny(from->flags, AccelerationStructureFlags::AllowCompaction),
                  "createCompactedBlas() needs a live AllowCompaction BLAS");
    KAGAMI_ASSERT(compactedSize != 0 && compactedSize <= from->sizes.storage,
                  "compacted size must come from compactedSize()");
    AccelerationStructureRecord record{.topLevel = false,
                                       .flags = from->flags &
                                                (AccelerationStructureFlags::AllowUpdate |
                                                 AccelerationStructureFlags::PreferFastTrace |
                                                 AccelerationStructureFlags::PreferFastBuild),
                                       .geometries = from->geometries};
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<std::uint32_t> maxPrimitives;
    for (const BlasGeometryShape& shape : record.geometries) {
        geometries.push_back(triangleGeometry(shape, 0, 0, 0, true));
        maxPrimitives.push_back(shape.maxTriangles);
    }
    return createStructure(d, std::move(record), geometries, maxPrimitives, debugName,
                           compactedSize);
}

std::optional<std::uint64_t> Device::compactedSize(AccelerationStructureHandle blas) const {
    const Impl& d = *impl_;
    const AccelerationStructureRecord* record = d.accelerationStructures.get(blas);
    KAGAMI_ASSERT(record != nullptr && record->compactionQuery != 0,
                  "compactedSize() needs a live AllowCompaction BLAS");
    std::array<std::uint64_t, 2> result{}; // size, availability
    const VkResult status = vkGetQueryPoolResults(
        d.device, d.compactionQueries, record->compactionQuery, 1, sizeof(result), result.data(),
        sizeof(result), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if ((status != VK_SUCCESS && status != VK_NOT_READY) || result[1] == 0) {
        return std::nullopt;
    }
    return result[0];
}

void Device::destroyAccelerationStructure(AccelerationStructureHandle handle) {
    Impl& d = *impl_;
    const AccelerationStructureRecord* record = d.accelerationStructures.get(handle);
    if (record == nullptr) {
        return;
    }
    const BufferHandle storage = record->storage;
    d.retire(RetiredObject{
        .payload = RetiredAccelerationStructure{.structure = record->structure,
                                                .slot = record->topLevel ? record->slot : 0U,
                                                .compactionQuery = record->compactionQuery}});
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
    const BlasBuild build{blas, geometries, mode, scratchOffset};
    buildBlas(std::span(&build, 1), scratch);
}

void CommandList::buildBlas(std::span<const BlasBuild> builds, BufferHandle scratch) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    if (builds.empty()) {
        return;
    }

    Device::Impl& d = *s.device;
    const VkDeviceAddress scratchAddress = d.buffer(scratch).address;
    auto& vkGeometries = s.scratch.geometries;
    auto& ranges = s.scratch.buildRanges;
    auto& infos = s.scratch.builds;
    auto& rangePointers = s.scratch.buildRangePointers;
    vkGeometries.clear();
    ranges.clear();
    infos.clear();
    rangePointers.clear();

    // Keep the geometry and range pointers stable until the Vulkan call records the batch.
    std::size_t geometryCount = 0;
    for (const BlasBuild& build : builds) {
        geometryCount += build.geometries.size();
    }
    vkGeometries.reserve(geometryCount);
    ranges.reserve(geometryCount);
    infos.reserve(builds.size());
    rangePointers.reserve(builds.size());

    for (const BlasBuild& build : builds) {
        KAGAMI_ASSERT(build.scratchOffset % d.scratchAlignment() == 0,
                      "scratch offset must honour accelerationStructureScratchAlignment()");
        const AccelerationStructureRecord* record = d.accelerationStructures.get(build.blas);
        KAGAMI_ASSERT(record != nullptr && !record->topLevel, "buildBlas() needs a live BLAS");
        KAGAMI_ASSERT(build.geometries.size() == record->geometries.size(),
                      "BLAS builds must use the geometry count it was created with");
        KAGAMI_ASSERT(build.mode == BuildMode::Build ||
                          hasAny(record->flags, AccelerationStructureFlags::AllowUpdate),
                      "BLAS update requires AllowUpdate");

        const std::size_t firstGeometry = vkGeometries.size();
        for (std::size_t i = 0; i < build.geometries.size(); ++i) {
            const BlasTriangles& triangles = build.geometries[i];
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
            vkGeometries.push_back(triangleGeometry(shape, vertices, triangles.vertexStride,
                                                    indices, triangles.opaque));
            ranges.push_back(VkAccelerationStructureBuildRangeInfoKHR{.primitiveCount =
                                                                          triangles.triangleCount});
        }
        const VkAccelerationStructureBuildGeometryInfoKHR info{
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            .flags = vk::toVk(record->flags),
            .mode = build.mode == BuildMode::Update
                        ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                        : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .srcAccelerationStructure =
                build.mode == BuildMode::Update ? record->structure : VK_NULL_HANDLE,
            .dstAccelerationStructure = record->structure,
            .geometryCount = static_cast<std::uint32_t>(build.geometries.size()),
            .pGeometries = std::span(vkGeometries).subspan(firstGeometry).data(),
            .scratchData = {.deviceAddress = scratchAddress + build.scratchOffset},
        };
        infos.push_back(info);
        rangePointers.push_back(std::span(ranges).subspan(firstGeometry).data());
    }
    vkCmdBuildAccelerationStructuresKHR(s.commandBuffer, static_cast<std::uint32_t>(infos.size()),
                                        infos.data(), rangePointers.data());
}

void CommandList::buildTlas(AccelerationStructureHandle tlas, BufferHandle instances,
                            std::uint64_t instancesOffset, std::uint32_t instanceCount,
                            BuildMode mode, BufferHandle scratch, std::uint64_t scratchOffset) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    Device::Impl& d = *s.device;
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
    vkCmdBuildAccelerationStructuresKHR(s.commandBuffer, 1, &info, &rangePointer);
}

void CommandList::writeCompactedSize(AccelerationStructureHandle blas) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const Device::Impl& d = *s.device;
    const AccelerationStructureRecord* record = d.accelerationStructures.get(blas);
    KAGAMI_ASSERT(record != nullptr && record->compactionQuery != 0,
                  "writeCompactedSize() needs a live AllowCompaction BLAS");
    vkCmdResetQueryPool(s.commandBuffer, d.compactionQueries, record->compactionQuery, 1);
    vkCmdWriteAccelerationStructuresPropertiesKHR(
        s.commandBuffer, 1, &record->structure,
        VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, d.compactionQueries,
        record->compactionQuery);
}

void CommandList::compactBlas(AccelerationStructureHandle source,
                              AccelerationStructureHandle compacted) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const Device::Impl& d = *s.device;
    const AccelerationStructureRecord* from = d.accelerationStructures.get(source);
    const AccelerationStructureRecord* to = d.accelerationStructures.get(compacted);
    KAGAMI_ASSERT(from != nullptr && to != nullptr, "compactBlas() needs two live structures");
    const VkCopyAccelerationStructureInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
        .src = from->structure,
        .dst = to->structure,
        .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR,
    };
    vkCmdCopyAccelerationStructureKHR(s.commandBuffer, &info);
}

} // namespace kagami::rhi
