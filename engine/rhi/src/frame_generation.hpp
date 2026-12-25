// SPDX-License-Identifier: Apache-2.0
#pragma once

// The swapchain that presents generated frames (fsr_frame_generation.cpp, docs/rendering.md §7.10)
// as swapchain.cpp and frame_submission.cpp see it. Builds without the FSR SDK create none.

#include "device_impl.hpp"

namespace kagami::rhi {

/// Builds the chain that `info` describes with a FrameGenerator behind it: sets the record's
/// `swapchain`, `functions` and `generator`. On a failure it logs, changes nothing and returns
/// false. The surface must have no other chain.
[[nodiscard]] bool createGeneratedChain(Device::Impl& d, SwapchainRecord& record,
                                        const VkSwapchainCreateInfoKHR& info,
                                        DisplayEncoding encoding);
/// Destroys what createGeneratedChain() built. The device must be idle.
void destroyGeneratedChain(Device::Impl& d, SwapchainRecord& record);
/// Blocks until the library's threads have presented everything handed to them. Before every
/// vkDeviceWaitIdle(): they submit to queues of the device.
void waitForPresents(FrameGenerator& generator);
/// Presents through `generator`, which adds a generated frame if the frame was prepared for it.
[[nodiscard]] VkResult presentGenerated(SwapchainRecord& record, VkQueue queue,
                                        const VkPresentInfoKHR& info);
/// Sleeps until the next frame may start for all of them to reach the display.
void paceGeneration(const FrameGenerator& generator);

} // namespace kagami::rhi
