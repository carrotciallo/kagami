// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/core/profile.hpp>
#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <iterator>
#include <utility>

namespace kagami::rhi {
namespace {

// volk keeps device-level entry points in globals, so one Device may exist at a time.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide guard.
std::atomic<bool> gDeviceAlive{false};

constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

constexpr std::array<const char*, 5> kRequiredDeviceExtensions{
    VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
    VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
    VK_EXT_MESH_SHADER_EXTENSION_NAME};

constexpr auto kReportedSeverities =
    VkDebugUtilsMessageSeverityFlagsEXT{VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT} |
    VkDebugUtilsMessageSeverityFlagsEXT{VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT};
constexpr auto kReportedTypes =
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT} |
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT} |
    VkDebugUtilsMessageTypeFlagsEXT{VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT};

#ifdef _WIN32
constexpr VkTimeDomainKHR kHostTimeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
constexpr VkTimeDomainKHR kHostTimeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif

/// Whether the device can sample its own clock together with the host clock.
bool supportsCalibration(VkPhysicalDevice physicalDevice) {
    if (vkGetPhysicalDeviceCalibrateableTimeDomainsKHR == nullptr) {
        return false;
    }
    std::uint32_t count = 0;
    if (vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(physicalDevice, &count, nullptr) !=
        VK_SUCCESS) {
        return false;
    }
    std::vector<VkTimeDomainKHR> domains(count);
    if (vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(physicalDevice, &count, domains.data()) !=
        VK_SUCCESS) {
        return false;
    }
    domains.resize(count);
    return std::ranges::contains(domains, VK_TIME_DOMAIN_DEVICE_KHR) &&
           std::ranges::contains(domains, kHostTimeDomain);
}

bool hasExtension(std::span<const VkExtensionProperties> extensions, std::string_view name) {
    return std::ranges::any_of(extensions, [name](const VkExtensionProperties& extension) {
        return name == static_cast<const char*>(extension.extensionName);
    });
}

// Values the layer settings point at; static storage outlives vkCreateInstance.
constexpr VkBool32 kSettingEnabled = VK_TRUE;
constexpr VkBool32 kSettingDisabled = VK_FALSE;
// GPU-AV reports, as warnings, the limits it lowers and the features it force-enables for its
// own instrumentation. They describe the layer, not application misuse, and cannot be avoided.
constexpr const char* kGpuAvFilteredIds = "WARNING-Setting-Limit-Adjusted";

std::vector<VkLayerSettingEXT> validationSettings(ValidationMode mode) {
    std::vector<VkLayerSettingEXT> settings;
    const auto setting = [&](const char* name, const VkBool32& value) {
        settings.push_back(VkLayerSettingEXT{.pLayerName = kValidationLayer,
                                             .pSettingName = name,
                                             .type = VK_LAYER_SETTING_TYPE_BOOL32_EXT,
                                             .valueCount = 1,
                                             .pValues = &value});
    };
    if (mode == ValidationMode::GpuAssisted) {
        // GPU-AV runs alone, as the layer recommends: Core Check is covered by the other modes.
        setting("gpuav_enable", kSettingEnabled);
        setting("validate_core", kSettingDisabled);
        settings.push_back(
            VkLayerSettingEXT{.pLayerName = kValidationLayer,
                              .pSettingName = "message_id_filter",
                              .type = VK_LAYER_SETTING_TYPE_STRING_EXT,
                              .valueCount = 1,
                              .pValues = static_cast<const void*>(&kGpuAvFilteredIds)});
        return settings;
    }
    // Explicit, so a host vk_layer_settings.txt cannot switch Core Check off.
    setting("validate_core", kSettingEnabled);
    if (mode == ValidationMode::Synchronization) {
        setting("validate_sync", kSettingEnabled);
    }
    return settings;
}

VKAPI_ATTR VkBool32 VKAPI_CALL validationCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                  VkDebugUtilsMessageTypeFlagsEXT /*types*/,
                                                  const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                  void* userData) {
    auto* sink = static_cast<ValidationSink*>(userData);
    const bool error = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    ValidationMessage message{
        .error = error,
        .messageId = data->pMessageIdName != nullptr ? data->pMessageIdName : "",
        .text = data->pMessage != nullptr ? data->pMessage : "",
    };
    // Loader warnings (implicit layers disabled by VK_LOADER_LAYERS_DISABLE, manifest notes)
    // describe the host setup, not API misuse; they are logged but not counted. Loader errors
    // still count.
    if (!error && message.messageId == "Loader Message") {
        logInfo("vulkan loader: {}", message.text);
        return VK_FALSE;
    }
    if (error) {
        logError("vulkan validation: {}", message.text);
    } else {
        logWarn("vulkan validation: {}", message.text);
    }
    const std::scoped_lock lock(sink->mutex);
    ++sink->total;
    sink->messages.push_back(std::move(message));
    return VK_FALSE;
}

/// Every feature struct the device check reads or enables, linked into one pNext chain.
struct FeatureChain {
    VkPhysicalDeviceFeatures2 core{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features v11{.sType =
                                             VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features v12{.sType =
                                             VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features v13{.sType =
                                             VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rayQuery{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR rtMaintenance1{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR};
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesKHR faultKhr{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_KHR};
    VkPhysicalDeviceFaultFeaturesEXT faultExt{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};

    FeatureChain() = default;
    FeatureChain(const FeatureChain&) = delete;
    FeatureChain& operator=(const FeatureChain&) = delete;
    FeatureChain(FeatureChain&&) = delete;
    FeatureChain& operator=(FeatureChain&&) = delete;
    ~FeatureChain() = default;

    /// Links the chain in place; fault structs only when their extension is present.
    void link(bool khrFault, bool extFault) {
        core.pNext = &v11;
        v11.pNext = &v12;
        v12.pNext = &v13;
        v13.pNext = &acceleration;
        acceleration.pNext = &rayQuery;
        rayQuery.pNext = &rtMaintenance1;
        rtMaintenance1.pNext = &mesh;
        void** tail = &mesh.pNext;
        if (khrFault) {
            *tail = &faultKhr;
            tail = &faultKhr.pNext;
        }
        if (extFault) {
            *tail = &faultExt;
            tail = &faultExt.pNext;
        }
        *tail = nullptr;
    }
};

struct LimitsChain {
    VkPhysicalDeviceProperties2 core{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): filled by the driver.
    VkPhysicalDeviceVulkan12Properties v12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR acceleration{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
};

std::string driverInfoOf(VkPhysicalDevice physical) {
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): filled by the driver.
    VkPhysicalDeviceVulkan12Properties v12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 props{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                      .pNext = &v12};
    vkGetPhysicalDeviceProperties2(physical, &props);
    return std::format("{} {}", static_cast<const char*>(v12.driverName),
                       static_cast<const char*>(v12.driverInfo));
}

/// The Charter §1 capability profile, one entry per requirement.
std::vector<detail::CapabilityCheck>
profileChecks(const LimitsChain& limits, const FeatureChain& features,
              std::span<const VkExtensionProperties> extensions, bool presentation) {
    const VkPhysicalDeviceProperties& props = limits.core.properties;
    std::vector<detail::CapabilityCheck> checks{
        {"apiVersion >= 1.4.0", props.apiVersion >= VK_API_VERSION_1_4},
    };
    for (const char* name : kRequiredDeviceExtensions) {
        checks.push_back({name, hasExtension(extensions, name)});
    }
    if (presentation) {
        checks.push_back({VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                          hasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)});
    }
    const auto& f = features;
    const auto& l = limits.v12;
    const auto& core = props.limits;
    const std::array<detail::CapabilityCheck, 31> featureChecks{{
        {"shaderInt64", f.core.features.shaderInt64 != VK_FALSE},
        {"shaderStorageImageReadWithoutFormat",
         f.core.features.shaderStorageImageReadWithoutFormat != VK_FALSE},
        {"shaderStorageImageWriteWithoutFormat",
         f.core.features.shaderStorageImageWriteWithoutFormat != VK_FALSE},
        {"bufferDeviceAddress", f.v12.bufferDeviceAddress != VK_FALSE},
        {"descriptorIndexing", f.v12.descriptorIndexing != VK_FALSE},
        {"runtimeDescriptorArray", f.v12.runtimeDescriptorArray != VK_FALSE},
        {"descriptorBindingPartiallyBound", f.v12.descriptorBindingPartiallyBound != VK_FALSE},
        {"descriptorBindingUpdateUnusedWhilePending",
         f.v12.descriptorBindingUpdateUnusedWhilePending != VK_FALSE},
        {"descriptorBindingSampledImageUpdateAfterBind",
         f.v12.descriptorBindingSampledImageUpdateAfterBind != VK_FALSE},
        {"descriptorBindingStorageImageUpdateAfterBind",
         f.v12.descriptorBindingStorageImageUpdateAfterBind != VK_FALSE},
        {"shaderSampledImageArrayNonUniformIndexing",
         f.v12.shaderSampledImageArrayNonUniformIndexing != VK_FALSE},
        {"shaderStorageImageArrayNonUniformIndexing",
         f.v12.shaderStorageImageArrayNonUniformIndexing != VK_FALSE},
        {"scalarBlockLayout", f.v12.scalarBlockLayout != VK_FALSE},
        {"timelineSemaphore", f.v12.timelineSemaphore != VK_FALSE},
        {"hostQueryReset", f.v12.hostQueryReset != VK_FALSE},
        {"synchronization2", f.v13.synchronization2 != VK_FALSE},
        {"dynamicRendering", f.v13.dynamicRendering != VK_FALSE},
        {"maintenance4", f.v13.maintenance4 != VK_FALSE},
        {"accelerationStructure", f.acceleration.accelerationStructure != VK_FALSE},
        {"descriptorBindingAccelerationStructureUpdateAfterBind",
         f.acceleration.descriptorBindingAccelerationStructureUpdateAfterBind != VK_FALSE},
        {"rayQuery", f.rayQuery.rayQuery != VK_FALSE},
        {"rayTracingMaintenance1", f.rtMaintenance1.rayTracingMaintenance1 != VK_FALSE},
        {"meshShader", f.mesh.meshShader != VK_FALSE},
        {"taskShader", f.mesh.taskShader != VK_FALSE},
        {"maxPushConstantsSize >= 128", core.maxPushConstantsSize >= gpu::kPushConstantSize},
        {"maxDescriptorSetUpdateAfterBindSampledImages",
         l.maxDescriptorSetUpdateAfterBindSampledImages >= gpu::kMaxSampledTextures &&
             l.maxPerStageDescriptorUpdateAfterBindSampledImages >= gpu::kMaxSampledTextures},
        {"maxDescriptorSetUpdateAfterBindSamplers",
         l.maxDescriptorSetUpdateAfterBindSamplers >= gpu::kMaxSamplers &&
             l.maxPerStageDescriptorUpdateAfterBindSamplers >= gpu::kMaxSamplers},
        {"maxDescriptorSetUpdateAfterBindStorageImages",
         l.maxDescriptorSetUpdateAfterBindStorageImages >= gpu::kMaxStorageTextures &&
             l.maxPerStageDescriptorUpdateAfterBindStorageImages >= gpu::kMaxStorageTextures},
        {"maxDescriptorSetUpdateAfterBindAccelerationStructures",
         limits.acceleration.maxDescriptorSetUpdateAfterBindAccelerationStructures >=
                 gpu::kMaxAccelerationStructures &&
             limits.acceleration.maxPerStageDescriptorUpdateAfterBindAccelerationStructures >=
                 gpu::kMaxAccelerationStructures},
        {"maxUpdateAfterBindDescriptorsInAllPools",
         l.maxUpdateAfterBindDescriptorsInAllPools >= gpu::kMaxSampledTextures + gpu::kMaxSamplers +
                                                          gpu::kMaxStorageTextures +
                                                          gpu::kMaxAccelerationStructures},
        {"timestampComputeAndGraphics", core.timestampComputeAndGraphics != VK_FALSE},
    }};
    checks.insert(checks.end(), featureChecks.begin(), featureChecks.end());
    return checks;
}

/// Prefers discrete over integrated over anything else.
int adapterScore(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 2;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 1;
    default:
        return 0;
    }
}

} // namespace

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

// --- Device::Impl lifecycle ---------------------------------------------------------------------

Device::Impl::Impl()
    : sampledSlots(gpu::kMaxSampledTextures), storageSlots(gpu::kMaxStorageTextures),
      samplerSlots(gpu::kMaxSamplers), accelerationSlots(gpu::kMaxAccelerationStructures),
      buffers(16384), textures(16384), samplers(gpu::kMaxSamplers), pipelines(4096),
      accelerationStructures(4096), swapchains(16), memoryBlocks(256) {}

Device::Impl::~Impl() {
    destroy();
}

Result<void> Device::Impl::initialize(const DeviceDesc& deviceDesc) {
    desc = deviceDesc;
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
    debugUtils = hasExtension(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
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
            if (!hasExtension(available, name)) {
                return makeError(ErrorCode::Unsupported,
                                 std::format("instance extension {} is missing", name));
            }
            extensions.push_back(name);
        }
        optional.swapchainColorspace =
            hasExtension(available, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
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
        .pfnUserCallback = validationCallback,
    };
    const void* next = nullptr;
    if (desc.validation != ValidationMode::Off) {
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> availableLayers(count);
        vkEnumerateInstanceLayerProperties(&count, availableLayers.data());
        const bool layerPresent =
            std::ranges::any_of(availableLayers, [](const VkLayerProperties& layer) {
                return std::string_view(kValidationLayer) ==
                       static_cast<const char*>(layer.layerName);
            });
        if (!layerPresent || !debugUtils) {
            return makeError(ErrorCode::Unsupported,
                             std::format("validation mode '{}' requested but {} is not installed",
                                         toString(desc.validation), kValidationLayer));
        }
        layers.push_back(kValidationLayer);

        vkEnumerateInstanceExtensionProperties(kValidationLayer, &count, nullptr);
        std::vector<VkExtensionProperties> layerExtensions(count);
        vkEnumerateInstanceExtensionProperties(kValidationLayer, &count, layerExtensions.data());
        if (!hasExtension(layerExtensions, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) {
            return makeError(ErrorCode::Unsupported,
                             "the validation layer does not expose VK_EXT_layer_settings");
        }
        extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);

        settings = validationSettings(desc.validation);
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

Result<void> Device::Impl::selectAdapter() {
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) {
        return makeError(ErrorCode::NotFound, "no Vulkan physical devices");
    }
    std::vector<VkPhysicalDevice> candidates(count);
    vkEnumeratePhysicalDevices(instance, &count, candidates.data());

    std::string refusals;
    int bestScore = -1;
    for (VkPhysicalDevice candidate : candidates) {
        LimitsChain limits;
        limits.core.pNext = &limits.v12;
        limits.v12.pNext = &limits.acceleration;
        vkGetPhysicalDeviceProperties2(candidate, &limits.core);
        const VkPhysicalDeviceProperties& props = limits.core.properties;

        std::uint32_t extensionCount = 0;
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount,
                                             extensions.data());
        const bool khrFault = hasExtension(extensions, VK_KHR_DEVICE_FAULT_EXTENSION_NAME);
        const bool extFault = hasExtension(extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);

        FeatureChain features;
        features.link(khrFault, extFault);
        vkGetPhysicalDeviceFeatures2(candidate, &features.core);

        const std::vector<detail::CapabilityCheck> checks =
            profileChecks(limits, features, extensions, desc.presentation);

        const std::string name = static_cast<const char*>(props.deviceName);
        if (const std::string missing = detail::describeMissing(name, checks); !missing.empty()) {
            refusals += refusals.empty() ? "" : "; ";
            refusals += missing;
            continue;
        }
        const int score = adapterScore(props.deviceType);
        if (score <= bestScore) {
            continue;
        }
        bestScore = score;
        physicalDevice = candidate;
        properties = limits.core;
        properties.pNext = nullptr;
        accelerationProperties = limits.acceleration;
        accelerationProperties.pNext = nullptr;
        khrDeviceFault = khrFault && features.faultKhr.deviceFault != VK_FALSE;
        extDeviceFault = !khrDeviceFault && extFault && features.faultExt.deviceFault != VK_FALSE;
        adapter = AdapterInfo{.name = name,
                              .vendorId = props.vendorID,
                              .deviceId = props.deviceID,
                              .apiVersion = props.apiVersion,
                              .driverInfo = driverInfoOf(candidate)};
        optional.deviceFault = khrDeviceFault || extDeviceFault;
        optional.memoryBudget = hasExtension(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        optional.calibratedTimestamps =
            hasExtension(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) &&
            supportsCalibration(candidate);
        optional.bufferMarkers = hasExtension(extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        optional.hdrMetadata =
            desc.presentation && hasExtension(extensions, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    }
    if (physicalDevice == VK_NULL_HANDLE) {
        return makeError(ErrorCode::Unsupported,
                         "no Vulkan device meets the Kagami capability profile (" + refusals + ")");
    }
    return {};
}

Result<void> Device::Impl::createDevice() {
    std::uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> familyProps(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, familyProps.data());
    std::vector<detail::QueueFamilyDesc> families;
    families.reserve(familyCount);
    for (const VkQueueFamilyProperties& family : familyProps) {
        families.push_back(detail::QueueFamilyDesc{
            .graphics = (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0,
            .compute = (family.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0,
            .transfer = (family.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0,
            .queueCount = family.queueCount,
            .timestampValidBits = family.timestampValidBits,
        });
    }
    auto mapping = detail::selectQueues(families);
    if (!mapping) {
        return std::unexpected(mapping.error());
    }
    queueMapping = *mapping;

    static constexpr std::array<float, 16> kPriorities{1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F,
                                                       1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F,
                                                       1.0F, 1.0F, 1.0F, 1.0F};
    std::vector<VkDeviceQueueCreateInfo> queueInfos;
    for (std::uint32_t family = 0; family < familyCount; ++family) {
        const std::uint32_t used = detail::queuesUsedInFamily(queueMapping, family);
        if (used > 0) {
            queueInfos.push_back(VkDeviceQueueCreateInfo{
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = family,
                .queueCount = used,
                .pQueuePriorities = kPriorities.data(),
            });
        }
    }

    std::vector<const char*> extensions(kRequiredDeviceExtensions.begin(),
                                        kRequiredDeviceExtensions.end());
    if (desc.presentation) {
        extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    if (optional.hdrMetadata) {
        extensions.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    }
    if (optional.memoryBudget) {
        extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }
    if (khrDeviceFault) {
        extensions.push_back(VK_KHR_DEVICE_FAULT_EXTENSION_NAME);
    } else if (extDeviceFault) {
        extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    }
    if (optional.calibratedTimestamps) {
        extensions.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    }
    if (optional.bufferMarkers) {
        extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    }

    // Enable exactly what the engine relies on, not everything the device offers.
    FeatureChain enable;
    enable.link(khrDeviceFault, extDeviceFault);
    enable.core.features.shaderInt64 = VK_TRUE;
    enable.core.features.shaderStorageImageReadWithoutFormat = VK_TRUE;
    enable.core.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    enable.v12.bufferDeviceAddress = VK_TRUE;
    enable.v12.descriptorIndexing = VK_TRUE;
    enable.v12.runtimeDescriptorArray = VK_TRUE;
    enable.v12.descriptorBindingPartiallyBound = VK_TRUE;
    enable.v12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    enable.v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    enable.v12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
    enable.v12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    enable.v12.shaderStorageImageArrayNonUniformIndexing = VK_TRUE;
    enable.v12.scalarBlockLayout = VK_TRUE;
    enable.v12.timelineSemaphore = VK_TRUE;
    enable.v12.hostQueryReset = VK_TRUE;
    enable.v13.synchronization2 = VK_TRUE;
    enable.v13.dynamicRendering = VK_TRUE;
    enable.v13.maintenance4 = VK_TRUE;
    enable.acceleration.accelerationStructure = VK_TRUE;
    enable.acceleration.descriptorBindingAccelerationStructureUpdateAfterBind = VK_TRUE;
    enable.rayQuery.rayQuery = VK_TRUE;
    enable.rtMaintenance1.rayTracingMaintenance1 = VK_TRUE;
    enable.mesh.meshShader = VK_TRUE;
    enable.mesh.taskShader = VK_TRUE;
    enable.faultKhr.deviceFault = khrDeviceFault ? VK_TRUE : VK_FALSE;
    enable.faultExt.deviceFault = extDeviceFault ? VK_TRUE : VK_FALSE;

    const VkDeviceCreateInfo createInfo{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &enable.core,
        .queueCreateInfoCount = static_cast<std::uint32_t>(queueInfos.size()),
        .pQueueCreateInfos = queueInfos.data(),
        .enabledExtensionCount = static_cast<std::uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    if (const VkResult result = vkCreateDevice(physicalDevice, &createInfo, nullptr, &device);
        result != VK_SUCCESS) {
        device = VK_NULL_HANDLE;
        return std::unexpected(vk::makeVkError(result, "vkCreateDevice"));
    }
    volkLoadDevice(device);

    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        QueueState& state = queues[q];
        const detail::QueueAssignment& assignment = queueMapping[q];
        vkGetDeviceQueue(device, assignment.family, assignment.index, &state.queue);
        state.info = QueueInfo{.family = assignment.family,
                               .index = assignment.index,
                               .timed = families[assignment.family].timestampValidBits != 0};
        VkSemaphoreTypeCreateInfo typeInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                           .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                           .initialValue = 0};
        const VkSemaphoreCreateInfo semaphoreInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                                  .pNext = &typeInfo};
        if (const VkResult result =
                vkCreateSemaphore(device, &semaphoreInfo, nullptr, &state.timeline);
            result != VK_SUCCESS) {
            return std::unexpected(vk::makeVkError(result, "vkCreateSemaphore(timeline)"));
        }
        setDebugName(VK_OBJECT_TYPE_SEMAPHORE, state.timeline,
                     std::format("timeline.{}", toString(static_cast<QueueType>(q))));
    }
    for (const detail::QueueAssignment& assignment : queueMapping) {
        const auto used = std::span(sharingFamilies).first(sharingFamilyCount);
        if (std::ranges::find(used, assignment.family) == used.end()) {
            sharingFamilies[sharingFamilyCount++] = assignment.family;
        }
    }

    VmaAllocatorCreateInfo allocatorInfo{
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
        .physicalDevice = physicalDevice,
        .device = device,
        .instance = instance,
        .vulkanApiVersion = VK_API_VERSION_1_4,
    };
    if (optional.memoryBudget) {
        allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    }
    VmaVulkanFunctions functions{};
    if (const VkResult result = vmaImportVulkanFunctionsFromVolk(&allocatorInfo, &functions);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vmaImportVulkanFunctionsFromVolk"));
    }
    allocatorInfo.pVulkanFunctions = &functions;
    if (const VkResult result = vmaCreateAllocator(&allocatorInfo, &allocator);
        result != VK_SUCCESS) {
        allocator = VK_NULL_HANDLE;
        return std::unexpected(vk::makeVkError(result, "vmaCreateAllocator"));
    }
    return {};
}

Result<void> Device::Impl::createBindlessSet() {
    constexpr auto kBindingFlags =
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT} |
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT} |
        VkDescriptorBindingFlags{VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT};
    const std::array<VkDescriptorSetLayoutBinding, 4> bindings{{
        {gpu::kBindingSampledTextures, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaxSampledTextures,
         VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingSamplers, VK_DESCRIPTOR_TYPE_SAMPLER, gpu::kMaxSamplers, VK_SHADER_STAGE_ALL,
         nullptr},
        {gpu::kBindingStorageTextures, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpu::kMaxStorageTextures,
         VK_SHADER_STAGE_ALL, nullptr},
        {gpu::kBindingAccelerationStructures, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
         gpu::kMaxAccelerationStructures, VK_SHADER_STAGE_ALL, nullptr},
    }};
    const std::array<VkDescriptorBindingFlags, 4> flags{kBindingFlags, kBindingFlags, kBindingFlags,
                                                        kBindingFlags};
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
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaxSampledTextures},
        {VK_DESCRIPTOR_TYPE_SAMPLER, gpu::kMaxSamplers},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpu::kMaxStorageTextures},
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
        SwapchainRecord* record = swapchains.get(handle);
        releaseSwapchainImages(*record);
        for (VkSemaphore semaphore : record->acquireReady) {
            vkDestroySemaphore(device, semaphore, nullptr);
        }
        vkDestroySwapchainKHR(device, record->swapchain, nullptr);
        vkDestroySurfaceKHR(instance, record->surface, nullptr);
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
        vkDeviceWaitIdle(device);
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

// --- Errors, retirement and debug names ---------------------------------------------------------

Error Device::Impl::fail(VkResult result, std::string_view what) {
    if (result == VK_ERROR_DEVICE_LOST) {
        enterDeviceLost(nullptr);
    }
    return vk::makeVkError(result, what);
}

std::optional<Error> Device::Impl::lostError() const {
    if (!lostReport) {
        return std::nullopt;
    }
    return Error{.code = ErrorCode::DeviceLost, .message = "the Vulkan device was lost"};
}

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

void Device::Impl::retire(RetiredObject object) {
    object.after = retireFence();
    retired.push_back(object);
}

void Device::Impl::collectRetired(bool all) {
    // Fences are captured from monotonic counters, so the deque is ordered by readiness.
    while (!retired.empty()) {
        RetiredObject& front = retired.front();
        bool ready = all;
        if (!ready) {
            ready = true;
            for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
                ready = ready && front.after[q] <= queues[q].completed;
            }
        }
        if (!ready) {
            break;
        }
        destroyRetired(front);
        retired.pop_front();
    }
}

void Device::Impl::destroyRetired(RetiredObject& object) {
    vkDestroyImageView(device, object.view, nullptr);
    if (object.image != VK_NULL_HANDLE) {
        if (object.allocation != VK_NULL_HANDLE) {
            vmaDestroyImage(allocator, object.image, object.allocation);
        } else {
            vkDestroyImage(device, object.image, nullptr); // placed
        }
    } else if (object.buffer != VK_NULL_HANDLE) {
        if (object.allocation != VK_NULL_HANDLE) {
            vmaDestroyBuffer(allocator, object.buffer, object.allocation);
        } else {
            vkDestroyBuffer(device, object.buffer, nullptr); // placed
        }
    } else if (object.allocation != VK_NULL_HANDLE) {
        vmaFreeMemory(allocator, object.allocation); // memory block
    }
    vkDestroySampler(device, object.sampler, nullptr);
    vkDestroyPipeline(device, object.pipeline, nullptr);
    vkDestroyAccelerationStructureKHR(device, object.structure, nullptr);
    for (std::size_t i = 0; i < object.slots.size(); ++i) {
        switch (object.slotKinds[i]) {
        case RetiredObject::SlotKind::None:
            break;
        case RetiredObject::SlotKind::Sampled:
            sampledSlots.release(object.slots[i]);
            break;
        case RetiredObject::SlotKind::Storage:
            storageSlots.release(object.slots[i]);
            break;
        case RetiredObject::SlotKind::Sampler:
            samplerSlots.release(object.slots[i]);
            break;
        case RetiredObject::SlotKind::AccelerationStructure:
            accelerationSlots.release(object.slots[i]);
            break;
        }
    }
    refund(object.category, object.charged);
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

// --- Device: lifecycle and frames ---------------------------------------------------------------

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
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = kHostTimeDomain},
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
    return CalibratedTimestamp{
        .deviceTicks = values[0], .hostNanoseconds = host, .maxDeviationNanoseconds = deviation};
}

std::span<const std::uint64_t> Device::resolvedTimestamps(QueueType queue) const {
    return impl_->queues[static_cast<std::size_t>(queue)].resolvedTimestamps;
}

std::uint64_t Device::frameIndex() const noexcept {
    return impl_->frameIndex;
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

    std::array<VkSemaphore, kQueueTypeCount> semaphores{};
    std::array<std::uint64_t, kQueueTypeCount> values{};
    for (std::size_t q = 0; q < kQueueTypeCount; ++q) {
        semaphores[q] = d.queues[q].timeline;
        values[q] = frame.fence[q];
    }
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = static_cast<std::uint32_t>(kQueueTypeCount),
        .pSemaphores = semaphores.data(),
        .pValues = values.data(),
    };
    if (const VkResult result = vkWaitSemaphores(d.device, &waitInfo, ~std::uint64_t{0});
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkWaitSemaphores(frame)"));
    }
    d.refreshCompleted();
    d.collectRetired(false);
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
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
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

Result<void> Device::wait(SyncPoint point, std::uint64_t timeoutNs) {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    QueueState& queue = d.queues[static_cast<std::size_t>(point.queue)];
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &queue.timeline,
        .pValues = &point.value,
    };
    const VkResult result = vkWaitSemaphores(d.device, &waitInfo, timeoutNs);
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
    if (const VkResult result = vkDeviceWaitIdle(d.device); result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkDeviceWaitIdle"));
    }
    d.refreshCompleted();
    d.collectRetired(false);
    return {};
}

} // namespace kagami::rhi
