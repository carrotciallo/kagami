// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <cstring>
#include <format>

namespace kagami::rhi {
namespace {

// Breadcrumb buffer layout: [frame slot][queue][pass][begin, end] as uint32 markers.
constexpr std::size_t kSlotsPerPass = 2;
constexpr std::size_t kMarkersPerQueue = std::size_t{kMaxPassesPerQueueFrame} * kSlotsPerPass;
constexpr std::size_t kMarkersPerFrame = kMarkersPerQueue * kQueueTypeCount;
constexpr std::size_t kMarkerCount = kMarkersPerFrame * kFramesInFlight;
constexpr std::uint32_t kMarkerWritten = 1;

std::size_t markerIndex(std::size_t frameSlot, QueueType queue, std::uint32_t pass, bool end) {
    return (frameSlot * kMarkersPerFrame) + (static_cast<std::size_t>(queue) * kMarkersPerQueue) +
           (std::size_t{pass} * kSlotsPerPass) + (end ? 1 : 0);
}

std::string_view addressTypeName(VkDeviceFaultAddressTypeKHR type) {
    switch (type) {
    case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_KHR:
        return "read-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_KHR:
        return "write-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_KHR:
        return "execute-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_KHR:
        return "instruction-pointer-unknown";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_KHR:
        return "instruction-pointer-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_KHR:
        return "instruction-pointer-fault";
    default:
        return "none";
    }
}

std::string describeAddress(const VkDeviceFaultAddressInfoKHR& address) {
    return std::format("{} address 0x{:x} (precision 0x{:x})", addressTypeName(address.addressType),
                       address.reportedAddress, address.addressPrecision);
}

} // namespace

Result<void> Device::Impl::createBreadcrumbs() {
    auto handle = createBufferInternal(BufferDesc{.size = kMarkerCount * sizeof(std::uint32_t),
                                                  .usage = BufferUsage::TransferDst,
                                                  .location = MemoryLocation::Readback,
                                                  .category = MemoryCategory::Staging,
                                                  .debugName = "breadcrumbs"},
                                       0, 16);
    if (!handle) {
        return std::unexpected(handle.error());
    }
    breadcrumbBuffer = *handle;
    breadcrumbs = reinterpret_cast<std::uint32_t*>(buffer(breadcrumbBuffer).mapped); // NOLINT
    std::memset(breadcrumbs, 0, kMarkerCount * sizeof(std::uint32_t));
    return {};
}

void Device::Impl::resetBreadcrumbs(std::uint32_t frameSlot) const {
    // The slot's previous submissions have completed (beginFrame waited for them).
    std::memset(breadcrumbs + (std::size_t{frameSlot} * kMarkersPerFrame), 0, // NOLINT
                kMarkersPerFrame * sizeof(std::uint32_t));
}

void Device::Impl::writeBreadcrumb(VkCommandBuffer commandBuffer, QueueType queue,
                                   std::uint32_t pass, bool end) const {
    const std::size_t index = markerIndex(frameIndex % kFramesInFlight, queue, pass, end);
    VkBuffer target = buffer(breadcrumbBuffer).buffer;
    const VkDeviceSize offset = index * sizeof(std::uint32_t);
    if (optional.bufferMarkers) {
        // Written once all prior commands reach the stage: begin markers at the top of the
        // pass, end markers after everything before them completed.
        vkCmdWriteBufferMarker2AMD(commandBuffer,
                                   end ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                                       : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                   target, offset, kMarkerWritten);
    } else {
        // Fallback without ordering guarantees: the marker shows the pass was reached.
        vkCmdFillBuffer(commandBuffer, target, offset, sizeof(std::uint32_t), kMarkerWritten);
    }
}

void Device::Impl::collectBreadcrumbs(DeviceLostReport& report) const {
    // Both frame slots, oldest frame first.
    std::array<std::size_t, kFramesInFlight> order{};
    for (std::size_t i = 0; i < kFramesInFlight; ++i) {
        order[i] = i;
    }
    std::ranges::sort(
        order, [this](std::size_t a, std::size_t b) { return frames[a].frame < frames[b].frame; });
    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        const auto queue = static_cast<QueueType>(q);
        std::optional<PassBreadcrumb> last;
        for (const std::size_t slot : order) {
            const FrameQueueState& state = frames[slot].queues[q];
            for (std::uint32_t pass = 0; pass < state.passesUsed; ++pass) {
                const bool began =
                    breadcrumbs[markerIndex(slot, queue, pass, false)] != 0;               // NOLINT
                const bool ended = breadcrumbs[markerIndex(slot, queue, pass, true)] != 0; // NOLINT
                PassBreadcrumb crumb{.queue = queue,
                                     .frame = state.passNames[pass].frame,
                                     .name = state.passNames[pass].text.data()};
                if (ended) {
                    last = std::move(crumb);
                } else if (began) {
                    report.inFlight.push_back(std::move(crumb));
                }
            }
        }
        if (last) {
            report.lastCompleted.push_back(std::move(*last));
        }
    }
}

namespace {

void appendKhrFaults(VkDevice device, DeviceLostReport& report) {
    std::uint32_t count = 0;
    if (vkGetDeviceFaultReportsKHR(device, 0, &count, nullptr) != VK_SUCCESS || count == 0) {
        return;
    }
    std::vector<VkDeviceFaultInfoKHR> faults(
        count, VkDeviceFaultInfoKHR{.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_KHR});
    // VK_INCOMPLETE still delivers `count` valid reports.
    if (const VkResult result = vkGetDeviceFaultReportsKHR(device, 0, &count, faults.data());
        result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return;
    }
    report.faultInfoAvailable = true;
    for (std::uint32_t i = 0; i < count; ++i) {
        const VkDeviceFaultInfoKHR& fault = faults[i];
        const std::string description = static_cast<const char*>(fault.description);
        report.faultDescription += (report.faultDescription.empty() ? "" : "; ") + description;
        report.faultDetails.push_back(describeAddress(fault.faultAddressInfo));
        report.faultDetails.push_back(
            std::format("instruction {}", describeAddress(fault.instructionAddressInfo)));
        report.faultDetails.push_back(
            std::format("vendor '{}' code 0x{:x} data 0x{:x}",
                        static_cast<const char*>(fault.vendorInfo.description),
                        fault.vendorInfo.vendorFaultCode, fault.vendorInfo.vendorFaultData));
    }
}

void appendExtFaults(VkDevice device, DeviceLostReport& report) {
    VkDeviceFaultCountsEXT counts{.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (vkGetDeviceFaultInfoEXT(device, &counts, nullptr) != VK_SUCCESS) {
        return;
    }
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info{.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT,
                              .pAddressInfos = addresses.data(),
                              .pVendorInfos = vendors.data()};
    const VkResult result = vkGetDeviceFaultInfoEXT(device, &counts, &info);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return;
    }
    report.faultInfoAvailable = true;
    report.faultDescription = static_cast<const char*>(info.description);
    for (const VkDeviceFaultAddressInfoEXT& address : addresses) {
        report.faultDetails.push_back(describeAddress(address));
    }
    for (const VkDeviceFaultVendorInfoEXT& vendor : vendors) {
        report.faultDetails.push_back(std::format("vendor '{}' code 0x{:x} data 0x{:x}",
                                                  static_cast<const char*>(vendor.description),
                                                  vendor.vendorFaultCode, vendor.vendorFaultData));
    }
}

} // namespace

void Device::Impl::collectFaultInfo(DeviceLostReport& report) const {
    if (khrDeviceFault) {
        appendKhrFaults(device, report);
    } else if (extDeviceFault) {
        appendExtFaults(device, report);
    }
}

void Device::Impl::enterDeviceLost(const InjectedFault* injected) {
    if (lostReport) {
        return;
    }
    auto report = std::make_unique<DeviceLostReport>();
    report->injected = injected != nullptr;
    collectBreadcrumbs(*report);
    if (injected != nullptr) {
        report->faultInfoAvailable = true;
        report->faultDescription = injected->description;
        report->faultDetails = injected->details;
    } else {
        collectFaultInfo(*report);
    }
    logError("rhi: device lost\n{}", report->format());
    lostReport = std::move(report);
}

std::string DeviceLostReport::format() const {
    std::string text = injected ? "device lost (injected)\n" : "device lost\n";
    for (const PassBreadcrumb& crumb : lastCompleted) {
        text += std::format("  last completed on {}: frame {} pass '{}'\n", toString(crumb.queue),
                            crumb.frame, crumb.name);
    }
    for (const PassBreadcrumb& crumb : inFlight) {
        text += std::format("  in flight on {}: frame {} pass '{}'\n", toString(crumb.queue),
                            crumb.frame, crumb.name);
    }
    if (faultInfoAvailable) {
        text += std::format("  fault: {}\n", faultDescription);
        for (const std::string& detail : faultDetails) {
            text += std::format("    {}\n", detail);
        }
    } else {
        text += "  fault: no device-fault information available\n";
    }
    return text;
}

std::size_t Device::validationMessageCount() const {
    if (!impl_->validation) {
        return 0;
    }
    const std::scoped_lock lock(impl_->validation->mutex);
    return impl_->validation->total;
}

std::vector<ValidationMessage> Device::takeValidationMessages() {
    if (!impl_->validation) {
        return {};
    }
    const std::scoped_lock lock(impl_->validation->mutex);
    return std::exchange(impl_->validation->messages, {});
}

const DeviceLostReport* Device::deviceLostReport() const noexcept {
    return impl_->lostReport.get();
}

void Device::injectDeviceLost(const InjectedFault& fault) {
    impl_->enterDeviceLost(&fault);
}

} // namespace kagami::rhi
