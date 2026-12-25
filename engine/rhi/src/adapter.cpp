// SPDX-License-Identifier: Apache-2.0
// Physical-device selection against the Charter §1 capability profile, logical device creation,
// queue assignment and VMA allocator initialization.

#include "device_impl.hpp"

#include <kagami/shader_lib/bindless.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::rhi {
namespace {

constexpr std::array<const char*, 5> kRequiredDeviceExtensions{
    VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
    VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
    VK_EXT_MESH_SHADER_EXTENSION_NAME};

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
           std::ranges::contains(domains, vk::kHostTimeDomain);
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
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coopMatrix{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};

    FeatureChain() = default;
    FeatureChain(const FeatureChain&) = delete;
    FeatureChain& operator=(const FeatureChain&) = delete;
    FeatureChain(FeatureChain&&) = delete;
    FeatureChain& operator=(FeatureChain&&) = delete;
    ~FeatureChain() = default;

    /// Links the chain in place; extension structs only when their extension is present.
    void link(bool khrFault, bool extFault, bool coopMatrixExtension, bool derivativesExtension) {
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
        if (coopMatrixExtension) {
            *tail = &coopMatrix;
            tail = &coopMatrix.pNext;
        }
        if (derivativesExtension) {
            *tail = &derivatives;
            tail = &derivatives.pNext;
        }
        *tail = nullptr;
    }

    /// Everything OptionalFeatures::cooperativeMatrix stands for (supportsCooperativeMatrix()).
    void enableCooperativeMatrix() {
        coopMatrix.cooperativeMatrix = VK_TRUE;
        v11.storageBuffer16BitAccess = VK_TRUE;
        v11.uniformAndStorageBuffer16BitAccess = VK_TRUE;
        v12.shaderFloat16 = VK_TRUE;
        v12.vulkanMemoryModel = VK_TRUE;
        v12.vulkanMemoryModelDeviceScope = VK_TRUE;
        v13.subgroupSizeControl = VK_TRUE;
        v13.computeFullSubgroups = VK_TRUE;
    }
};

/// OptionalFeatures::cooperativeMatrix: the fp16 16×16×16 subgroup shape in compute shaders, a
/// required subgroup size of 32 and the features the SPIR-V of such kernels declares.
bool supportsCooperativeMatrix(VkPhysicalDevice physicalDevice, const FeatureChain& f) {
    constexpr std::uint32_t kSubgroupSize = 32;
    if (f.coopMatrix.cooperativeMatrix == VK_FALSE || f.v11.storageBuffer16BitAccess == VK_FALSE ||
        f.v11.uniformAndStorageBuffer16BitAccess == VK_FALSE || f.v12.shaderFloat16 == VK_FALSE ||
        f.v12.vulkanMemoryModel == VK_FALSE || f.v12.vulkanMemoryModelDeviceScope == VK_FALSE ||
        f.v13.subgroupSizeControl == VK_FALSE || f.v13.computeFullSubgroups == VK_FALSE) {
        return false;
    }
    VkPhysicalDeviceCooperativeMatrixPropertiesKHR matrix{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR};
    VkPhysicalDeviceVulkan13Properties v13{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, .pNext = &matrix};
    VkPhysicalDeviceProperties2 props{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                      .pNext = &v13};
    vkGetPhysicalDeviceProperties2(physicalDevice, &props);
    if ((matrix.cooperativeMatrixSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0 ||
        (v13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0 ||
        v13.minSubgroupSize > kSubgroupSize || v13.maxSubgroupSize < kSubgroupSize) {
        return false;
    }
    std::uint32_t count = 0;
    if (vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR == nullptr ||
        vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physicalDevice, &count, nullptr) !=
            VK_SUCCESS) {
        return false;
    }
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): filled by the driver.
    const VkCooperativeMatrixPropertiesKHR blank{
        .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR};
    std::vector<VkCooperativeMatrixPropertiesKHR> shapes(count, blank);
    if (vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physicalDevice, &count, shapes.data()) !=
        VK_SUCCESS) {
        return false;
    }
    shapes.resize(count);
    return std::ranges::any_of(shapes, [](const VkCooperativeMatrixPropertiesKHR& s) {
        constexpr VkComponentTypeKHR kHalf = VK_COMPONENT_TYPE_FLOAT16_KHR;
        return s.MSize == 16 && s.NSize == 16 && s.KSize == 16 && s.AType == kHalf &&
               s.BType == kHalf && s.CType == kHalf && s.ResultType == kHalf &&
               s.saturatingAccumulation == VK_FALSE && s.scope == VK_SCOPE_SUBGROUP_KHR;
    });
}

struct LimitsChain {
    VkPhysicalDeviceProperties2 core{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceVulkan11Properties v11{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): filled by the driver.
    VkPhysicalDeviceVulkan12Properties v12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR acceleration{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
};

/// Every required Vulkan feature the Charter §1 profile checks and enables (one source of truth).
template <typename Chain, typename Fn>
void forEachRequiredFeature(Chain& f, const Fn& fn) {
    fn("shaderInt64", f.core.features.shaderInt64);
    // Only for the Geometry SPIR-V capability Slang declares when a fragment shader reads
    // SV_PrimitiveID (the VisBuffer); no geometry stage exists (Charter §9.1).
    fn("geometryShader", f.core.features.geometryShader);
    fn("samplerAnisotropy", f.core.features.samplerAnisotropy);
    // The translucent pass blends radiance (premultiplied over) and the reactive mask (max) at once
    // (docs/rendering.md §9.1).
    fn("independentBlend", f.core.features.independentBlend);
    // Particles read the G-buffer position (a bindless storage image) in their fragment shader for
    // soft fading (docs/rendering.md §9.3); the bindless array is not declared read-only.
    fn("fragmentStoresAndAtomics", f.core.features.fragmentStoresAndAtomics);
    fn("textureCompressionBC", f.core.features.textureCompressionBC); // Cooked KTX2 (Charter §20).
    fn("shaderStorageImageReadWithoutFormat", f.core.features.shaderStorageImageReadWithoutFormat);
    fn("shaderStorageImageWriteWithoutFormat",
       f.core.features.shaderStorageImageWriteWithoutFormat);
    fn("bufferDeviceAddress", f.v12.bufferDeviceAddress);
    fn("descriptorIndexing", f.v12.descriptorIndexing);
    fn("runtimeDescriptorArray", f.v12.runtimeDescriptorArray);
    fn("descriptorBindingPartiallyBound", f.v12.descriptorBindingPartiallyBound);
    fn("descriptorBindingUpdateUnusedWhilePending",
       f.v12.descriptorBindingUpdateUnusedWhilePending);
    fn("descriptorBindingSampledImageUpdateAfterBind",
       f.v12.descriptorBindingSampledImageUpdateAfterBind);
    fn("descriptorBindingStorageImageUpdateAfterBind",
       f.v12.descriptorBindingStorageImageUpdateAfterBind);
    fn("shaderSampledImageArrayNonUniformIndexing",
       f.v12.shaderSampledImageArrayNonUniformIndexing);
    fn("shaderStorageImageArrayNonUniformIndexing",
       f.v12.shaderStorageImageArrayNonUniformIndexing);
    fn("scalarBlockLayout", f.v12.scalarBlockLayout);
    // GPU-built VisBuffer draw lists (docs/geometry.md §4.1): vkCmdDrawMeshTasksIndirectCountEXT.
    fn("drawIndirectCount", f.v12.drawIndirectCount);
    fn("timelineSemaphore", f.v12.timelineSemaphore);
    fn("hostQueryReset", f.v12.hostQueryReset);
    fn("synchronization2", f.v13.synchronization2);
    fn("dynamicRendering", f.v13.dynamicRendering);
    fn("maintenance4", f.v13.maintenance4);
    // Slang lowers `discard` to OpDemoteToHelperInvocation (VisBuffer alpha cutout, rendering.md
    // §8.2); required by Vulkan 1.3, so no 1.4 device lacks it.
    fn("shaderDemoteToHelperInvocation", f.v13.shaderDemoteToHelperInvocation);
    fn("accelerationStructure", f.acceleration.accelerationStructure);
    fn("descriptorBindingAccelerationStructureUpdateAfterBind",
       f.acceleration.descriptorBindingAccelerationStructureUpdateAfterBind);
    fn("rayQuery", f.rayQuery.rayQuery);
    fn("rayTracingMaintenance1", f.rtMaintenance1.rayTracingMaintenance1);
    fn("meshShader", f.mesh.meshShader);
    fn("taskShader", f.mesh.taskShader);
}

/// What the shaders of FSR 4 use beyond the profile. The library sees only the physical device and
/// takes what that offers for enabled.
template <typename Chain, typename Fn>
void forEachFsr4Feature(Chain& f, const Fn& fn) {
    fn(f.core.features.robustBufferAccess); // They store out of bounds.
    fn(f.v12.shaderInt8);
    fn(f.v13.shaderIntegerDotProduct);
    fn(f.derivatives.computeDerivativeGroupLinear);
}

[[nodiscard]] bool supportsAntiLag(VkPhysicalDevice device,
                                   std::span<const VkExtensionProperties> extensions) {
    if (!vk::hasExtension(extensions, VK_AMD_ANTI_LAG_EXTENSION_NAME)) {
        return false;
    }
    VkPhysicalDeviceAntiLagFeaturesAMD antiLag{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD};
    VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                       .pNext = &antiLag};
    vkGetPhysicalDeviceFeatures2(device, &features);
    return antiLag.antiLag != VK_FALSE;
}

/// What the optional upscalers of vendors need (Impl::ngxExtensions, Impl::fsr4Features).
void enableVendorUpscalers(bool ngx, bool fsr4, FeatureChain& enable,
                           std::vector<const char*>& extensions) {
    if (ngx) {
        extensions.push_back("VK_NVX_binary_import");
        extensions.push_back("VK_NVX_image_view_handle");
        extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    }
    if (fsr4) {
        extensions.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
        forEachFsr4Feature(enable, [](VkBool32& flag) { flag = VK_TRUE; });
    }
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
        checks.push_back({name, vk::hasExtension(extensions, name)});
    }
    if (presentation) {
        checks.push_back({VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                          vk::hasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)});
    }
    forEachRequiredFeature(features, [&](const char* name, VkBool32 supported) {
        checks.push_back({name, supported != VK_FALSE});
    });
    const auto& l = limits.v12;
    const auto& core = props.limits;
    constexpr VkSubgroupFeatureFlags kSubgroupOps =
        VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
    const std::array<detail::CapabilityCheck, 9> limitChecks{{
        {"maxPushConstantsSize >= 256", core.maxPushConstantsSize >= gpu::kPushConstantSize},
        {"maxSamplerAnisotropy >= 16", core.maxSamplerAnisotropy >= 16.0F},
        {"maxDescriptorSetUpdateAfterBindSampledImages",
         l.maxDescriptorSetUpdateAfterBindSampledImages >=
                 gpu::kMaxSampledTextures + gpu::kMaxTextures3D &&
             l.maxPerStageDescriptorUpdateAfterBindSampledImages >=
                 gpu::kMaxSampledTextures + gpu::kMaxTextures3D},
        {"maxDescriptorSetUpdateAfterBindSamplers",
         l.maxDescriptorSetUpdateAfterBindSamplers >= gpu::kMaxSamplers &&
             l.maxPerStageDescriptorUpdateAfterBindSamplers >= gpu::kMaxSamplers},
        {"maxDescriptorSetUpdateAfterBindStorageImages",
         l.maxDescriptorSetUpdateAfterBindStorageImages >=
                 (2 * gpu::kMaxStorageTextures) + gpu::kMaxTextures3D &&
             l.maxPerStageDescriptorUpdateAfterBindStorageImages >=
                 (2 * gpu::kMaxStorageTextures) + gpu::kMaxTextures3D},
        {"maxDescriptorSetUpdateAfterBindAccelerationStructures",
         limits.acceleration.maxDescriptorSetUpdateAfterBindAccelerationStructures >=
                 gpu::kMaxAccelerationStructures &&
             limits.acceleration.maxPerStageDescriptorUpdateAfterBindAccelerationStructures >=
                 gpu::kMaxAccelerationStructures},
        {"maxUpdateAfterBindDescriptorsInAllPools",
         l.maxUpdateAfterBindDescriptorsInAllPools >=
             gpu::kMaxSampledTextures + gpu::kMaxSamplers + (2 * gpu::kMaxStorageTextures) +
                 (2 * gpu::kMaxTextures3D) + gpu::kMaxAccelerationStructures},
        {"timestampComputeAndGraphics", core.timestampComputeAndGraphics != VK_FALSE},
        // gi_trace's firefly filter reduces over the subgroup (docs/rendering.md §5.2).
        {"compute subgroup ballot + arithmetic",
         (limits.v11.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
             (limits.v11.subgroupSupportedOperations & kSubgroupOps) == kSubgroupOps},
    }};
    checks.insert(checks.end(), limitChecks.begin(), limitChecks.end());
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

/// One entry per family with the queues of the engine and of frame generation.
[[nodiscard]] std::vector<VkDeviceQueueCreateInfo>
queueCreateInfos(std::uint32_t familyCount, const detail::QueueMapping& mapping,
                 const std::optional<detail::PresentQueues>& presentQueues) {
    static constexpr std::array<float, 16> kPriorities{1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F,
                                                       1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F,
                                                       1.0F, 1.0F, 1.0F, 1.0F};
    std::vector<VkDeviceQueueCreateInfo> infos;
    for (std::uint32_t family = 0; family < familyCount; ++family) {
        std::uint32_t used = detail::queuesUsedInFamily(mapping, family);
        if (presentQueues) {
            for (const auto& queue : {presentQueues->present, presentQueues->acquire}) {
                if (queue.family == family) {
                    used = std::max(used, queue.index + 1);
                }
            }
        }
        if (used > 0) {
            infos.push_back(VkDeviceQueueCreateInfo{
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = family,
                .queueCount = used,
                .pQueuePriorities = kPriorities.data(),
            });
        }
    }
    return infos;
}

} // namespace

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
        limits.core.pNext = &limits.v11;
        limits.v11.pNext = &limits.v12;
        limits.v12.pNext = &limits.acceleration;
        vkGetPhysicalDeviceProperties2(candidate, &limits.core);
        const VkPhysicalDeviceProperties& props = limits.core.properties;

        std::uint32_t extensionCount = 0;
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount,
                                             extensions.data());
        const bool khrFault = vk::hasExtension(extensions, VK_KHR_DEVICE_FAULT_EXTENSION_NAME);
        const bool extFault = vk::hasExtension(extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);

        const bool coopMatrixExtension =
            vk::hasExtension(extensions, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
        FeatureChain features;
        features.link(
            khrFault, extFault, coopMatrixExtension,
            vk::hasExtension(extensions, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME));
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
        adapter = AdapterInfo{
            .name = name,
            .vendorId = props.vendorID,
            .deviceId = props.deviceID,
            .apiVersion = props.apiVersion,
            .driverInfo = std::format("{} {}", static_cast<const char*>(limits.v12.driverName),
                                      static_cast<const char*>(limits.v12.driverInfo))};
        optional.deviceFault = khrDeviceFault || extDeviceFault;
        optional.memoryBudget = vk::hasExtension(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
#ifdef KAGAMI_HAS_NGX
        ngxExtensions = props.vendorID == 0x10de &&
                        vk::hasExtension(extensions, "VK_NVX_binary_import") &&
                        vk::hasExtension(extensions, "VK_NVX_image_view_handle") &&
                        vk::hasExtension(extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
#endif
#ifdef KAGAMI_HAS_FSR4
        fsr4Features = true;
        forEachFsr4Feature(features, [this](VkBool32 supported) {
            fsr4Features = fsr4Features && supported != VK_FALSE;
        });
#endif
        optional.calibratedTimestamps =
            vk::hasExtension(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) &&
            supportsCalibration(candidate);
        optional.bufferMarkers = vk::hasExtension(extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        optional.hdrMetadata =
            desc.presentation && vk::hasExtension(extensions, VK_EXT_HDR_METADATA_EXTENSION_NAME);
        optional.antiLag = desc.presentation && supportsAntiLag(candidate, extensions);
        optional.cooperativeMatrix =
            coopMatrixExtension && supportsCooperativeMatrix(candidate, features);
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

#ifdef KAGAMI_HAS_FSR4
    if (desc.presentation && fsr4Features) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): Vulkan proc pointer
        const auto presents = reinterpret_cast<PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR>(
            vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceWin32PresentationSupportKHR"));
        for (std::uint32_t family = 0; family < familyCount; ++family) {
            families[family].present =
                presents != nullptr && presents(physicalDevice, family) != VK_FALSE;
        }
        presentQueues = detail::selectPresentQueues(families, queueMapping);
    }
#endif

    const auto queueInfos = queueCreateInfos(familyCount, queueMapping, presentQueues);

    std::vector<const char*> extensions(kRequiredDeviceExtensions.begin(),
                                        kRequiredDeviceExtensions.end());
    if (desc.presentation) {
        extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    for (const auto& [enabled, name] :
         {std::pair{optional.hdrMetadata, VK_EXT_HDR_METADATA_EXTENSION_NAME},
          std::pair{optional.memoryBudget, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME},
          std::pair{optional.calibratedTimestamps, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME},
          std::pair{optional.bufferMarkers, VK_AMD_BUFFER_MARKER_EXTENSION_NAME},
          std::pair{optional.antiLag, VK_AMD_ANTI_LAG_EXTENSION_NAME}}) {
        if (enabled) {
            extensions.push_back(name);
        }
    }
    if (khrDeviceFault) {
        extensions.push_back(VK_KHR_DEVICE_FAULT_EXTENSION_NAME);
    } else if (extDeviceFault) {
        extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    }

    // Enable exactly what the engine relies on, not everything the device offers.
    FeatureChain enable;
    enable.link(khrDeviceFault, extDeviceFault, optional.cooperativeMatrix, fsr4Features);
    forEachRequiredFeature(enable, [](const char*, VkBool32& flag) { flag = VK_TRUE; });
    enable.faultKhr.deviceFault = khrDeviceFault ? VK_TRUE : VK_FALSE;
    enable.faultExt.deviceFault = extDeviceFault ? VK_TRUE : VK_FALSE;
    if (optional.cooperativeMatrix) {
        extensions.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
        enable.enableCooperativeMatrix();
    }
    enableVendorUpscalers(ngxExtensions, fsr4Features, enable, extensions);
#ifdef KAGAMI_HAS_XESS
    openXess(&enable.core, extensions);
#endif
    const VkPhysicalDeviceAntiLagFeaturesAMD antiLag{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD,
        .pNext = &enable.core,
        .antiLag = VK_TRUE,
    };
    const VkDeviceCreateInfo createInfo{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = optional.antiLag ? static_cast<const void*>(&antiLag) : &enable.core,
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

} // namespace kagami::rhi
