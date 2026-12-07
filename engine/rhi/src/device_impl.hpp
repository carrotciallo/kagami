// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private state of rhi::Device. Split across translation units by concern:
//   device.cpp       instance, adapter selection, queues, frames, submission, retirement
//   resources.cpp    buffers, textures, samplers, bindless slots, memory budgets
//   pipelines.cpp    shader modules, compute/mesh pipelines, async creation, pipeline cache
//   acceleration.cpp BLAS/TLAS objects
//   swapchain.cpp    surfaces and swapchains
//   commands.cpp     CommandList recording
//   diagnostics.cpp  validation messages, breadcrumbs, device-lost reports
//   conversions.cpp  enum translation and VkResult names

#include "queue_selection.hpp"
#include "vulkan.hpp"

#include <kagami/core/handle.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/rhi/device.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace kagami::rhi {

// --- Translation helpers (conversions.cpp) ------------------------------------------------------

namespace vk {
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
[[nodiscard]] VkCompareOp toVk(CompareOp op) noexcept;
[[nodiscard]] VkCullModeFlags toVk(CullMode mode) noexcept;
[[nodiscard]] VkAttachmentLoadOp toVk(LoadOp op) noexcept;
[[nodiscard]] VkAttachmentStoreOp toVk(StoreOp op) noexcept;
[[nodiscard]] VkIndexType toVk(IndexType type) noexcept;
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
};

struct TextureRecord {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE; ///< Null for swapchain and placed images.
    bool placed = false;                       ///< Placed in a memory block (owns the image).
    Format format = Format::Undefined;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mipLevels = 1;
    TextureUsage usage = TextureUsage::None;
    std::uint32_t sampledSlot = 0;
    std::uint32_t storageSlot = 0;
    MemoryCategory category = MemoryCategory::Textures;
    std::uint64_t charged = 0;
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
    std::vector<Format> colorFormats;
    MeshPipelineDesc meshDesc; ///< Spans rebound to the vectors above before building.
};

struct PipelineRecord {
    std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
    std::atomic<PipelineStatus> status{PipelineStatus::Pending};
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
    std::unique_ptr<JobCounter> counter;
    std::unique_ptr<PipelineBuildJob> job;
};

struct BlasGeometryShape {
    VkFormat vertexFormat = VK_FORMAT_UNDEFINED;
    VkIndexType indexType = VK_INDEX_TYPE_UINT32;
    std::uint32_t maxVertex = 0;
    std::uint32_t maxTriangles = 0;
};

struct AccelerationStructureRecord {
    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
    BufferHandle storage;
    std::uint64_t address = 0;
    std::uint32_t slot = 0;
    bool topLevel = false;
    AccelerationStructureFlags flags = AccelerationStructureFlags::None;
    AccelerationStructureSizes sizes;
    std::uint32_t maxInstances = 0;
    std::vector<BlasGeometryShape> geometries;
};

struct SwapchainRecord {
    SwapchainDesc desc;
    SwapchainInfo info;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkSurfaceFormatKHR surfaceFormat{};
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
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
};

// --- Frames and queues --------------------------------------------------------------------------

inline constexpr std::uint32_t kMaxPassesPerQueueFrame = 256;
inline constexpr std::uint32_t kMaxTimestampsPerQueueFrame = 256;
inline constexpr std::size_t kMaxPassNameLength = 47;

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

/// A Vulkan object (or bindless slot) whose destruction waits for in-flight GPU work.
struct RetiredObject {
    enum class SlotKind : std::uint8_t { None, Sampled, Storage, Sampler, AccelerationStructure };
    std::array<std::uint64_t, kQueueTypeCount> after{};
    VkBuffer buffer = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    /// With an image or buffer: its dedicated allocation (null when placed). Alone: a memory
    /// block.
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
    std::array<SlotKind, 2> slotKinds{};
    std::array<std::uint32_t, 2> slots{};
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

    // device.cpp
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
    void refreshCompleted();
    [[nodiscard]] std::array<std::uint64_t, kQueueTypeCount> retireFence() const;
    void retire(RetiredObject object);
    void collectRetired(bool all);
    void destroyRetired(RetiredObject& object);
    void setDebugName(VkObjectType type, std::uint64_t handle, std::string_view name) const;
    template <typename T>
    void setDebugName(VkObjectType type, T handle, std::string_view name) const {
        // Non-dispatchable handles are 64-bit integers or pointers depending on the platform.
        setDebugName(type, reinterpret_cast<std::uint64_t>(handle), name); // NOLINT
    }

    // resources.cpp
    Result<BufferHandle> createBufferInternal(const BufferDesc& desc, VkBufferUsageFlags extraUsage,
                                              std::uint64_t alignment, bool concurrent = false);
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
    Result<VkPipeline> buildComputePipeline(const ComputePipelineDesc& desc);
    Result<VkPipeline> buildMeshPipeline(const MeshPipelineDesc& desc);
    Result<void> loadPipelineCache();

    // swapchain.cpp
    /// Returns false, building nothing, while the surface has a zero extent (minimized).
    Result<bool> buildSwapchain(SwapchainRecord& record, platform::Extent extent);
    /// Reads the recycled slot's timestamps into queue.resolvedTimestamps and resets its pool.
    Result<void> resolveTimestamps(FrameQueueState& state, QueueState& queue);
    /// Frees the build jobs of async pipelines whose job has finished.
    void reapPipelineJobs();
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
    void enterDeviceLost(const InjectedFault* injected);
    [[nodiscard]] FrameState& currentFrame() { return frames[frameIndex % kFramesInFlight]; }

    DeviceDesc desc;
    std::string pipelineCachePath;

    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    bool debugUtils = false;
    bool validationEnabled = false;
    std::unique_ptr<ValidationSink> validation;
    /// Async pipelines whose build job (and its SPIR-V copies) is still owned by the record.
    std::vector<PipelineHandle> pendingPipelineJobs;
    std::string applicationName; ///< Owns the storage behind desc.applicationName.
    /// Reused by submit() so per-frame submissions do not allocate.
    std::vector<VkCommandBufferSubmitInfo> submitCommandBuffers;
    std::vector<VkSemaphoreSubmitInfo> submitWaits;

    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties2 properties{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationProperties{};
    [[nodiscard]] std::uint64_t scratchAlignment() const noexcept {
        return std::max<std::uint64_t>(
            1, accelerationProperties.minAccelerationStructureScratchOffsetAlignment);
    }
    AdapterInfo adapter;
    OptionalFeatures optional;
    bool khrDeviceFault = false;
    bool extDeviceFault = false;
    detail::QueueMapping queueMapping{};

    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    std::array<QueueState, kQueueTypeCount> queues{};

    VkDescriptorSetLayout bindlessLayout = VK_NULL_HANDLE;
    VkDescriptorPool bindlessPool = VK_NULL_HANDLE;
    VkDescriptorSet bindlessSet = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    SlotAllocator sampledSlots;
    SlotAllocator storageSlots;
    SlotAllocator samplerSlots;
    SlotAllocator accelerationSlots;

    std::array<FrameState, kFramesInFlight> frames{};
    std::uint64_t frameIndex = 0;
    bool frameOpen = false;
    std::deque<RetiredObject> retired;

    std::array<std::uint64_t, kMemoryCategoryCount> memoryUsed{};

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

    BufferHandle breadcrumbBuffer;
    std::uint32_t* breadcrumbs = nullptr;
    std::unique_ptr<DeviceLostReport> lostReport;
};

} // namespace kagami::rhi
