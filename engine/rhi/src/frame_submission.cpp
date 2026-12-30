// SPDX-License-Identifier: Apache-2.0
// Frame-slot command pools and timestamp queries, calibrated timestamps, frame boundaries,
// command-list allocation, queue submission and timeline waits.

#include "device_impl.hpp"
#include "frame_generation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/profile.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::rhi {

Result<void> Device::Impl::createFrameResources() {
    for (std::size_t slot = 0; slot < kFramesInFlight; ++slot) {
        for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
            FrameQueueState& state = frames[slot].queues[q];
            const VkCommandPoolCreateInfo poolInfo{
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                .queueFamilyIndex = queues[q].info.family,
            };
            if (const VkResult result =
                    vkCreateCommandPool(device, &poolInfo, nullptr, &state.pool);
                result != VK_SUCCESS) {
                return std::unexpected(vk::makeVkError(result, "vkCreateCommandPool"));
            }
            if (!queues[q].info.timed) {
                continue;
            }
            const VkQueryPoolCreateInfo queryInfo{
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                .queryCount = kMaxTimestampsPerQueueFrame,
            };
            if (const VkResult result =
                    vkCreateQueryPool(device, &queryInfo, nullptr, &state.queries);
                result != VK_SUCCESS) {
                return std::unexpected(vk::makeVkError(result, "vkCreateQueryPool"));
            }
            // Host reset (Charter §7.2): never vkCmdResetQueryPool, which a transfer queue
            // cannot execute.
            vkResetQueryPool(device, state.queries, 0, kMaxTimestampsPerQueueFrame);
        }
    }
    return {};
}

Result<void> Device::Impl::resolveTimestamps(FrameQueueState& state, QueueState& queue) {
    if (state.queries == VK_NULL_HANDLE) {
        return {};
    }
    // The slot's submissions have completed, so every submitted query is available. Queries
    // recorded into lists that were never submitted stay unavailable and resolve to 0; waiting
    // on them would block forever.
    queue.resolvedTimestamps.assign(state.queriesUsed, 0);
    if (state.queriesUsed > 0) {
        queue.queryScratch.assign(std::size_t{state.queriesUsed} * 2, 0);
        const VkResult result =
            vkGetQueryPoolResults(device, state.queries, 0, state.queriesUsed,
                                  queue.queryScratch.size() * sizeof(std::uint64_t),
                                  queue.queryScratch.data(), 2 * sizeof(std::uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (result != VK_SUCCESS && result != VK_NOT_READY) {
            return std::unexpected(fail(result, "vkGetQueryPoolResults"));
        }
        for (std::size_t i = 0; i < state.queriesUsed; ++i) {
            if (queue.queryScratch[(2 * i) + 1] != 0) {
                queue.resolvedTimestamps[i] = queue.queryScratch[2 * i];
            }
        }
    }
    vkResetQueryPool(device, state.queries, 0, kMaxTimestampsPerQueueFrame);
    state.queriesUsed = 0;
    return {};
}

Result<CalibratedTimestamp> Device::calibrateTimestamps() const {
    const Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (!d.optional.calibratedTimestamps) {
        return makeError(ErrorCode::Unsupported, "VK_KHR_calibrated_timestamps is unavailable");
    }
    const std::array<VkCalibratedTimestampInfoKHR, 2> infos{{
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
         .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR},
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
         .timeDomain = vk::kHostTimeDomain},
    }};
    std::array<std::uint64_t, 2> values{};
    std::uint64_t deviation = 0;
    if (const VkResult result =
            vkGetCalibratedTimestampsKHR(d.device, static_cast<std::uint32_t>(infos.size()),
                                         infos.data(), values.data(), &deviation);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkGetCalibratedTimestampsKHR"));
    }
    std::uint64_t host = values[1];
#ifdef _WIN32
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const auto ticksPerSecond = static_cast<std::uint64_t>(frequency.QuadPart);
    constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000;
    host = (host / ticksPerSecond) * kNanosecondsPerSecond +
           (host % ticksPerSecond) * kNanosecondsPerSecond / ticksPerSecond;
#endif
    return CalibratedTimestamp{.deviceTicks = values[0], .hostNanoseconds = host};
}

std::span<const std::uint64_t> Device::resolvedTimestamps(QueueType queue) const {
    return impl_->queues[static_cast<std::size_t>(queue)].resolvedTimestamps;
}

Result<void> Device::Impl::waitForFrame(const FrameState& frame) {
    std::array<VkSemaphore, kQueueTypeCount> semaphores{};
    std::array<std::uint64_t, kQueueTypeCount> values{};
    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        semaphores[q] = queues[q].timeline;
        values[q] = frame.fence[q];
    }
    return waitTimelines(semaphores, values, "vkWaitSemaphores(frame)");
}

Result<void> Device::waitForInput(bool drainGpu) {
    KAGAMI_PROFILE_ZONE("Device::waitForInput");
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    const std::uint64_t next = d.frameIndex + 1;
    if (auto waited = d.waitForFrame(d.frames[next % kFramesInFlight]); !waited) {
        return waited;
    }
    bool generates = false;
    d.swapchains.forEach([&](SwapchainHandle, const SwapchainRecord& record) {
        if (record.generator != nullptr) {
            paceGeneration(*record.generator);
            generates = true;
        }
    });
    // The driver cannot match its frames to the ones that the library presents.
    if (drainGpu && d.optional.antiLag && !generates && d.antiLagFrame != next) {
        d.updateAntiLag(VK_ANTI_LAG_STAGE_INPUT_AMD, next);
        d.antiLagFrame = next;
    } else if (!drainGpu && d.antiLagFrame != 0) {
        const VkAntiLagDataAMD off{.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD,
                                   .mode = VK_ANTI_LAG_MODE_OFF_AMD};
        vkAntiLagUpdateAMD(d.device, &off);
        d.antiLagFrame = 0;
    }
    return {};
}

void Device::Impl::updateAntiLag(VkAntiLagStageAMD stage, std::uint64_t frame) const {
    const VkAntiLagPresentationInfoAMD presentation{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD,
        .stage = stage,
        .frameIndex = frame,
    };
    const VkAntiLagDataAMD data{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD,
        .mode = VK_ANTI_LAG_MODE_ON_AMD,
        .pPresentationInfo = &presentation,
    };
    vkAntiLagUpdateAMD(device, &data);
}

Result<void> Device::beginFrame() {
    // A frame boundary on the profiler timeline (no-op without KAGAMI_ENABLE_TRACY).
    KAGAMI_PROFILE_FRAME();
    KAGAMI_PROFILE_ZONE("Device::beginFrame");
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    // Lists of the outgoing frame that were never submitted are abandoned: their command
    // buffers are reset with the pool when the slot is reused, and stale handles must not
    // record or submit into the next frame.
    for (FrameQueueState& state : d.currentFrame().queues) {
        for (detail::CommandListState& list : state.lists) {
            list.open = false;
        }
    }
    ++d.frameIndex;
    FrameState& frame = d.currentFrame();
    if (auto waited = d.waitForFrame(frame); !waited) {
        return waited;
    }
    d.refreshCompleted();
    d.collectRetired();
    d.reapPipelineJobs();

    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        FrameQueueState& state = frame.queues[q];
        QueueState& queue = d.queues[q];
        if (auto resolved = d.resolveTimestamps(state, queue); !resolved) {
            return resolved;
        }
        if (const VkResult result = vkResetCommandPool(d.device, state.pool, 0);
            result != VK_SUCCESS) {
            return std::unexpected(d.fail(result, "vkResetCommandPool"));
        }
        state.commandBuffersUsed = 0;
        for (detail::CommandListState& list : state.lists) {
            list.open = false;
        }
        state.passesUsed = 0;
    }
    d.resetBreadcrumbs(static_cast<std::uint32_t>(d.frameIndex % kFramesInFlight));
    frame.fence = {};
    frame.frame = d.frameIndex;
    d.frameOpen = true;
    return {};
}

Result<CommandList> Device::beginCommandList(QueueType queue) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    KAGAMI_ASSERT(d.frameOpen, "beginCommandList() requires beginFrame()");
    FrameQueueState& state = d.currentFrame().queues[static_cast<std::size_t>(queue)];
    if (state.commandBuffersUsed == state.commandBuffers.size()) {
        const VkCommandBufferAllocateInfo allocateInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = state.pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        if (const VkResult result =
                vkAllocateCommandBuffers(d.device, &allocateInfo, &commandBuffer);
            result != VK_SUCCESS) {
            return std::unexpected(d.fail(result, "vkAllocateCommandBuffers"));
        }
        state.commandBuffers.push_back(commandBuffer);
        state.lists.emplace_back();
    }
    const std::uint32_t index = state.commandBuffersUsed++;
    VkCommandBuffer commandBuffer = state.commandBuffers[index];
    const VkCommandBufferBeginInfo beginInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (const VkResult result = vkBeginCommandBuffer(commandBuffer, &beginInfo);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkBeginCommandBuffer"));
    }
    detail::CommandListState& list = state.lists[index];
    detail::CommandListScratch scratch = std::move(list.scratch); // keep its capacity
    list = detail::CommandListState{.device = &d,
                                    .queue = queue,
                                    .commandBuffer = commandBuffer,
                                    .frame = d.frameIndex,
                                    .open = true};
    list.scratch = std::move(scratch);
    return CommandList(&list, d.frameIndex);
}

Result<SyncPoint> Device::submit(const SubmitDesc& desc) {
    KAGAMI_PROFILE_ZONE("Device::submit");
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    KAGAMI_ASSERT(d.frameOpen, "submit() requires beginFrame()");
    const auto q = static_cast<std::size_t>(desc.queue);
    QueueState& queue = d.queues[q];

    std::vector<VkCommandBufferSubmitInfo>& commandBuffers = d.submitCommandBuffers;
    commandBuffers.clear();
    for (const CommandList& list : desc.commandLists) {
        detail::CommandListState* state = list.state_;
        KAGAMI_ASSERT(state != nullptr && state->open && state->frame == list.frame_ &&
                          state->frame == d.frameIndex,
                      "submitting a submitted command list or one from an earlier frame");
        KAGAMI_ASSERT(state->queue == desc.queue, "command list recorded for another queue");
        KAGAMI_ASSERT(!state->inRendering && !state->inPass,
                      "command list submitted inside rendering or a pass");
        if (const VkResult result = vkEndCommandBuffer(state->commandBuffer);
            result != VK_SUCCESS) {
            return std::unexpected(d.fail(result, "vkEndCommandBuffer"));
        }
        state->open = false;
        commandBuffers.push_back(VkCommandBufferSubmitInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = state->commandBuffer,
        });
    }

    std::vector<VkSemaphoreSubmitInfo>& waits = d.submitWaits;
    waits.clear();
    for (const SyncPoint& point : desc.waits) {
        waits.push_back(VkSemaphoreSubmitInfo{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = d.queues[static_cast<std::size_t>(point.queue)].timeline,
            .value = point.value,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        });
    }
    const std::uint64_t value = queue.submitted + 1;
    std::array<VkSemaphoreSubmitInfo, 2> signals{};
    std::uint32_t signalCount = 0;
    signals[signalCount++] = VkSemaphoreSubmitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = queue.timeline,
        .value = value,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    SwapchainRecord* swapchain = nullptr;
    if (desc.swapchain.isValid()) {
        swapchain = d.swapchains.get(desc.swapchain);
        KAGAMI_ASSERT(swapchain != nullptr, "submit() with a stale swapchain handle");
        KAGAMI_ASSERT(desc.queue == QueueType::Graphics, "presentation runs on the graphics queue");
        KAGAMI_ASSERT(swapchain->acquired && !swapchain->submitted,
                      "submit() names a swapchain without a freshly acquired image");
        waits.push_back(VkSemaphoreSubmitInfo{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = swapchain->acquireSemaphore,
            .stageMask = vk::toVk(desc.acquireWaitStage),
        });
        signals[signalCount++] = VkSemaphoreSubmitInfo{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = swapchain->presentReady[swapchain->acquiredIndex],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
    }

    const VkSubmitInfo2 submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = static_cast<std::uint32_t>(waits.size()),
        .pWaitSemaphoreInfos = waits.data(),
        .commandBufferInfoCount = static_cast<std::uint32_t>(commandBuffers.size()),
        .pCommandBufferInfos = commandBuffers.data(),
        .signalSemaphoreInfoCount = signalCount,
        .pSignalSemaphoreInfos = signals.data(),
    };
    if (const VkResult result = vkQueueSubmit2(queue.queue, 1, &submitInfo, VK_NULL_HANDLE);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkQueueSubmit2"));
    }
    queue.submitted = value;
    d.currentFrame().fence[q] = value;
    if (swapchain != nullptr) {
        swapchain->submitted = true;
    }
    return SyncPoint{.queue = desc.queue, .value = value};
}

Result<void> Device::Impl::waitTimelines(std::span<const VkSemaphore> semaphores,
                                         std::span<const std::uint64_t> values,
                                         std::string_view what) {
    KAGAMI_ASSERT(semaphores.size() == values.size(), "one wait value per timeline");
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = static_cast<std::uint32_t>(semaphores.size()),
        .pSemaphores = semaphores.data(),
        .pValues = values.data(),
    };
    const VkResult result = vkWaitSemaphores(device, &waitInfo, desc.hangTimeoutNs);
    if (result == VK_TIMEOUT) {
        // Some drivers leave a hung submission pending without ever returning
        // VK_ERROR_DEVICE_LOST (#155); report it through the same path.
        enterDeviceLost(DeviceLostCause::HangTimeout, nullptr);
        return makeError(ErrorCode::DeviceLost,
                         "GPU hang suspected: a wait exceeded the hang timeout");
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(fail(result, what));
    }
    return {};
}

Result<void> Device::wait(SyncPoint point, std::optional<std::uint64_t> timeoutNs) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    QueueState& queue = d.queues[static_cast<std::size_t>(point.queue)];
    if (!timeoutNs) {
        if (auto waited = d.waitTimelines(std::span(&queue.timeline, 1), std::span(&point.value, 1),
                                          "vkWaitSemaphores");
            !waited) {
            return waited;
        }
        queue.completed = std::max(queue.completed, point.value);
        return {};
    }
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &queue.timeline,
        .pValues = &point.value,
    };
    const VkResult result = vkWaitSemaphores(d.device, &waitInfo, *timeoutNs);
    if (result == VK_TIMEOUT) {
        return makeError(ErrorCode::Timeout, "timeline wait timed out");
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkWaitSemaphores"));
    }
    queue.completed = std::max(queue.completed, point.value);
    return {};
}

Result<void> Device::waitIdle() {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    // vkDeviceWaitIdle has no timeout: drain the timelines with the hang bound first, so only
    // presentation work is left for it.
    std::array<VkSemaphore, kQueueTypeCount> semaphores{};
    std::array<std::uint64_t, kQueueTypeCount> values{};
    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        semaphores[q] = d.queues[q].timeline;
        values[q] = d.queues[q].submitted;
    }
    if (auto waited = d.waitTimelines(semaphores, values, "vkWaitSemaphores(idle)"); !waited) {
        return waited;
    }
    if (const VkResult result = d.waitDevice(); result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkDeviceWaitIdle"));
    }
    d.refreshCompleted();
    d.collectRetired();
    return {};
}

} // namespace kagami::rhi
