// SPDX-License-Identifier: Apache-2.0
// Vulkan instance creation, Device lifecycle, shutdown teardown, metadata accessors and debug
// names.

#include "device_impl.hpp"

#include <kagami/core/log.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::rhi {
namespace {

// volk keeps device-level entry points in globals, so one Device may exist at a time.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide guard.
std::atomic<bool> gDeviceAlive{false};

constexpr auto kReportedSeverities =
    VkDebugUtilsMessageSeverityFlagsEXT{VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT} |
    VkDebugUtilsMessageSeverityFlagsEXT{VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT};
constexpr auto kReportedTypes =
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT} |
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT} |
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT};

bool environmentFlag(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return false;
    }
    const bool requested = std::string_view(value) == "1";
    std::free(value); // NOLINT(cppcoreguidelines-no-malloc): _dupenv_s allocates with malloc.
    return requested;
#else
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read the startup environment once at device creation.
    const char* value = std::getenv(name);
    return value != nullptr && std::string_view(value) == "1";
#endif
}

} // namespace

// --- Device::Impl lifecycle ---------------------------------------------------------------------

Device::Impl::Impl()
    : sampledSlots(gpu::kMaxSampledTextures), storageSlots(gpu::kMaxStorageTextures),
      sampledSlots3D(gpu::kMaxTextures3D), storageSlots3D(gpu::kMaxTextures3D),
      samplerSlots(gpu::kMaxSamplers), compactionSlots(kMaxCompactionQueries), buffers(16384),
      textures(16384), samplers(gpu::kMaxSamplers), pipelines(4096), accelerationStructures(16384),
      swapchains(16), memoryBlocks(256) {}

Device::Impl::~Impl() {
    destroy();
}

Result<void> Device::Impl::initialize(const DeviceDesc& deviceDesc) {
    desc = deviceDesc;
    gpuAssisted = desc.validation == ValidationMode::GpuAssisted;
    serializePipelineBuilds = gpuAssisted && environmentFlag("KAGAMI_GPUAV_SERIAL_PIPELINES");
    pipelineCachePath = std::string(deviceDesc.pipelineCachePath);
    desc.pipelineCachePath = pipelineCachePath;
    applicationName = std::string(deviceDesc.applicationName);
    desc.applicationName = applicationName;
    if (auto result = createInstance(); !result) {
        return result;
    }
    if (auto result = selectAdapter(); !result) {
        return result;
    }
    if (auto result = createDevice(); !result) {
        return result;
    }
    if (auto result = createBindlessSet(); !result) {
        return result;
    }
    if (auto result = createFrameResources(); !result) {
        return result;
    }
    if (auto result = loadPipelineCache(); !result) {
        return result;
    }
    // Diagnostic-only A/B: suppress native breadcrumb commands without replacing them
    // with fill commands. Debug Utils labels and device fault reporting stay intact.
    if (optional.bufferMarkers && environmentFlag("KAGAMI_DISABLE_NATIVE_BREADCRUMBS")) {
        logInfo("native GPU breadcrumbs disabled for diagnostics");
        return {};
    }
    return createBreadcrumbs();
}

Result<void> Device::Impl::createInstance() {
    if (volkInitialize() != VK_SUCCESS) {
        return makeError(ErrorCode::NotFound, "Vulkan loader not found");
    }
    const std::uint32_t loaderVersion = volkGetInstanceVersion();
    if (loaderVersion < VK_API_VERSION_1_4) {
        return makeError(ErrorCode::NotFound, std::format("Vulkan loader {}.{} is older than 1.4",
                                                          VK_API_VERSION_MAJOR(loaderVersion),
                                                          VK_API_VERSION_MINOR(loaderVersion)));
    }

    std::uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());

    std::vector<const char*> extensions;
    std::vector<const char*> layers;
    debugUtils = vk::hasExtension(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (debugUtils) {
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    if (desc.presentation) {
#ifdef _WIN32
        constexpr const char* kPlatformSurface = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#else
        constexpr const char* kPlatformSurface = VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
#endif
        for (const char* name : {VK_KHR_SURFACE_EXTENSION_NAME, kPlatformSurface}) {
            if (!vk::hasExtension(available, name)) {
                return makeError(ErrorCode::Unsupported,
                                 std::format("instance extension {} is missing", name));
            }
            extensions.push_back(name);
        }
        optional.swapchainColorspace =
            vk::hasExtension(available, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        if (optional.swapchainColorspace) {
            extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        }
    }

    std::vector<VkLayerSettingEXT> settings;
    VkLayerSettingsCreateInfoEXT layerSettings{
        .sType = VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};
    VkDebugUtilsMessengerCreateInfoEXT messengerInfo{
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = kReportedSeverities,
        .messageType = kReportedTypes,
        .pfnUserCallback = vk::validationCallback,
    };
    const void* next = nullptr;
    if (desc.validation != ValidationMode::Off) {
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> availableLayers(count);
        vkEnumerateInstanceLayerProperties(&count, availableLayers.data());
        const bool layerPresent =
            std::ranges::any_of(availableLayers, [](const VkLayerProperties& layer) {
                return std::string_view(vk::kValidationLayer) ==
                       static_cast<const char*>(layer.layerName);
            });
        if (!layerPresent || !debugUtils) {
            return makeError(ErrorCode::Unsupported,
                             std::format("validation mode '{}' requested but {} is not installed",
                                         toString(desc.validation), vk::kValidationLayer));
        }
        layers.push_back(vk::kValidationLayer);

        vkEnumerateInstanceExtensionProperties(vk::kValidationLayer, &count, nullptr);
        std::vector<VkExtensionProperties> layerExtensions(count);
        vkEnumerateInstanceExtensionProperties(vk::kValidationLayer, &count,
                                               layerExtensions.data());
        if (!vk::hasExtension(layerExtensions, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) {
            return makeError(ErrorCode::Unsupported,
                             "the validation layer does not expose VK_EXT_layer_settings");
        }
        extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);

        settings = vk::validationSettings(desc.validation);
        validation = std::make_unique<ValidationSink>();
        messengerInfo.pUserData = validation.get();
        layerSettings.settingCount = static_cast<std::uint32_t>(settings.size());
        layerSettings.pSettings = settings.data();
        layerSettings.pNext = &messengerInfo;
        next = &layerSettings;
        validationEnabled = true;
    }

    const VkApplicationInfo appInfo{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = applicationName.c_str(),
        .applicationVersion = 0,
        .pEngineName = "Kagami",
        .engineVersion = 0,
        .apiVersion = VK_API_VERSION_1_4,
    };
    const VkInstanceCreateInfo createInfo{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = next,
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = static_cast<std::uint32_t>(layers.size()),
        .ppEnabledLayerNames = layers.data(),
        .enabledExtensionCount = static_cast<std::uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    if (const VkResult result = vkCreateInstance(&createInfo, nullptr, &instance);
        result != VK_SUCCESS) {
        instance = VK_NULL_HANDLE;
        return std::unexpected(vk::makeVkError(result, "vkCreateInstance"));
    }
    volkLoadInstanceOnly(instance);

    if (validationEnabled) {
        if (const VkResult result =
                vkCreateDebugUtilsMessengerEXT(instance, &messengerInfo, nullptr, &messenger);
            result != VK_SUCCESS) {
            return std::unexpected(vk::makeVkError(result, "vkCreateDebugUtilsMessengerEXT"));
        }
    }
    return {};
}

void Device::Impl::destroyLiveObjects() {
    pipelines.forEach([this](PipelineHandle, PipelineRecord& record) {
        if (record.counter && desc.jobs != nullptr) {
            desc.jobs->wait(*record.counter);
        }
    });
    std::vector<SwapchainHandle> liveSwapchains;
    swapchains.forEach(
        [&](SwapchainHandle handle, SwapchainRecord&) { liveSwapchains.push_back(handle); });
    for (const SwapchainHandle handle : liveSwapchains) {
        destroySwapchainRecord(*swapchains.get(handle));
        swapchains.remove(handle);
    }
    pipelines.forEach([this](PipelineHandle, PipelineRecord& record) {
        vkDestroyPipeline(device, record.pipeline.load(), nullptr);
    });
    accelerationStructures.forEach(
        [this](AccelerationStructureHandle, AccelerationStructureRecord& record) {
            vkDestroyAccelerationStructureKHR(device, record.structure, nullptr);
        });
    textures.forEach([this](TextureHandle, TextureRecord& record) {
        vkDestroyImageView(device, record.view, nullptr);
        if (record.allocation != VK_NULL_HANDLE) {
            vmaDestroyImage(allocator, record.image, record.allocation);
        } else if (record.placed) {
            vkDestroyImage(device, record.image, nullptr);
        }
    });
    samplers.forEach([this](SamplerHandle, SamplerRecord& record) {
        vkDestroySampler(device, record.sampler, nullptr);
    });
    buffers.forEach([this](BufferHandle, BufferRecord& record) {
        if (record.allocation != VK_NULL_HANDLE) {
            vmaDestroyBuffer(allocator, record.buffer, record.allocation);
        } else {
            vkDestroyBuffer(device, record.buffer, nullptr);
        }
    });
    // After every placed resource.
    memoryBlocks.forEach([this](MemoryBlockHandle, MemoryBlockRecord& record) {
        vmaFreeMemory(allocator, record.allocation);
    });
}

void Device::Impl::destroy() {
    if (device != VK_NULL_HANDLE) {
        (void)waitDevice();
        releaseUpscalers();
        destroyLiveObjects();
        for (RetiredObject& object : retired) {
            destroyRetired(object);
        }
        retired.clear();
        for (const FrameState& frame : frames) {
            for (const FrameQueueState& state : frame.queues) {
                vkDestroyQueryPool(device, state.queries, nullptr);
                vkDestroyCommandPool(device, state.pool, nullptr);
            }
        }
        for (const QueueState& queue : queues) {
            vkDestroySemaphore(device, queue.timeline, nullptr);
        }
        vkDestroyQueryPool(device, compactionQueries, nullptr);
        vkDestroyPipelineCache(device, pipelineCache, nullptr);
        vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        vkDestroyDescriptorPool(device, bindlessPool, nullptr);
        vkDestroyDescriptorSetLayout(device, bindlessLayout, nullptr);
        if (allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(allocator);
        }
        vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE) {
        if (messenger != VK_NULL_HANDLE) {
            vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
        }
        vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
    }
}

// --- Errors and debug names ---------------------------------------------------------------------

Error Device::Impl::fail(VkResult result, std::string_view what) {
    if (result == VK_ERROR_DEVICE_LOST) {
        enterDeviceLost(DeviceLostCause::Driver, nullptr);
    }
    return vk::makeVkError(result, what);
}

std::optional<Error> Device::Impl::lostError() const {
    if (!lostReport) {
        return std::nullopt;
    }
    return Error{.code = ErrorCode::DeviceLost, .message = "the Vulkan device was lost"};
}

void Device::Impl::setDebugName(VkObjectType type, std::uint64_t handle,
                                std::string_view name) const {
    if (!debugUtils || name.empty() || handle == 0) {
        return;
    }
    const std::string terminated(name);
    const VkDebugUtilsObjectNameInfoEXT info{
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
        .objectType = type,
        .objectHandle = handle,
        .pObjectName = terminated.c_str(),
    };
    vkSetDebugUtilsObjectNameEXT(device, &info);
}

// --- Device lifecycle and accessors -------------------------------------------------------------

Result<std::unique_ptr<Device>> Device::create(const DeviceDesc& desc) {
    bool expected = false;
    if (!gDeviceAlive.compare_exchange_strong(expected, true)) {
        return makeError(ErrorCode::InvalidArgument, "only one rhi::Device may exist at a time");
    }
    auto impl = std::make_unique<Impl>();
    if (auto result = impl->initialize(desc); !result) {
        impl.reset();
        gDeviceAlive.store(false);
        return std::unexpected(result.error());
    }
    logInfo("rhi: {} ({}), validation {}", impl->adapter.name, impl->adapter.driverInfo,
            toString(desc.validation));
    if (impl->serializePipelineBuilds) {
        logInfo("rhi: serial pipeline compilation enabled for GPU-assisted validation");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the constructor is private.
    return std::unique_ptr<Device>(new Device(std::move(impl)));
}

Device::Device(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Device::~Device() {
    impl_.reset();
    gDeviceAlive.store(false);
}

const AdapterInfo& Device::adapter() const noexcept {
    return impl_->adapter;
}

const OptionalFeatures& Device::optionalFeatures() const noexcept {
    return impl_->optional;
}

QueueInfo Device::queueInfo(QueueType queue) const noexcept {
    return impl_->queues[static_cast<std::size_t>(queue)].info;
}

std::uint64_t Device::bufferImageGranularity() const noexcept {
    return impl_->properties.properties.limits.bufferImageGranularity;
}

double Device::timestampPeriod() const noexcept {
    return static_cast<double>(impl_->properties.properties.limits.timestampPeriod);
}

std::uint64_t Device::frameIndex() const noexcept {
    return impl_->frameIndex;
}

} // namespace kagami::rhi
