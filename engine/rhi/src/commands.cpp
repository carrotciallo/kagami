// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <cstring>
#include <vector>

namespace kagami::rhi {
namespace {

struct OwnershipHalf {
    bool skip = false;    ///< Same family: the release half is dropped.
    bool release = false; ///< This list releases ownership.
    bool acquire = false; ///< This list acquires ownership.
    std::uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED;
    std::uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED;
};

/// Resolves the queue-ownership semantics documented on BufferBarrier / TextureBarrier.
OwnershipHalf resolveOwnership(const Device::Impl& d, QueueType recording, QueueType srcQueue,
                               QueueType dstQueue) {
    OwnershipHalf half;
    if (srcQueue == dstQueue) {
        return half;
    }
    KAGAMI_ASSERT(recording == srcQueue || recording == dstQueue,
                  "an ownership-transfer barrier must be recorded on its source or destination");
    const std::uint32_t srcFamily = d.queues[static_cast<std::size_t>(srcQueue)].info.family;
    const std::uint32_t dstFamily = d.queues[static_cast<std::size_t>(dstQueue)].info.family;
    if (srcFamily == dstFamily) {
        // Same family: the semaphore between the submissions orders memory; only the acquire
        // side keeps a barrier (for layout transitions and the destination scope).
        half.skip = recording == srcQueue;
        half.acquire = recording == dstQueue;
        return half;
    }
    half.release = recording == srcQueue;
    half.acquire = recording == dstQueue;
    half.srcFamily = srcFamily;
    half.dstFamily = dstFamily;
    return half;
}

struct Scopes {
    VkPipelineStageFlags2 srcStages;
    VkAccessFlags2 srcAccess;
    VkPipelineStageFlags2 dstStages;
    VkAccessFlags2 dstAccess;
};

Scopes scopesFor(const OwnershipHalf& half, StageAccess src, StageAccess dst) {
    Scopes scopes{vk::toVk(src.stages), vk::toVk(src.access), vk::toVk(dst.stages),
                  vk::toVk(dst.access)};
    if (half.release) {
        // Release: the destination scope is ignored by the implementation.
        scopes.dstStages = VK_PIPELINE_STAGE_2_NONE;
        scopes.dstAccess = VK_ACCESS_2_NONE;
    } else if (half.acquire) {
        // Acquire: the source scope is covered by the semaphore wait.
        scopes.srcStages = half.srcFamily == VK_QUEUE_FAMILY_IGNORED
                               ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                               : VK_PIPELINE_STAGE_2_NONE;
        scopes.srcAccess = VK_ACCESS_2_NONE;
    }
    return scopes;
}

} // namespace

QueueType CommandList::queue() const noexcept {
    KAGAMI_ASSERT(state_ != nullptr, "queue() on an empty CommandList");
    return state_->queue;
}

void CommandList::barrier(std::span<const GlobalBarrier> global,
                          std::span<const BufferBarrier> buffers,
                          std::span<const TextureBarrier> textures) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "barriers are not allowed inside dynamic rendering");
    const Device::Impl& d = *s.device;

    std::vector<VkMemoryBarrier2>& memoryBarriers = s.scratch.memoryBarriers;
    memoryBarriers.clear();
    for (const GlobalBarrier& barrier : global) {
        memoryBarriers.push_back(VkMemoryBarrier2{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                                  .srcStageMask = vk::toVk(barrier.src.stages),
                                                  .srcAccessMask = vk::toVk(barrier.src.access),
                                                  .dstStageMask = vk::toVk(barrier.dst.stages),
                                                  .dstAccessMask = vk::toVk(barrier.dst.access)});
    }

    std::vector<VkBufferMemoryBarrier2>& bufferBarriers = s.scratch.bufferBarriers;
    bufferBarriers.clear();
    for (const BufferBarrier& barrier : buffers) {
        const OwnershipHalf half = resolveOwnership(d, s.queue, barrier.srcQueue, barrier.dstQueue);
        if (half.skip) {
            continue;
        }
        const Scopes scopes = scopesFor(half, barrier.src, barrier.dst);
        bufferBarriers.push_back(VkBufferMemoryBarrier2{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = scopes.srcStages,
            .srcAccessMask = scopes.srcAccess,
            .dstStageMask = scopes.dstStages,
            .dstAccessMask = scopes.dstAccess,
            .srcQueueFamilyIndex = half.srcFamily,
            .dstQueueFamilyIndex = half.dstFamily,
            .buffer = d.buffer(barrier.buffer).buffer,
            .offset = barrier.offset,
            .size = barrier.size == kWholeSize ? VK_WHOLE_SIZE : barrier.size,
        });
    }

    std::vector<VkImageMemoryBarrier2>& imageBarriers = s.scratch.imageBarriers;
    imageBarriers.clear();
    const auto layoutOf = [](const TextureRecord& texture, TextureLayout layout) {
        return layout == TextureLayout::Present ? texture.presentLayout : vk::toVk(layout);
    };
    for (const TextureBarrier& barrier : textures) {
        const OwnershipHalf half = resolveOwnership(d, s.queue, barrier.srcQueue, barrier.dstQueue);
        if (half.skip) {
            continue;
        }
        const Scopes scopes = scopesFor(half, barrier.src, barrier.dst);
        const TextureRecord& texture = d.texture(barrier.texture);
        const std::uint32_t mipCount =
            barrier.mipCount == kAllMips ? texture.mipLevels - barrier.baseMip : barrier.mipCount;
        imageBarriers.push_back(VkImageMemoryBarrier2{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = scopes.srcStages,
            .srcAccessMask = scopes.srcAccess,
            .dstStageMask = scopes.dstStages,
            .dstAccessMask = scopes.dstAccess,
            .oldLayout = layoutOf(texture, barrier.oldLayout),
            .newLayout = layoutOf(texture, barrier.newLayout),
            .srcQueueFamilyIndex = half.srcFamily,
            .dstQueueFamilyIndex = half.dstFamily,
            .image = texture.image,
            .subresourceRange = {isDepthFormat(texture.format)
                                     ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
                                     : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT},
                                 barrier.baseMip, mipCount, 0, 1},
        });
    }

    if (memoryBarriers.empty() && bufferBarriers.empty() && imageBarriers.empty()) {
        return;
    }
    const VkDependencyInfo dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = static_cast<std::uint32_t>(memoryBarriers.size()),
        .pMemoryBarriers = memoryBarriers.data(),
        .bufferMemoryBarrierCount = static_cast<std::uint32_t>(bufferBarriers.size()),
        .pBufferMemoryBarriers = bufferBarriers.data(),
        .imageMemoryBarrierCount = static_cast<std::uint32_t>(imageBarriers.size()),
        .pImageMemoryBarriers = imageBarriers.data(),
    };
    vkCmdPipelineBarrier2(s.commandBuffer, &dependency);
}

void CommandList::copyBuffer(BufferHandle src, std::uint64_t srcOffset, BufferHandle dst,
                             std::uint64_t dstOffset, std::uint64_t size) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const VkBufferCopy region{.srcOffset = srcOffset, .dstOffset = dstOffset, .size = size};
    vkCmdCopyBuffer(s.commandBuffer, s.device->buffer(src).buffer, s.device->buffer(dst).buffer, 1,
                    &region);
}

namespace {

VkBufferImageCopy textureRegion(const TextureRecord& texture, std::uint64_t bufferOffset,
                                std::uint32_t mip) {
    return VkBufferImageCopy{
        .bufferOffset = bufferOffset,
        .imageSubresource = {isDepthFormat(texture.format)
                                 ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
                                 : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT},
                             mip, 0, 1},
        .imageExtent = {std::max(texture.width >> mip, 1U), std::max(texture.height >> mip, 1U),
                        std::max(texture.depth >> mip, 1U)},
    };
}

} // namespace

void CommandList::copyBufferToTexture(BufferHandle src, std::uint64_t srcOffset, TextureHandle dst,
                                      std::uint32_t mip) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const TextureRecord& texture = s.device->texture(dst);
    const VkBufferImageCopy region = textureRegion(texture, srcOffset, mip);
    vkCmdCopyBufferToImage(s.commandBuffer, s.device->buffer(src).buffer, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

void CommandList::copyBufferToTextureRegion(BufferHandle src, std::uint64_t srcOffset,
                                            TextureHandle dst, std::uint32_t mip, std::uint32_t x,
                                            std::uint32_t y, std::uint32_t width,
                                            std::uint32_t height) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const TextureRecord& texture = s.device->texture(dst);
    VkBufferImageCopy region = textureRegion(texture, srcOffset, mip);
    KAGAMI_ASSERT(x + width <= region.imageExtent.width && y + height <= region.imageExtent.height,
                  "copy region outside the mip level");
    region.imageOffset = {static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), 0};
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(s.commandBuffer, s.device->buffer(src).buffer, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

void CommandList::copyTextureToBuffer(TextureHandle src, std::uint32_t mip, BufferHandle dst,
                                      std::uint64_t dstOffset) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const TextureRecord& texture = s.device->texture(src);
    const VkBufferImageCopy region = textureRegion(texture, dstOffset, mip);
    vkCmdCopyImageToBuffer(s.commandBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s.device->buffer(dst).buffer, 1, &region);
}

void CommandList::copyTexture(TextureHandle src, std::uint32_t srcMip, TextureHandle dst,
                              std::uint32_t dstMip) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const TextureRecord& from = s.device->texture(src);
    const TextureRecord& to = s.device->texture(dst);
    const VkBufferImageCopy source = textureRegion(from, 0, srcMip);
    const VkBufferImageCopy target = textureRegion(to, 0, dstMip);
    KAGAMI_ASSERT(from.format == to.format, "copyTexture() between different formats");
    KAGAMI_ASSERT(source.imageExtent.width == target.imageExtent.width &&
                      source.imageExtent.height == target.imageExtent.height,
                  "copyTexture() between mips of different extents");
    const VkImageCopy region{.srcSubresource = source.imageSubresource,
                             .dstSubresource = target.imageSubresource,
                             .extent = source.imageExtent};
    vkCmdCopyImage(s.commandBuffer, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

void CommandList::fillBuffer(BufferHandle buffer, std::uint64_t offset, std::uint64_t size,
                             std::uint32_t value) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    vkCmdFillBuffer(s.commandBuffer, s.device->buffer(buffer).buffer, offset,
                    size == kWholeSize ? VK_WHOLE_SIZE : size, value);
}

void CommandList::beginRendering(const RenderingDesc& desc) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "beginRendering() while already rendering");
    KAGAMI_ASSERT(desc.colors.size() <= kMaxColorAttachments, "too many color attachments");
    const Device::Impl& d = *s.device;

    std::uint32_t width = desc.width;
    std::uint32_t height = desc.height;
    std::array<VkRenderingAttachmentInfo, kMaxColorAttachments> colors{};
    for (std::size_t i = 0; i < desc.colors.size(); ++i) {
        const ColorAttachment& color = desc.colors[i];
        const TextureRecord& texture = d.texture(color.texture);
        width = width == 0 ? texture.width : width;
        height = height == 0 ? texture.height : height;
        VkClearValue clear{};
        std::memcpy(&clear.color.float32[0], color.clearColor.data(), sizeof(float) * 4);
        colors[i] = VkRenderingAttachmentInfo{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = texture.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = vk::toVk(color.load),
            .storeOp = vk::toVk(color.store),
            .clearValue = clear,
        };
    }
    VkRenderingAttachmentInfo depth{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (desc.depth != nullptr) {
        const TextureRecord& texture = d.texture(desc.depth->texture);
        width = width == 0 ? texture.width : width;
        height = height == 0 ? texture.height : height;
        depth.imageView = texture.view;
        const bool readOnly = desc.depth->readOnly;
        KAGAMI_ASSERT(!readOnly || desc.depth->load != LoadOp::Clear,
                      "a read-only depth attachment cannot be cleared");
        depth.imageLayout = readOnly ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL
                                     : VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = vk::toVk(desc.depth->load);
        depth.storeOp = readOnly ? VK_ATTACHMENT_STORE_OP_NONE : vk::toVk(desc.depth->store);
        depth.clearValue.depthStencil.depth = 0.0F;
    }
    KAGAMI_ASSERT(width > 0 && height > 0, "rendering needs an attachment or an explicit size");

    const auto area = desc.area.value_or(RenderingArea{0, 0, width, height});
    KAGAMI_ASSERT(area.width > 0 && area.height > 0 && area.width <= width &&
                      area.height <= height && area.x <= width - area.width &&
                      area.y <= height - area.height,
                  "render area outside the viewport");
    const VkRect2D scissor{{static_cast<std::int32_t>(area.x), static_cast<std::int32_t>(area.y)},
                           {area.width, area.height}};
    const VkRenderingInfo info{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = scissor,
        .layerCount = 1,
        .colorAttachmentCount = static_cast<std::uint32_t>(desc.colors.size()),
        .pColorAttachments = colors.data(),
        .pDepthAttachment = desc.depth != nullptr ? &depth : nullptr,
    };
    vkCmdBeginRendering(s.commandBuffer, &info);
    // Standard Vulkan viewport: NDC +Y points down. The projection matrix folds in the flip
    // from the right-handed, +Y-up view space (Charter §4, makeInfiniteReverseZPerspective).
    const VkViewport viewport{
        .x = 0.0F,
        .y = 0.0F,
        .width = static_cast<float>(width),
        .height = static_cast<float>(height),
        .minDepth = 0.0F,
        .maxDepth = 1.0F,
    };
    vkCmdSetViewport(s.commandBuffer, 0, 1, &viewport);
    vkCmdSetScissor(s.commandBuffer, 0, 1, &scissor);
    s.inRendering = true;
}

void CommandList::endRendering() {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(s.inRendering, "endRendering() without beginRendering()");
    vkCmdEndRendering(s.commandBuffer);
    s.inRendering = false;
}

void CommandList::bindPipeline(PipelineHandle pipeline) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    const Device::Impl& d = *s.device;
    const PipelineRecord* record = d.pipelines.get(pipeline);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid PipelineHandle");
    KAGAMI_ASSERT(record->status.load(std::memory_order_acquire) == PipelineStatus::Ready,
                  "binding a pipeline that is not Ready (check pipelineStatus() first)");
    vkCmdBindPipeline(s.commandBuffer, record->bindPoint,
                      record->pipeline.load(std::memory_order_acquire));
    const std::size_t slot = record->bindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : 1;
    if (!s.globalSetBound[slot]) {
        vkCmdBindDescriptorSets(s.commandBuffer, record->bindPoint, d.pipelineLayout,
                                gpu::kBindlessSet, 1, &d.bindlessSet, 0, nullptr);
        s.globalSetBound[slot] = true;
    }
}

void CommandList::pushConstants(std::span<const std::byte> data) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(data.size() <= gpu::kPushConstantSize, "push constants exceed the block size");
    KAGAMI_ASSERT(data.size() % 4 == 0, "push-constant size must be a multiple of 4");
    vkCmdPushConstants(s.commandBuffer, s.device->pipelineLayout, VK_SHADER_STAGE_ALL, 0,
                       static_cast<std::uint32_t>(data.size()), data.data());
}

void CommandList::setCullMode(CullMode mode) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    vkCmdSetCullMode(s.commandBuffer, vk::toVk(mode));
}

void CommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "dispatch() inside dynamic rendering");
    vkCmdDispatch(s.commandBuffer, x, y, z);
}

void CommandList::drawMeshTasks(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(s.inRendering, "drawMeshTasks() outside dynamic rendering");
    KAGAMI_ASSERT(x <= kMaxMeshTaskGroupsX, "drawMeshTasks() X above kMaxMeshTaskGroupsX");
    vkCmdDrawMeshTasksEXT(s.commandBuffer, x, y, z);
}

void CommandList::dispatchIndirect(BufferHandle args, std::uint64_t offset) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "dispatchIndirect() inside dynamic rendering");
    vkCmdDispatchIndirect(s.commandBuffer, s.device->buffer(args).buffer, offset);
}

void CommandList::drawMeshTasksIndirectCount(BufferHandle args, std::uint64_t offset,
                                             BufferHandle count, std::uint64_t countOffset,
                                             std::uint32_t maxDraws) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(s.inRendering, "drawMeshTasksIndirectCount() outside dynamic rendering");
    vkCmdDrawMeshTasksIndirectCountEXT(s.commandBuffer, s.device->buffer(args).buffer, offset,
                                       s.device->buffer(count).buffer, countOffset, maxDraws,
                                       sizeof(VkDrawMeshTasksIndirectCommandEXT));
}

void CommandList::beginPass(std::string_view name) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inPass, "passes do not nest");
    KAGAMI_ASSERT(!s.inRendering, "beginPass() inside dynamic rendering");
    Device::Impl& d = *s.device;
    s.inPass = true;
    if (d.breadcrumbs.empty() && !d.debugUtils) {
        return;
    }
    FrameQueueState& queue = d.currentFrame().queues[static_cast<std::size_t>(s.queue)];
    s.passIndex = queue.passesUsed;
    std::array<char, kMaxPassNameLength + 1> text{};
    const std::size_t length = std::min(name.size(), kMaxPassNameLength);
    std::memcpy(text.data(), name.data(), length);
    // Passes beyond the breadcrumb capacity still get debug labels, but no breadcrumbs.
    if (!d.breadcrumbs.empty() && queue.passesUsed < kMaxPassesPerQueueFrame) {
        PassName& entry = queue.passNames[queue.passesUsed];
        entry.text = text;
        entry.frame = d.frameIndex;
        ++queue.passesUsed;
        d.writeBreadcrumb(s.commandBuffer, s.queue, s.passIndex, false);
    }
    if (d.debugUtils) {
        const VkDebugUtilsLabelEXT label{.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
                                         .pLabelName = text.data()};
        vkCmdBeginDebugUtilsLabelEXT(s.commandBuffer, &label);
    }
}

void CommandList::endPass() {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(s.inPass, "endPass() without beginPass()");
    KAGAMI_ASSERT(!s.inRendering, "endPass() inside dynamic rendering");
    const Device::Impl& d = *s.device;
    if (d.debugUtils) {
        vkCmdEndDebugUtilsLabelEXT(s.commandBuffer);
    }
    if (!d.breadcrumbs.empty() && s.passIndex < kMaxPassesPerQueueFrame) {
        d.writeBreadcrumb(s.commandBuffer, s.queue, s.passIndex, true);
    }
    s.inPass = false;
}

std::optional<std::uint32_t> CommandList::writeTimestamp(PipelineStage stage) {
    const detail::CommandListState& s = detail::openCommandList(state_, frame_);
    Device::Impl& d = *s.device;
    FrameQueueState& queue = d.currentFrame().queues[static_cast<std::size_t>(s.queue)];
    if (queue.queries == VK_NULL_HANDLE || queue.queriesUsed >= kMaxTimestampsPerQueueFrame) {
        return std::nullopt;
    }
    const std::uint32_t index = queue.queriesUsed++;
    vkCmdWriteTimestamp2(s.commandBuffer, vk::toVk(stage), queue.queries, index);
    return index;
}

} // namespace kagami::rhi
