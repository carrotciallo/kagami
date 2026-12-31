// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private state of rhi::Device. Split across translation units by concern:
//   device.cpp            instance, Device lifecycle, teardown, metadata accessors, debug names
//   adapter.cpp           adapter capability checks, queue mapping, logical device, VMA
//   frame_submission.cpp  frame pools/timestamps, beginFrame, command lists, submit, wait
//   retirement.cpp        bindless set, SlotAllocator, deferred retirement
//   buffers_memory.cpp    budgets, buffers, memory blocks
//   textures_samplers.cpp textures, bindless image descriptors, samplers
//   pipelines.cpp         shader modules, compute/mesh pipelines, async creation, pipeline cache
//   acceleration.cpp      BLAS/TLAS objects and builds
//   swapchain.cpp         surfaces and swapchains
//   commands.cpp          CommandList recording
//   vendor_upscalers.cpp  what the optional upscalers share
//   ngx.cpp, dlss.cpp     NVIDIA NGX features (optional)
//   fsr4.cpp              AMD FSR 4 (optional)
//   fsr_frame_generation.cpp  AMD FSR frame generation (optional)
//   xess.cpp              Intel XeSS (optional)
//   oidn.cpp              Open Image Denoise 3 on Vulkan (optional)
//   diagnostics.cpp       validation layer config/callback, breadcrumbs, device-lost reports
//   conversions.cpp       enum translation and VkResult names

#include "queue_selection.hpp"
#include "vulkan.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/handle.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/rhi/device.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::rhi {

// --- Translation helpers (conversions.cpp) ------------------------------------------------------

namespace vk {
inline constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

#ifdef _WIN32
inline constexpr VkTimeDomainKHR kHostTimeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
inline constexpr VkTimeDomainKHR kHostTimeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif

[[nodiscard]] inline bool hasExtension(std::span<const VkExtensionProperties> extensions,
                                       std::string_view name) {
    return std::ranges::any_of(extensions, [name](const VkExtensionProperties& extension) {
        return name == static_cast<const char*>(extension.extensionName);
    });
}

[[nodiscard]] std::vector<VkLayerSettingEXT> validationSettings(ValidationMode mode);
VKAPI_ATTR VkBool32 VKAPI_CALL validationCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                  VkDebugUtilsMessageTypeFlagsEXT types,
                                                  const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                  void* userData);

[[nodiscard]] VkFormat toVk(Format format) noexcept;
[[nodiscard]] Format fromVk(VkFormat format) noexcept;
[[nodiscard]] VkPipelineStageFlags2 toVk(PipelineStage stages) noexcept;
[[nodiscard]] VkAccessFlags2 toVk(Access access) noexcept;
[[nodiscard]] VkImageLayout toVk(TextureLayout layout) noexcept;
[[nodiscard]] VkBufferUsageFlags toVk(BufferUsage usage) noexcept;
[[nodiscard]] VkImageUsageFlags toVk(TextureUsage usage) noexcept;
[[nodiscard]] VkFilter toVkFilter(Filter filter) noexcept;
[[nodiscard]] VkSamplerMipmapMode toVkMipmap(Filter filter) noexcept;
[[nodiscard]] VkSamplerAddressMode toVk(AddressMode mode) noexcept;
[[nodiscard]] VkCullModeFlags toVk(CullMode mode) noexcept;
[[nodiscard]] VkAttachmentLoadOp toVk(LoadOp op) noexcept;
[[nodiscard]] VkAttachmentStoreOp toVk(StoreOp op) noexcept;
[[nodiscard]] VkBuildAccelerationStructureFlagsKHR toVk(AccelerationStructureFlags flags) noexcept;
} // namespace vk

// --- Resource records ---------------------------------------------------------------------------

struct BufferRecord {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE; ///< Null for buffers placed in a memory block.
    std::uint64_t size = 0;
    std::uint64_t address = 0;
    std::byte* mapped = nullptr;
    MemoryCategory category = MemoryCategory::Geometry;
    std::uint64_t charged = 0;
    bool concurrent = false;
};

struct TextureRecord {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE; ///< Null for swapchain and placed images.
    bool placed = false;                       ///< Placed in a memory block (owns the image).
    Format format = Format::Undefined;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;
    std::uint32_t mipLevels = 1;
    bool volume = false; ///< 3D: slots come from the 3D allocators.
    VkImageLayout presentLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; ///< Of TextureLayout::Present.
    TextureUsage usage = TextureUsage::None;
    std::uint32_t sampledSlot = 0;
    std::uint32_t storageSlot = 0;
    MemoryCategory category = MemoryCategory::Textures;
    std::uint64_t charged = 0;
    bool concurrent = false;
};

/// The state of one optional upscaler (vendor_upscalers.cpp).
struct VendorFeature {
    platform::Extent input; ///< Empty until Device::prepareUpscaler().
    platform::Extent output;
    bool created = false; ///< Its library holds objects for it.
    bool failed = false;  ///< At these extents.
};

struct MemoryBlockRecord {
    VmaAllocation allocation = VK_NULL_HANDLE;
    std::uint64_t size = 0;
    MemoryCategory category = MemoryCategory::TransientTargets;
    std::uint64_t charged = 0;
};

struct SamplerRecord {
    VkSampler sampler = VK_NULL_HANDLE;
    std::uint32_t slot = 0;
};

/// Inputs of an asynchronous pipeline build, owned until the job finishes.
struct PipelineBuildJob {
    Device::Impl* device = nullptr;
    PipelineHandle handle;
    bool mesh = false;
    std::string debugName;
    std::array<std::vector<std::uint32_t>, 3> spirv; ///< compute | task, mesh, fragment
    std::array<std::string, 3> entryPoints;
    std::uint32_t requiredSubgroupSize = 0; ///< Compute only.
    std::vector<Format> colorFormats;
    std::vector<ColorBlend> colorBlend;
    MeshPipelineDesc meshDesc; ///< Spans rebound to the vectors above before building.
};

struct PipelineRecord {
    std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
    std::atomic<PipelineStatus> status{PipelineStatus::Pending};
    /// Written by the build job before `status` is released as Failed.
    Error error;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
    std::unique_ptr<JobCounter> counter;
    std::unique_ptr<PipelineBuildJob> job;
};

struct BlasGeometryShape {
    VkFormat vertexFormat = VK_FORMAT_UNDEFINED;
    VkIndexType indexType = VK_INDEX_TYPE_UINT32;
    std::uint32_t maxVertex = 0;
    std::uint32_t maxTriangles = 0;
    bool transformed = false;
};

struct AccelerationStructureRecord {
    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
    BufferHandle storage;
    std::uint64_t address = 0;
    bool topLevel = false;
    AccelerationStructureFlags flags = AccelerationStructureFlags::None;
    AccelerationStructureSizes sizes;
    std::uint32_t maxInstances = 0;
    std::vector<BlasGeometryShape> geometries;
    /// Query in Impl::compactionQueries for AllowCompaction BLASes; 0 = none.
    std::uint32_t compactionQuery = 0;
};

/// The entry points of a chain: Vulkan's, or those of the library that generates frames for it.
struct ChainFunctions {
    PFN_vkGetSwapchainImagesKHR getImages = nullptr;
    PFN_vkAcquireNextImageKHR acquire = nullptr;
    PFN_vkQueuePresentKHR present = nullptr;
    PFN_vkSetHdrMetadataEXT setHdrMetadata = nullptr;
};

struct FrameGenerator;

struct SwapchainRecord {
    SwapchainDesc desc;
    SwapchainInfo info;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    ChainFunctions functions;
    std::shared_ptr<FrameGenerator> generator; ///< Null unless SwapchainInfo::frameGeneration.
    std::vector<TextureHandle> images;
    std::vector<VkSemaphore> presentReady; ///< Per image: signaled by the rendering submit.
    std::array<VkSemaphore, kFramesInFlight> acquireReady{};
    VkSemaphore acquireSemaphore = VK_NULL_HANDLE; ///< The one signaled by the last acquire.
    std::uint32_t acquiredIndex = 0;
    bool acquired = false;  ///< An image is acquired and not yet submitted.
    bool submitted = false; ///< The acquired image's submission is waiting for present().
    bool outOfDate = false;
    /// Extent last passed by the client; the built extent may differ (clamped, or dictated by
    /// the surface), so rebuilds compare against this, not info.extent.
    platform::Extent requestedExtent;
    std::string debugName;
    SwapchainFault fault = SwapchainFault::None; ///< injectSwapchainFault(), consumed by a build.
    std::optional<HdrMetadata> hdrMetadata;      ///< setHdrMetadata(), applied to every chain.
};

// --- Frames and queues --------------------------------------------------------------------------

inline constexpr std::uint32_t kMaxPassesPerQueueFrame = 256;
inline constexpr std::uint32_t kMaxTimestampsPerQueueFrame = 256;
inline constexpr std::size_t kMaxPassNameLength = 47;
/// Live AllowCompaction BLASes at once (one compacted-size query each; slot 0 unused).
inline constexpr std::uint32_t kMaxCompactionQueries = 16384;

namespace detail {

/// Per-list scratch arrays for barrier and build recording. They keep their capacity across
/// frames (the list states live in a deque that is reused), so steady-state recording does not
/// touch the global heap (AGENTS.md §4.5).
struct CommandListScratch {
    std::vector<VkMemoryBarrier2> memoryBarriers;
    std::vector<VkBufferMemoryBarrier2> bufferBarriers;
    std::vector<VkImageMemoryBarrier2> imageBarriers;
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> buildRanges;
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> builds;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> buildRangePointers;
};

struct CommandListState {
    Device::Impl* device = nullptr;
    QueueType queue = QueueType::Graphics;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    std::uint64_t frame = 0; ///< Frame index of the current recording.
    bool open = false;
    bool inRendering = false;
    bool inPass = false;
    std::uint32_t passIndex = 0;
    std::array<bool, 2> globalSetBound{}; ///< graphics, compute bind points
    CommandListScratch scratch;
};

inline CommandListState& openCommandList(CommandListState* state, std::uint64_t frame) {
    KAGAMI_ASSERT(state != nullptr && state->open && state->frame == frame,
                  "recording into a submitted command list or one from an earlier frame");
    return *state;
}

} // namespace detail

struct PassName {
    std::array<char, kMaxPassNameLength + 1> text{};
    std::uint64_t frame = 0;
};

struct FrameQueueState {
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> commandBuffers;
    std::uint32_t commandBuffersUsed = 0;
    /// Stable addresses: CommandList points into this deque.
    std::deque<detail::CommandListState> lists;
    VkQueryPool queries = VK_NULL_HANDLE;
    std::uint32_t queriesUsed = 0;
    std::uint32_t passesUsed = 0;
    std::array<PassName, kMaxPassesPerQueueFrame> passNames{};
};

struct FrameState {
    std::array<FrameQueueState, kQueueTypeCount> queues;
    /// Timeline values that must complete before this slot is reused.
    std::array<std::uint64_t, kQueueTypeCount> fence{};
    std::uint64_t frame = 0;
};

struct QueueState {
    VkQueue queue = VK_NULL_HANDLE;
    QueueInfo info;
    VkSemaphore timeline = VK_NULL_HANDLE;
    std::uint64_t submitted = 0; ///< Last value signaled by a submission.
    std::uint64_t completed = 0; ///< Last value observed complete.
    std::vector<std::uint64_t> resolvedTimestamps;
    std::vector<std::uint64_t> queryScratch; ///< (value, availability) pairs, reused per frame.
};

struct RetiredBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE; ///< Null when placed in a memory block.
};

struct RetiredTexture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE; ///< Null when placed in a memory block.
    std::uint32_t sampledSlot = 0;
    std::uint32_t storageSlot = 0;
    bool volume = false;
};

struct RetiredMemoryBlock {
    VmaAllocation allocation = VK_NULL_HANDLE;
};

struct RetiredSampler {
    VkSampler sampler = VK_NULL_HANDLE;
    std::uint32_t slot = 0;
};

struct RetiredPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
};

struct RetiredAccelerationStructure {
    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
    std::uint32_t compactionQuery = 0;
};

using RetiredPayload = std::variant<RetiredBuffer, RetiredTexture, RetiredMemoryBlock,
                                    RetiredSampler, RetiredPipeline, RetiredAccelerationStructure>;

/// A Vulkan object (or bindless slot) whose destruction waits for in-flight GPU work.
struct RetiredObject {
    std::array<std::uint64_t, kQueueTypeCount> after{};
    RetiredPayload payload;
    MemoryCategory category = MemoryCategory::Geometry;
    std::uint64_t charged = 0;
};

/// Free list for one bindless array; slot 0 is reserved (shader_lib/bindless.hpp).
class SlotAllocator {
public:
    explicit SlotAllocator(std::uint32_t capacity) noexcept : capacity_(capacity) {}
    [[nodiscard]] std::optional<std::uint32_t> allocate();
    void release(std::uint32_t slot);

private:
    std::uint32_t capacity_;
    std::uint32_t next_ = 1;
    std::vector<std::uint32_t> free_;
};

struct ValidationSink {
    std::mutex mutex;
    std::vector<ValidationMessage> messages;
    std::size_t total = 0;
};

// --- Device::Impl -------------------------------------------------------------------------------

struct Device::Impl {
    Impl();
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // device.cpp, adapter.cpp, frame_submission.cpp, retirement.cpp
    Result<void> initialize(const DeviceDesc& desc);
    Result<void> createInstance();
    Result<void> selectAdapter();
    Result<void> createDevice();
    Result<void> createFrameResources();
    Result<void> createBindlessSet();
    void destroy();
    /// Destroys every object still owned by a handle pool (shutdown only).
    void destroyLiveObjects();
    /// Converts a failed call into an error, entering the device-lost state when needed.
    [[nodiscard]] Error fail(VkResult result, std::string_view what);
    [[nodiscard]] std::optional<Error> lostError() const;
    /// Host wait on several timelines, bounded by DeviceDesc::hangTimeoutNs (frame_submission.cpp).
    Result<void> waitTimelines(std::span<const VkSemaphore> semaphores,
                               std::span<const std::uint64_t> values, std::string_view what);
    void refreshCompleted();
    [[nodiscard]] std::array<std::uint64_t, kQueueTypeCount> retireFence() const;
    void retire(RetiredObject object, Retire when = Retire::AfterSubmitted);
    void collectRetired();
    void destroyRetired(RetiredObject& object);
    /// Reads the recycled slot's timestamps into queue.resolvedTimestamps and resets its pool.
    Result<void> resolveTimestamps(FrameQueueState& state, QueueState& queue);
    void setDebugName(VkObjectType type, std::uint64_t handle, std::string_view name) const;
    template <typename T>
    void setDebugName(VkObjectType type, T handle, std::string_view name) const {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): non-dispatchable Vk handle
        setDebugName(type, reinterpret_cast<std::uint64_t>(handle), name);
    }

    // buffers_memory.cpp, textures_samplers.cpp
    Result<BufferHandle> createBufferInternal(const BufferDesc& desc, VkBufferUsageFlags extraUsage,
                                              std::uint64_t alignment);
    [[nodiscard]] Result<void> validateTexture(const TextureDesc& textureDesc) const;
    /// Placement alignment of a buffer: 16 for device addresses, more for build scratch.
    [[nodiscard]] std::uint64_t bufferAlignment(BufferUsage usage) const;
    /// Creates the view and bindless slots of an image already in `record`, then registers it;
    /// destroys the image (and refunds its charge) on failure.
    Result<TextureHandle> finishTexture(TextureRecord& record, const TextureDesc& textureDesc);
    void writeTextureDescriptors(const TextureRecord& record);
    [[nodiscard]] const BufferRecord& buffer(BufferHandle handle) const;
    [[nodiscard]] const TextureRecord& texture(TextureHandle handle) const;
    Result<void> charge(MemoryCategory category, std::uint64_t bytes);
    void refund(MemoryCategory category, std::uint64_t bytes);

    // pipelines.cpp
    [[nodiscard]] std::unique_lock<std::mutex> lockPipelineBuild();
    Result<VkPipeline> buildComputePipeline(const ComputePipelineDesc& desc);
    Result<VkPipeline> buildMeshPipeline(const MeshPipelineDesc& desc);
    /// Frees the build jobs of async pipelines whose job has finished.
    void reapPipelineJobs();

    // pipeline_cache.cpp
    Result<void> loadPipelineCache();
    /// Called on the thread that built the pipeline.
    void countPipeline(const VkPipelineCreationFeedback& feedback);

    // swapchain.cpp
    /// Returns false, building nothing, while the surface has a zero extent (minimized).
    Result<bool> buildSwapchain(SwapchainRecord& record, platform::Extent extent);
    /// Replaces the chain of `record` by one that `info` describes.
    Result<void> createChain(SwapchainRecord& record, VkSwapchainCreateInfoKHR info,
                             DisplayEncoding encoding);
    /// The device must be idle.
    void destroyChain(SwapchainRecord& record);
    /// waitForPresents() for every swapchain, then vkDeviceWaitIdle().
    [[nodiscard]] VkResult waitDevice();
    void applyHdrMetadata(const SwapchainRecord& record) const;
    void destroySwapchainRecord(SwapchainRecord& record);
    void releaseSwapchainImages(SwapchainRecord& record);
    Result<void> createSwapchainImages(SwapchainRecord& record, VkSurfaceFormatKHR format,
                                       VkExtent2D size, VkImageUsageFlags usage, bool storage);

    // diagnostics.cpp
    Result<void> createBreadcrumbs();
    void resetBreadcrumbs(std::uint32_t frameSlot) const;
    void writeBreadcrumb(VkCommandBuffer commandBuffer, QueueType queue, std::uint32_t pass,
                         bool end) const;
    void collectBreadcrumbs(DeviceLostReport& report) const;
    void collectFaultInfo(DeviceLostReport& report) const;
    void enterDeviceLost(DeviceLostCause cause, const InjectedFault* injected);
    /// Waits for the submissions that used `frame` last.
    Result<void> waitForFrame(const FrameState& frame);
    void updateAntiLag(VkAntiLagStageAMD stage, std::uint64_t frame) const;
    [[nodiscard]] FrameState& currentFrame() { return frames[frameIndex % kFramesInFlight]; }

    DeviceDesc desc;
    std::string pipelineCachePath;

    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    bool debugUtils = false;
    bool ngxExtensions = false;
    bool fsr4Features = false; ///< The device can enable what the library's shaders use.
    bool validationEnabled = false;
    std::unique_ptr<ValidationSink> validation;
    /// Async pipelines whose build job (and its SPIR-V copies) is still owned by the record.
    std::vector<PipelineHandle> pendingPipelineJobs;
    std::string applicationName; ///< Owns the storage behind desc.applicationName.
    /// Reused by submit() so per-frame submissions do not allocate.
    std::vector<VkCommandBufferSubmitInfo> submitCommandBuffers;
    std::vector<VkSemaphoreSubmitInfo> submitWaits;

    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    struct NgxState;
    std::shared_ptr<NgxState> ngx; ///< Shared only because the type is incomplete here.
    void releaseNgx();
    struct Fsr4State;
    std::shared_ptr<Fsr4State> fsr4;
    struct FsrGenerationState;
    std::shared_ptr<FsrGenerationState> fsrGeneration;
    struct XessState;
    std::shared_ptr<XessState> xess; ///< Null if the build, GPU or driver has no XeSS.
    /// Loads XeSS before the device exists: adds what it needs to the feature chain and extensions.
    void openXess(void* features, std::vector<const char*>& extensions);
    struct OidnState;
    std::shared_ptr<OidnState> oidn;
    bool oidnFeatures = false; ///< The device enables what the kernels of OIDN use.
    std::array<VendorFeature, 5> vendorFeatures;
    [[nodiscard]] VendorFeature& vendorFeature(VendorUpscaler upscaler) {
        return vendorFeatures.at(static_cast<std::size_t>(upscaler));
    }
    void releaseUpscalers();
    VkPhysicalDeviceProperties2 properties{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationProperties{};
    /// A compacted-size query slot, creating the pool on first use (acceleration.cpp).
    [[nodiscard]] Result<std::uint32_t> allocateCompactionQuery();
    [[nodiscard]] std::uint64_t scratchAlignment() const noexcept {
        return std::max<std::uint64_t>(
            1, accelerationProperties.minAccelerationStructureScratchOffsetAlignment);
    }
    AdapterInfo adapter;
    OptionalFeatures optional;
    bool khrDeviceFault = false;
    bool extDeviceFault = false;
    detail::QueueMapping queueMapping{};
    std::optional<detail::PresentQueues> presentQueues; ///< Only where a library may need them.

    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    std::array<QueueState, kQueueTypeCount> queues{};

    VkDescriptorSetLayout bindlessLayout = VK_NULL_HANDLE;
    VkDescriptorPool bindlessPool = VK_NULL_HANDLE;
    VkDescriptorSet bindlessSet = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    bool pipelineCacheLoaded = false;              ///< From the file.
    std::atomic<bool> pipelineCacheChanged{false}; ///< Since it was loaded or saved.
    std::atomic<std::uint32_t> pipelinesBuilt{0};
    std::atomic<std::uint32_t> pipelineCacheHits{0};
    bool serializePipelineBuilds = false;
    std::mutex gpuAssistedPipelineMutex;
    SlotAllocator sampledSlots;
    SlotAllocator storageSlots;
    SlotAllocator sampledSlots3D;
    SlotAllocator storageSlots3D;
    SlotAllocator samplerSlots;
    /// Compacted-size queries, one per live AllowCompaction BLAS; created on first use.
    VkQueryPool compactionQueries = VK_NULL_HANDLE;
    SlotAllocator compactionSlots;

    std::array<FrameState, kFramesInFlight> frames{};
    std::uint64_t frameIndex = 0;
    std::uint64_t antiLagFrame = 0; ///< The last that waitForInput() told the driver about; 0: off.
    bool frameOpen = false;
    std::deque<RetiredObject> retired;

    std::array<std::uint64_t, kMemoryCategoryCount> memoryUsed{};
    std::array<std::uint64_t, kMemoryCategoryCount> memoryRetiring{};

    HandlePool<BufferRecord, BufferTag> buffers;
    HandlePool<TextureRecord, TextureTag> textures;
    HandlePool<SamplerRecord, SamplerTag> samplers;
    HandlePool<PipelineRecord, PipelineTag> pipelines;
    HandlePool<AccelerationStructureRecord, AccelerationStructureTag> accelerationStructures;
    HandlePool<SwapchainRecord, SwapchainTag> swapchains;
    HandlePool<MemoryBlockRecord, MemoryBlockTag> memoryBlocks;
    /// Distinct queue families used by the logical queues (for concurrent sharing).
    std::array<std::uint32_t, kQueueTypeCount> sharingFamilies{};
    std::uint32_t sharingFamilyCount = 0;
    /// The families `info` (of an image or a buffer) shares a concurrent resource with.
    template <typename CreateInfo>
    void share(CreateInfo& info, bool concurrent) const {
        if (concurrent && sharingFamilyCount > 1) {
            info.sharingMode = VK_SHARING_MODE_CONCURRENT;
            info.queueFamilyIndexCount = sharingFamilyCount;
            info.pQueueFamilyIndices = sharingFamilies.data();
        }
    }

    BufferHandle breadcrumbBuffer;
    std::span<std::uint32_t> breadcrumbs;
    std::unique_ptr<DeviceLostReport> lostReport;
};

} // namespace kagami::rhi
