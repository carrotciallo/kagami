// SPDX-License-Identifier: Apache-2.0
// AMD FSR frame generation (docs/rendering.md §7.10). The library's swapchain takes the rendered
// frames without their UI. present() generates a frame in between, and composes the UI over both,
// on the graphics queue and the calling thread; the library's own threads only time and present
// the images, on two queues that the engine does not use.

// Before windows.h, whose macros break its field names; include sorting would swap them.
// clang-format off
#include <kagami/shader_lib/passes.hpp>
#include "frame_generation.hpp"
// clang-format on

#ifdef KAGAMI_HAS_FSR4
#include "fsr.hpp"

#include <kagami/core/log.hpp>

#include <ffx_framegeneration.h>
#include <vk/ffx_api_framegeneration_vk.h>

#include <chrono>
#include <limits>
#include <thread>

namespace kagami::rhi {

struct Device::Impl::FsrGenerationState {
    std::optional<FsrLibrary> library;
    VkDeviceContext device{}; ///< The library keeps pointers to it.
};

struct FrameGenerator {
    using Clock = std::chrono::steady_clock;
    /// An image of the library that the composition reads or writes, with a storage slot.
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        std::uint32_t slot = 0;
    };
    struct Capture {
        VkBuffer generated = VK_NULL_HANDLE;
        VkBuffer rendered = VK_NULL_HANDLE;
    };

    Device::Impl* device = nullptr;
    FsrLibrary library;
    ffxContext chain = nullptr;
    ffxContext generation = nullptr;
    ffxQueryDescSwapchainReplacementFunctionsVK functions{};
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    DisplayEncoding encoding = DisplayEncoding::Sdr;
    std::array<float, 2> luminance{0.0F, 1000.0F}; ///< Of the HDR metadata, cd/m^2.
    std::vector<Image> images;
    std::uint64_t frame = 1;         ///< The library's number of the next present().
    std::uint64_t preparedFrame = 0; ///< The last one that prepareFrameGeneration() recorded.
    bool reset = true;
    Clock::time_point preparedAt;
    Clock::duration minimumPeriod{};       ///< Two refreshes of the monitor; zero if unknown.
    std::optional<PresentOverlay> overlay; ///< Of the next present().
    Capture capture;
};

namespace {

using Impl = Device::Impl;

[[nodiscard]] VkImageLayout layoutOf(std::uint32_t state) {
    switch (state) {
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS:
        return VK_IMAGE_LAYOUT_GENERAL;
    case FFX_API_RESOURCE_STATE_COPY_SRC:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case FFX_API_RESOURCE_STATE_COPY_DEST:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case FFX_API_RESOURCE_STATE_PRESENT:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    default: // The library's enumeration, of which the rest are kinds of shader reads.
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

[[nodiscard]] std::uint32_t encodingConstant(DisplayEncoding encoding) {
    switch (encoding) {
    case DisplayEncoding::Sdr:
        return gpu::kEncodingSrgb;
    case DisplayEncoding::Hdr10:
        return gpu::kEncodingPq;
    case DisplayEncoding::Scrgb:
        return gpu::kEncodingScrgb;
    }
    return gpu::kEncodingSrgb;
}

[[nodiscard]] std::uint32_t transferFunction(DisplayEncoding encoding) {
    switch (encoding) {
    case DisplayEncoding::Sdr:
        return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    case DisplayEncoding::Hdr10:
        return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;
    case DisplayEncoding::Scrgb:
        return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
    }
    return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
}

[[nodiscard]] VkImage imageOf(const FfxApiResource& resource) {
    return static_cast<VkImage>(resource.resource); // A pointer on every 64-bit target.
}

/// The slot of an image of the library in gStorageTextures; 0 on a failure.
[[nodiscard]] std::uint32_t storageSlot(FrameGenerator& g, VkImage image) {
    const auto known = std::ranges::find(g.images, image, &FrameGenerator::Image::image);
    if (known != g.images.end()) {
        return known->slot;
    }
    Impl& d = *g.device;
    const VkImageViewCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = g.format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(d.device, &info, nullptr, &view) != VK_SUCCESS) {
        return 0;
    }
    const auto slot = d.storageSlots.allocate();
    if (!slot) {
        vkDestroyImageView(d.device, view, nullptr);
        return 0;
    }
    d.writeTextureDescriptors({.image = image, .view = view, .storageSlot = *slot});
    g.images.push_back({.image = image, .view = view, .slot = *slot});
    return *slot;
}

void barrier(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout from, VkImageLayout to) {
    const VkImageMemoryBarrier2 transition{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .imageMemoryBarrierCount = 1,
                                      .pImageMemoryBarriers = &transition};
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

/// Copies `image`, in the general layout, for Device::captureGeneration().
void copyToHost(const FrameGenerator& g, VkCommandBuffer commandBuffer, VkImage image,
                VkBuffer buffer) {
    const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {g.extent.width, g.extent.height, 1}};
    barrier(commandBuffer, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImageToBuffer(commandBuffer, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
    const VkMemoryBarrier2 toHost{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                  .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                  .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                  .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .memoryBarrierCount = 1,
                                      .pMemoryBarriers = &toHost};
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

/// The library's present callback: the UI over a generated or rendered frame.
ffxReturnCode_t compose(ffxCallbackDescFrameGenerationPresent* desc, void* user) {
    auto& g = *static_cast<FrameGenerator*>(user);
    const Impl& d = *g.device;
    auto* const commandBuffer = static_cast<VkCommandBuffer>(desc->commandList);
    VkImage source = imageOf(desc->currentBackBuffer);
    VkImage target = imageOf(desc->outputSwapChainBuffer);
    const gpu::EncodeParams params{
        .extent = {g.extent.width, g.extent.height},
        .sceneOrigin = {},
        .sceneExtent = {g.extent.width, g.extent.height},
        .hudless = storageSlot(g, source),
        .target = storageSlot(g, target),
        .encoding = encodingConstant(g.encoding),
        .testPattern = 0,
        .ui = g.overlay->ui.isValid() ? d.texture(g.overlay->ui).storageSlot : 0,
        .paperWhiteNits = g.overlay->paperWhiteNits,
    };
    if (params.hudless == 0 || params.target == 0) {
        return FFX_API_RETURN_ERROR_MEMORY;
    }
    const VkImageLayout sourceLayout = layoutOf(desc->currentBackBuffer.state);
    barrier(commandBuffer, source, sourceLayout, VK_IMAGE_LAYOUT_GENERAL);
    barrier(commandBuffer, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                      d.pipelines.get(g.overlay->compose)->pipeline.load());
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipelineLayout, 0, 1,
                            &d.bindlessSet, 0, nullptr);
    vkCmdPushConstants(commandBuffer, d.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(params),
                       &params);
    vkCmdDispatch(commandBuffer, (g.extent.width + 7) / 8, (g.extent.height + 7) / 8, 1);
    if (VkBuffer copy = desc->isGeneratedFrame ? g.capture.generated : g.capture.rendered;
        copy != VK_NULL_HANDLE) {
        copyToHost(g, commandBuffer, target, copy);
    }
    barrier(commandBuffer, source, VK_IMAGE_LAYOUT_GENERAL, sourceLayout);
    barrier(commandBuffer, target, VK_IMAGE_LAYOUT_GENERAL,
            layoutOf(desc->outputSwapChainBuffer.state));
    return FFX_API_RETURN_OK;
}

/// The library's generation callback.
ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* desc, void* user) {
    auto& g = *static_cast<FrameGenerator*>(user);
    desc->reset = g.reset;
    desc->backbufferTransferFunction = transferFunction(g.encoding);
    std::ranges::copy(g.luminance, desc->minMaxLuminance);
    return g.library.dispatch(&g.generation, &desc->header);
}

/// Both callbacks stay set for frames without a generated one: those need their UI too.
[[nodiscard]] bool configure(FrameGenerator& g, bool enabled) {
    ffxConfigureDescFrameGeneration desc{};
    desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    desc.swapChain = g.swapchain;
    desc.presentCallback = compose;
    desc.presentCallbackUserContext = &g;
    desc.frameGenerationCallback = generate;
    desc.frameGenerationCallbackUserContext = &g;
    desc.frameGenerationEnabled = enabled;
    desc.generationRect = {.left = 0,
                           .top = 0,
                           .width = static_cast<std::int32_t>(g.extent.width),
                           .height = static_cast<std::int32_t>(g.extent.height)};
    desc.frameID = g.frame;
    const auto code = g.library.configure(&g.generation, &desc.header);
    if (code != FFX_API_RETURN_OK) {
        logWarn("rhi: configuring FSR frame generation failed with {}", code);
    }
    return code == FFX_API_RETURN_OK;
}

[[nodiscard]] FrameGenerator::Clock::duration twoRefreshes(const platform::NativeWindowHandle& w) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    // 0 and 1 stand for an unknown default.
    if (GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(w.surface), MONITOR_DEFAULTTONEAREST),
                        &monitor) == FALSE ||
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) == FALSE ||
        mode.dmDisplayFrequency <= 1) {
        return {};
    }
    return std::chrono::nanoseconds(2'000'000'000 / mode.dmDisplayFrequency);
}

[[nodiscard]] ffxReturnCode_t createChainContext(FrameGenerator& g,
                                                 const VkSwapchainCreateInfoKHR& info) {
    const Impl& d = *g.device;
    const auto queue = [&](const detail::QueueAssignment& assignment) {
        VkQueueInfoFFXAPI result{};
        vkGetDeviceQueue(d.device, assignment.family, assignment.index, &result.queue);
        result.familyIndex = assignment.family;
        return result;
    };
    ffxCreateContextDescFrameGenerationSwapChainVersionVK version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
    version.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
    // Calls compose() in present(), on its thread, and needs no copy of the UI.
    ffxCreateContextDescFrameGenerationSwapChainModeVK mode{};
    mode.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_MODE_VK,
                   .pNext = &version.header};
    mode.composeOnPresentQueue = false;
    ffxCreateContextDescFrameGenerationSwapChainVK create{};
    create.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK,
                     .pNext = &mode.header};
    create.physicalDevice = d.physicalDevice;
    create.device = d.device;
    create.swapchain = &g.swapchain;
    create.createInfo = info;
    create.gameQueue = queue(d.queueMapping[static_cast<std::size_t>(QueueType::Graphics)]);
    // Unused without allowAsyncWorkloads.
    create.asyncComputeQueue =
        queue(d.queueMapping[static_cast<std::size_t>(QueueType::AsyncCompute)]);
    create.presentQueue = queue(d.presentQueues->present);
    create.imageAcquireQueue = queue(d.presentQueues->acquire);
    if (const auto code = g.library.createContext(&g.chain, &create.header, nullptr);
        code != FFX_API_RETURN_OK) {
        g.chain = nullptr;
        return code;
    }
    g.functions.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
    return g.library.query(&g.chain, &g.functions.header);
}

[[nodiscard]] ffxReturnCode_t createGenerationContext(FrameGenerator& g) {
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext = g.device->fsrGeneration->device;
    ffxCreateContextDescFrameGenerationVersion version{};
    version.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION,
                      .pNext = &backend.header};
    version.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateContextDescFrameGeneration create{};
    create.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION,
                     .pNext = &version.header};
    create.flags =
        FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (g.encoding != DisplayEncoding::Sdr) {
        create.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    }
    create.displaySize = {g.extent.width, g.extent.height};
    create.maxRenderSize = create.displaySize;
    create.backBufferFormat = ffxApiGetSurfaceFormatVK(g.format);
    const auto code = g.library.createContext(&g.generation, &create.header, nullptr);
    if (code != FFX_API_RETURN_OK) {
        g.generation = nullptr;
    }
    return code;
}

void destroyContexts(FrameGenerator& g) {
    if (g.generation != nullptr) {
        ffxConfigureDescFrameGeneration detach{};
        detach.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        detach.swapChain = g.swapchain;
        detach.frameID = g.frame;
        g.library.configure(&g.generation, &detach.header);
        g.library.destroyContext(&g.generation, nullptr);
    }
    if (g.chain != nullptr) {
        g.library.destroyContext(&g.chain, nullptr);
    }
    if (g.functions.pOutDestroySwapchainFFXAPI != nullptr) {
        g.functions.pOutDestroySwapchainFFXAPI(g.device->device, g.swapchain, nullptr, g.swapchain);
    }
    for (const auto& image : g.images) {
        vkDestroyImageView(g.device->device, image.view, nullptr);
        g.device->storageSlots.release(image.slot);
    }
}

[[nodiscard]] FrameGenerator& generatorOf(Impl& d, SwapchainHandle swapchain) {
    const SwapchainRecord* record = d.swapchains.get(swapchain);
    KAGAMI_ASSERT(record != nullptr && record->generator != nullptr,
                  "a swapchain without SwapchainInfo::frameGeneration");
    return *record->generator;
}

} // namespace

bool createGeneratedChain(Impl& d, SwapchainRecord& record, const VkSwapchainCreateInfoKHR& info,
                          DisplayEncoding encoding) {
    auto generator = std::make_shared<FrameGenerator>();
    FrameGenerator& g = *generator;
    g.device = &d;
    g.library = *d.fsrGeneration->library;
    g.format = info.imageFormat;
    g.extent = info.imageExtent;
    g.encoding = encoding;
    g.minimumPeriod = twoRefreshes(record.desc.window);
    auto code = createChainContext(g, info);
    if (code == FFX_API_RETURN_OK) {
        code = createGenerationContext(g);
    }
    if (code != FFX_API_RETURN_OK) {
        logWarn("rhi: creating FSR frame generation failed with {}", code);
        destroyContexts(g);
        return false;
    }
    ffxQueryGetProviderVersion provider{};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    (void)g.library.query(&g.generation, &provider.header);
    logInfo("rhi: FSR frame generation {}, {}x{}",
            provider.versionName != nullptr ? provider.versionName : "of unknown version",
            g.extent.width, g.extent.height);
    record.swapchain = g.swapchain;
    record.functions = {.getImages = g.functions.pOutGetSwapchainImagesKHR,
                        .acquire = g.functions.pOutAcquireNextImageKHR,
                        .present = g.functions.pOutQueuePresentKHR,
                        .setHdrMetadata = g.functions.pOutSetHdrMetadataEXT};
    record.generator = std::move(generator);
    return true;
}

void destroyGeneratedChain(Impl& /*d*/, SwapchainRecord& record) {
    destroyContexts(*record.generator);
    record.generator = nullptr;
    record.swapchain = VK_NULL_HANDLE;
}

void waitForPresents(FrameGenerator& generator) {
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
    if (const auto code = generator.library.dispatch(&generator.chain, &wait.header);
        code != FFX_API_RETURN_OK) {
        logWarn("rhi: waiting for the generated frames failed with {}", code);
    }
}

VkResult presentGenerated(SwapchainRecord& record, VkQueue queue, const VkPresentInfoKHR& info) {
    FrameGenerator& g = *record.generator;
    KAGAMI_ASSERT(g.overlay.has_value(),
                  "present() of a frame-generating swapchain without setPresentOverlay()");
    const bool prepared = g.preparedFrame == g.frame;
    if (!prepared) {
        (void)configure(g, false);
    }
    if (record.hdrMetadata) {
        g.luminance = {record.hdrMetadata->minLuminance, record.hdrMetadata->maxLuminance};
    }
    const VkResult result = record.functions.present(queue, &info);
    ++g.frame;
    g.reset = !prepared; // The next frame then has no previous one to start from.
    g.overlay.reset();
    if (prepared) {
        g.capture = {};
    }
    return result;
}

void paceGeneration(const FrameGenerator& generator) {
    if (generator.preparedFrame + 1 != generator.frame) {
        return; // The last frame had no generated one.
    }
    std::this_thread::sleep_until(generator.preparedAt + generator.minimumPeriod);
}

bool Device::frameGenerationAvailable() {
    Impl& d = *impl_;
    if (d.fsrGeneration == nullptr) {
        d.fsrGeneration = std::make_shared<Impl::FsrGenerationState>();
        if (!d.presentQueues) {
            logInfo("rhi: frame generation is off, the device lacks features or queues");
            return false;
        }
        d.fsrGeneration->library = openFsrLibrary(L"amd_fidelityfx_framegeneration_vk.dll");
        d.fsrGeneration->device = fsrDevice(d);
        if (!d.fsrGeneration->library) {
            logInfo("rhi: frame generation is off, its library did not load");
        }
    }
    return d.fsrGeneration->library.has_value();
}

void Device::setPresentOverlay(SwapchainHandle handle, const PresentOverlay& overlay) {
    KAGAMI_ASSERT(pipelineStatus(overlay.compose) == PipelineStatus::Ready,
                  "a present overlay needs its pipeline");
    generatorOf(*impl_, handle).overlay = overlay;
}

void Device::captureGeneration(SwapchainHandle swapchain, BufferHandle generated,
                               BufferHandle rendered) {
    generatorOf(*impl_, swapchain).capture = {.generated = impl_->buffer(generated).buffer,
                                              .rendered = impl_->buffer(rendered).buffer};
}

void CommandList::prepareFrameGeneration(SwapchainHandle swapchain, const FrameGeneration& frame) {
    detail::CommandListState& s = detail::openCommandList(state_, frame_);
    KAGAMI_ASSERT(!s.inRendering, "frame generation inside dynamic rendering");
    const Impl& d = *s.device;
    FrameGenerator& g = generatorOf(*s.device, swapchain);
    s.globalSetBound.fill(false); // The library replaces the bind points.
    if (!configure(g, true)) {
        return;
    }
    const auto now = FrameGenerator::Clock::now();
    const std::chrono::duration<float, std::milli> elapsed = now - g.preparedAt;
    g.reset = g.reset || frame.reset;
    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = g.frame;
    prepare.commandList = s.commandBuffer;
    prepare.renderSize = {frame.extent.width, frame.extent.height};
    // The offset of the image, the opposite of that of the sample.
    prepare.jitterOffset = {.x = -frame.jitter[0], .y = -frame.jitter[1]};
    prepare.motionVectorScale = {.x = 1.0F, .y = 1.0F};
    prepare.frameTimeDelta = g.reset ? 1000.0F / 60.0F : elapsed.count();
    prepare.reset = g.reset;
    // Reversed depth swaps the planes.
    prepare.cameraNear = std::numeric_limits<float>::max();
    prepare.cameraFar = frame.nearPlane;
    prepare.cameraFovAngleVertical = frame.verticalFov;
    prepare.viewSpaceToMetersFactor = 1.0F;
    prepare.depth = fsrResource(d.texture(frame.depth), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    prepare.motionVectors =
        fsrResource(d.texture(frame.motion), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    std::ranges::copy(frame.position, prepare.cameraPosition);
    std::ranges::copy(frame.up, prepare.cameraUp);
    std::ranges::copy(frame.right, prepare.cameraRight);
    std::ranges::copy(frame.forward, prepare.cameraForward);
    if (const auto code = g.library.dispatch(&g.generation, &prepare.header);
        code != FFX_API_RETURN_OK) {
        logWarn("rhi: preparing FSR frame generation failed with {}", code);
        return;
    }
    g.preparedAt = now;
    g.preparedFrame = g.frame;
}

} // namespace kagami::rhi

#else
namespace kagami::rhi {
namespace {
constexpr const char* kUnavailable = "frame generation in a build without the FSR SDK";
} // namespace

// The signatures are those of the build with the SDK.
// NOLINTBEGIN(readability-convert-member-functions-to-static,misc-const-correctness): stubs

struct FrameGenerator {};

bool createGeneratedChain(Device::Impl& /*d*/, SwapchainRecord& /*record*/,
                          const VkSwapchainCreateInfoKHR& /*info*/, DisplayEncoding /*encoding*/) {
    return false;
}
void destroyGeneratedChain(Device::Impl& /*d*/, SwapchainRecord& /*record*/) {}
void waitForPresents(FrameGenerator& /*generator*/) {}
VkResult presentGenerated(SwapchainRecord& record, VkQueue queue, const VkPresentInfoKHR& info) {
    return record.functions.present(queue, &info);
}
void paceGeneration(const FrameGenerator& /*generator*/) {}

bool Device::frameGenerationAvailable() {
    return false;
}
void Device::setPresentOverlay(SwapchainHandle /*handle*/, const PresentOverlay& /*overlay*/) {
    KAGAMI_ASSERT(false, kUnavailable);
}
void Device::captureGeneration(SwapchainHandle /*swapchain*/, BufferHandle /*generated*/,
                               BufferHandle /*rendered*/) {
    KAGAMI_ASSERT(false, kUnavailable);
}
void CommandList::prepareFrameGeneration(SwapchainHandle /*swapchain*/,
                                         const FrameGeneration& /*frame*/) {
    KAGAMI_ASSERT(false, kUnavailable);
}
// NOLINTEND(readability-convert-member-functions-to-static,misc-const-correctness)

} // namespace kagami::rhi
#endif
