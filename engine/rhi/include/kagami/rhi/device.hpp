// SPDX-License-Identifier: Apache-2.0
#pragma once

// The Vulkan 1.4 device (Charter §7). One Device owns the instance, the logical queues, the
// global bindless set, memory, pipelines and swapchains.
//
// Threading: every Device and CommandList member function must be called from one thread (the
// render thread). The only work done elsewhere is asynchronous pipeline creation, which runs on
// the core job system passed in DeviceDesc.
//
// Frame model (Charter §6.1): beginFrame() blocks until the frame recorded kFramesInFlight
// frames ago has finished on every queue, then recycles its command buffers, timestamp queries
// and breadcrumbs and destroys resources retired since. Destroy calls never wait: they retire
// the object once every queue has passed the work submitted before the call.

#include <kagami/core/error.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/rhi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami {
class JobSystem;
} // namespace kagami

namespace kagami::rhi {

class Device;

struct DeviceDesc {
    std::string_view applicationName = "Kagami";
    ValidationMode validation = ValidationMode::Off;
    /// Enable surface/swapchain support. Headless devices need no window system at all.
    bool presentation = false;
    /// Runs asynchronous pipeline creation. Without it, async creation completes inline.
    JobSystem* jobs = nullptr;
    /// VkPipelineCache file, written by savePipelineCache(). Loaded at creation, unless another
    /// driver wrote it or it is damaged.
    std::string_view pipelineCachePath;
    std::array<std::uint64_t, kMemoryCategoryCount> memoryBudgets = kDefaultMemoryBudgets;
    /// A GPU wait without a caller timeout that makes no progress for this long is treated as a
    /// hang and enters device lost. Some drivers never report VK_ERROR_DEVICE_LOST for a hung
    /// submission, so an unbounded wait would block forever.
    std::uint64_t hangTimeoutNs = 10'000'000'000;
};

struct AdapterInfo {
    std::string name;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t apiVersion = 0;
    std::string driverInfo;
    /// Pipeline compatibility identifier. Driver builds can share the same version string.
    std::array<std::uint8_t, 16> pipelineCacheUuid{};
};

/// Pipelines of a device, and how many of them came from its pipeline cache.
struct PipelineCacheStats {
    std::uint32_t built = 0;
    std::uint32_t hits = 0;
};

struct QueueInfo {
    std::uint32_t family = 0;
    std::uint32_t index = 0;
    /// False when the family reports timestampValidBits == 0 (Charter §7.2).
    bool timed = false;
};

/// Optional capabilities found on the selected device (Charter §1).
struct OptionalFeatures {
    bool memoryBudget = false;
    bool deviceFault = false;
    bool calibratedTimestamps = false;
    bool bufferMarkers = false;
    bool hdrMetadata = false;
    bool swapchainColorspace = false;
    /// VK_KHR_cooperative_matrix with a 16×16×16 fp16 shape (fp16 accumulator, subgroup scope)
    /// in compute shaders, a required subgroup size of 32, shaderFloat16, 16-bit storage and the
    /// Vulkan memory model at device scope; all are enabled together (RFC 0005 §4.4).
    bool cooperativeMatrix = false;
    bool antiLag = false; ///< VK_AMD_anti_lag, used by Device::waitForInput().
};

struct MemoryCategoryStats {
    std::uint64_t used = 0;
    std::uint64_t retiring = 0; ///< Of `used`: destroyed, refunded once the GPU is done with it.
    std::uint64_t budget = 0;
};

struct MemoryStats {
    std::array<MemoryCategoryStats, kMemoryCategoryCount> categories{};
    /// Driver-reported usage/budget of device-local heaps (VK_EXT_memory_budget when available,
    /// otherwise heap sizes).
    std::uint64_t deviceLocalUsage = 0;
    std::uint64_t deviceLocalBudget = 0;
};

struct ValidationMessage {
    bool error = false; ///< false: warning.
    std::string messageId;
    std::string text;
};

/// Breadcrumb state of one pass (Charter §7.6).
struct PassBreadcrumb {
    QueueType queue = QueueType::Graphics;
    std::uint64_t frame = 0;
    std::string name;
};

enum class DeviceLostCause : std::uint8_t {
    Driver,      ///< A Vulkan call returned VK_ERROR_DEVICE_LOST.
    Injected,    ///< injectDeviceLost().
    HangTimeout, ///< A wait exceeded DeviceDesc::hangTimeoutNs.
};

/// Written when the device is lost; also logged at Error level.
struct DeviceLostReport {
    DeviceLostCause cause = DeviceLostCause::Driver;
    /// Per queue that ran passes: the most recent pass whose end marker landed.
    std::vector<PassBreadcrumb> lastCompleted;
    /// Passes whose begin marker landed but whose end marker did not.
    std::vector<PassBreadcrumb> inFlight;
    /// VK_KHR/EXT_device_fault description and address records, when available.
    bool faultInfoAvailable = false;
    std::string faultDescription;
    std::vector<std::string> faultDetails;

    [[nodiscard]] std::string format() const;
};

/// A device timestamp and the host monotonic clock sampled together
/// (VK_KHR_calibrated_timestamps).
struct CalibratedTimestamp {
    std::uint64_t deviceTicks = 0;
    std::uint64_t hostNanoseconds = 0; ///< CLOCK_MONOTONIC on Linux, QPC on Windows.
};

/// Fault description used by injectDeviceLost() in place of driver fault info.
struct InjectedFault {
    std::string description;
    std::vector<std::string> details;
};

/// Where injectSwapchainFault() makes the next swapchain rebuild fail.
enum class SwapchainFault : std::uint8_t {
    None,
    /// vkCreateSwapchainKHR fails after retiring the old chain, as the driver may.
    CreateChain,
    /// The second image's view fails: one image is set up.
    AfterFirstImage,
    /// The last image's present semaphore fails: every image exists, one semaphore does not.
    BeforeLastSemaphore,
};

struct SwapchainDesc {
    platform::NativeWindowHandle window;
    platform::Extent extent;
    /// The best encoding to try; selection falls back along HDR10, scRGB, SDR (rendering.md §10.1).
    DisplayEncoding preferredEncoding = DisplayEncoding::Sdr;
    /// Use preferredEncoding or fail with Unsupported, without falling back.
    bool forceEncoding = false;
    bool vsync = true;
    /// Present a generated frame before each one that CommandList::prepareFrameGeneration() was
    /// recorded for. SwapchainInfo::frameGeneration tells the outcome.
    bool frameGeneration = false;
    std::uint32_t minImageCount = 3;
    std::string_view debugName;
};

struct SwapchainInfo {
    /// The encoding selected from SwapchainDesc::preferredEncoding (Charter §11.3).
    DisplayEncoding encoding = DisplayEncoding::Sdr;
    Format format = Format::Undefined;
    platform::Extent extent;
    std::uint32_t imageCount = 0;
    bool storageUsage = false; ///< Images also have a gStorageTextures slot.
    /// The images take the frame without its UI, and present() needs a setPresentOverlay().
    bool frameGeneration = false;
};

/// The UI of one frame, which its generated frame repeats (docs/rendering.md §7.10).
struct PresentOverlay {
    /// Reads gpu::EncodeParams: the encoded `hudless` with `ui` over it, encoded into `target`.
    PipelineHandle compose;
    TextureHandle ui; ///< Storage and TransferSrc usage, general layout. Invalid: no UI.
    float paperWhiteNits = 100.0F;
};

struct AcquiredImage {
    TextureHandle texture;
};

namespace detail {
struct CommandListState;
} // namespace detail

/// Upscalers from optional libraries of GPU vendors; each keeps its own history.
enum class VendorUpscaler : std::uint8_t { Dlss, DlssRayReconstruction, Fsr4, Xess };

/// Records commands for one queue within the current frame. Obtained from
/// Device::beginCommandList(); valid until it is submitted or the frame ends. Barriers follow
/// Vulkan synchronization2 semantics and are, outside tests, emitted by the render graph only
/// (Charter §8.1).
class CommandList {
public:
    CommandList() = default;

    [[nodiscard]] bool isValid() const noexcept { return state_ != nullptr; }
    [[nodiscard]] QueueType queue() const noexcept;

    void barrier(std::span<const GlobalBarrier> global, std::span<const BufferBarrier> buffers,
                 std::span<const TextureBarrier> textures);

    void copyBuffer(BufferHandle src, std::uint64_t srcOffset, BufferHandle dst,
                    std::uint64_t dstOffset, std::uint64_t size);
    /// Copies tightly packed texels into one mip level (layout TransferDst).
    void copyBufferToTexture(BufferHandle src, std::uint64_t srcOffset, TextureHandle dst,
                             std::uint32_t mip = 0);
    /// Copies tightly packed texels into a rectangle of one mip level (layout TransferDst).
    void copyBufferToTextureRegion(BufferHandle src, std::uint64_t srcOffset, TextureHandle dst,
                                   std::uint32_t mip, std::uint32_t x, std::uint32_t y,
                                   std::uint32_t width, std::uint32_t height);
    /// Copies one mip level (layout TransferSrc) into tightly packed texels.
    void copyTextureToBuffer(TextureHandle src, std::uint32_t mip, BufferHandle dst,
                             std::uint64_t dstOffset);
    /// Copies mip `srcMip` (layout TransferSrc) into mip `dstMip` (layout TransferDst) of another
    /// texture of the same format; both levels must have the same extent.
    void copyTexture(TextureHandle src, std::uint32_t srcMip, TextureHandle dst,
                     std::uint32_t dstMip);
    void fillBuffer(BufferHandle buffer, std::uint64_t offset, std::uint64_t size,
                    std::uint32_t value);

    void beginRendering(const RenderingDesc& desc);
    void endRendering();

    /// Binds the pipeline and, on first use in this list, the global bindless set. A pipeline
    /// that is not Ready yet is a programmer error: callers skip the pass instead (Charter §7.5).
    void bindPipeline(PipelineHandle pipeline);
    /// Writes up to gpu::kPushConstantSize bytes at offset 0, visible to every stage.
    void pushConstants(std::span<const std::byte> data);
    template <typename T>
    void pushConstants(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        pushConstants(std::span<const std::byte>(std::as_bytes(std::span<const T, 1>(&value, 1))));
    }

    /// Sets the cull mode of the bound pipeline, which needs MeshPipelineDesc::dynamicCullMode.
    void setCullMode(CullMode mode);

    void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z);
    /// Reads three uint32 group counts at `offset` (Indirect usage, Access::IndirectRead).
    void dispatchIndirect(BufferHandle args, std::uint64_t offset);

    /// What every vendor's temporal upscaler reads. Inputs: sampled, shader-read layout, valid in
    /// their first `extent` pixels. Output: storage and transfer destination, general layout.
    struct Upscale {
        TextureHandle color;    ///< Linear HDR, times `exposure`. `output` has the same scale.
        TextureHandle depth;    ///< Reversed and infinite: 1 at the near plane, 0 for the sky.
        TextureHandle motion;   ///< From this frame to the previous one, unjittered input pixels.
        TextureHandle reactive; ///< 1: ignore the history.
        TextureHandle output;
        platform::Extent extent;
        std::array<float, 2> jitter{}; ///< Input pixels, from a pixel's centre to its sample.
        float exposure = 1.0F;
        float nearPlane = 0.1F;   ///< Meters.
        float verticalFov = 1.0F; ///< Radians.
        bool reset = false;
    };
    /// After a Device::prepareUpscaler() that returned true for this frame. False leaves `output`
    /// undefined, and prepareUpscaler() returns false until the extents change. Record outside
    /// rendering; rebind state after it. Not for DlssRayReconstruction.
    [[nodiscard]] bool tryUpscale(VendorUpscaler upscaler, const Upscale& frame);

    /// The surfaces of a noisy `Upscale::color`. Textures like its inputs.
    struct ReconstructionGuides {
        TextureHandle diffuseAlbedo;
        TextureHandle specularAlbedo;
        TextureHandle normalRoughness; ///< World-space normal, linear roughness.
        std::array<float, 16> worldToView{};
        std::array<float, 16> viewToClip{};
    };
    /// Denoises and upscales; otherwise like tryUpscale(), with DlssRayReconstruction.
    [[nodiscard]] bool tryRayReconstruction(const Upscale& frame,
                                            const ReconstructionGuides& guides);

    struct FrameGeneration {
        TextureHandle depth;  ///< Like Upscale::depth.
        TextureHandle motion; ///< Like Upscale::motion.
        platform::Extent extent;
        std::array<float, 2> jitter{};   ///< Like Upscale::jitter.
        float nearPlane = 0.1F;          ///< Meters.
        float verticalFov = 1.0F;        ///< Radians.
        std::array<float, 3> position{}; ///< World space, like the axes.
        std::array<float, 3> right{};
        std::array<float, 3> up{};
        std::array<float, 3> forward{};
        bool reset = false; ///< The camera jumped.
    };
    /// Makes the next present() of `swapchain`, whose SwapchainInfo::frameGeneration must be set,
    /// also present a frame between the previous one and this one. Record outside rendering;
    /// rebind state after it.
    void prepareFrameGeneration(SwapchainHandle swapchain, const FrameGeneration& frame);

    void drawMeshTasks(std::uint32_t x, std::uint32_t y, std::uint32_t z);
    /// Issues min(count, maxDraws) draws. Each record is three uint32 task-group counts, packed
    /// back to back from `offset`; the count is a uint32 at `countOffset`. Both buffers need
    /// Indirect usage and Access::IndirectRead.
    void drawMeshTasksIndirectCount(BufferHandle args, std::uint64_t offset, BufferHandle count,
                                    std::uint64_t countOffset, std::uint32_t maxDraws);

    void buildBlas(AccelerationStructureHandle blas, std::span<const BlasTriangles> geometries,
                   BuildMode mode, BufferHandle scratch, std::uint64_t scratchOffset);
    /// Records one unordered batch. Each build needs its own BLAS storage and aligned,
    /// non-overlapping range of the shared scratch buffer. Synchronize dependent work separately.
    void buildBlas(std::span<const BlasBuild> builds, BufferHandle scratch);
    void buildTlas(AccelerationStructureHandle tlas, BufferHandle instances,
                   std::uint64_t instancesOffset, std::uint32_t instanceCount, BuildMode mode,
                   BufferHandle scratch, std::uint64_t scratchOffset);
    /// Records the compacted size of an AllowCompaction BLAS after its build (render graph:
    /// Access::AccelerationStructureBuildRead on the BLAS). Read it with Device::compactedSize().
    void writeCompactedSize(AccelerationStructureHandle blas);
    /// Copies `source` into `compacted` (Device::createCompactedBlas). Render graph:
    /// AccelerationStructureBuildRead on the source, AccelerationStructureWrite on the target.
    void compactBlas(AccelerationStructureHandle source, AccelerationStructureHandle compacted);

    /// Brackets a pass with a debug label and GPU breadcrumbs. Passes do not nest and must not
    /// span beginRendering()/endRendering().
    void beginPass(std::string_view name);
    void endPass();

    /// Writes a timestamp once all prior work reached `stage`. Returns the query index within
    /// this queue's frame, or nullopt if the queue is untimed or the frame's pool is full.
    std::optional<std::uint32_t> writeTimestamp(PipelineStage stage);

private:
    friend class Device;
    CommandList(detail::CommandListState* state, std::uint64_t frame) noexcept
        : state_(state), frame_(frame) {}
    detail::CommandListState* state_ = nullptr;
    /// Frame the list was begun in: its state slot is reused by later frames.
    std::uint64_t frame_ = 0;
};

struct SubmitDesc {
    QueueType queue = QueueType::Graphics;
    std::span<const CommandList> commandLists;
    /// Timeline points (on any queue) this submission waits for before any of its work.
    std::span<const SyncPoint> waits;
    /// When valid, waits for the swapchain's acquired image and makes it presentable.
    SwapchainHandle swapchain;
    /// Scope of the acquire wait only. Match the first swapchain layout barrier's source stage;
    /// direct submissions without a narrower dependency keep AllCommands.
    PipelineStage acquireWaitStage = PipelineStage::AllCommands;
};

class Device {
public:
    /// Fails with Unsupported, listing every missing feature per adapter, when no adapter meets
    /// the Charter §1 profile (Charter §7.1: refuse rather than degrade).
    [[nodiscard]] static Result<std::unique_ptr<Device>> create(const DeviceDesc& desc);

    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    [[nodiscard]] const AdapterInfo& adapter() const noexcept;
    [[nodiscard]] const OptionalFeatures& optionalFeatures() const noexcept;
    [[nodiscard]] QueueInfo queueInfo(QueueType queue) const noexcept;
    /// Nanoseconds per timestamp tick.
    [[nodiscard]] double timestampPeriod() const noexcept;
    /// Samples the device and host clocks together. Unsupported without
    /// OptionalFeatures::calibratedTimestamps. Device timestamps of all queues share the device
    /// time domain, so one calibration maps every queue.
    [[nodiscard]] Result<CalibratedTimestamp> calibrateTimestamps() const;
    /// Raw ticks written by CommandList::writeTimestamp() during the frame most recently
    /// recycled by beginFrame() (kFramesInFlight frames ago), indexed by query index. Pools are
    /// reset on the host (Charter §7.2).
    [[nodiscard]] std::span<const std::uint64_t> resolvedTimestamps(QueueType queue) const;

    // --- Frames and submission ---

    /// Call right before reading the input of the next frame of a window. Waits until its
    /// beginFrame() can start, so that the input does not age there. With
    /// OptionalFeatures::antiLag and `drainGpu` the driver waits longer, so that no frames queue up
    /// for the GPU: the CPU's part of a frame then delays the next one (docs/rendering.md §7.9).
    Result<void> waitForInput(bool drainGpu = true);
    Result<void> beginFrame();
    /// Index of the frame opened by the last beginFrame() (starts at 1).
    [[nodiscard]] std::uint64_t frameIndex() const noexcept;
    Result<CommandList> beginCommandList(QueueType queue);
    Result<SyncPoint> submit(const SubmitDesc& desc);
    /// Blocks until `point` completes. With `timeoutNs`, expiry returns a Timeout error. Without
    /// it, the wait is bounded by DeviceDesc::hangTimeoutNs and expiry enters device lost.
    Result<void> wait(SyncPoint point, std::optional<std::uint64_t> timeoutNs = std::nullopt);
    /// Drains every queue and retires everything pending. Not for use inside the frame loop.
    Result<void> waitIdle();

    /// Whether this build, GPU and driver run `upscaler`. The first call loads its library.
    [[nodiscard]] bool upscalerAvailable(VendorUpscaler upscaler);
    /// Before recording a frame with `upscaler`: the largest input and the output extent. Other
    /// extents than before drain the device and restart the history. False where the upscaler is
    /// not available or failed at these extents.
    [[nodiscard]] Result<bool> prepareUpscaler(VendorUpscaler upscaler, platform::Extent input,
                                               platform::Extent output);
    /// Drains the device and frees what `upscaler` holds. No-op without it.
    [[nodiscard]] Result<void> releaseUpscaler(VendorUpscaler upscaler);

    // --- Resources ---

    Result<BufferHandle> createBuffer(const BufferDesc& desc);
    /// A device-local buffer placed in a memory block; not charged to its own category.
    Result<BufferHandle> createBuffer(const BufferDesc& desc, const MemoryPlacement& placement);
    void destroyBuffer(BufferHandle handle, Retire when = Retire::AfterSubmitted);
    [[nodiscard]] std::uint64_t bufferAddress(BufferHandle handle) const;
    /// Whether it was created with BufferDesc::concurrent or TextureDesc::concurrent.
    [[nodiscard]] bool concurrent(BufferHandle handle) const;
    [[nodiscard]] bool concurrent(TextureHandle handle) const;
    /// Mapped bytes of an Upload or Readback buffer; empty for Device buffers.
    [[nodiscard]] std::span<std::byte> mappedBytes(BufferHandle handle) const;

    Result<TextureHandle> createTexture(const TextureDesc& desc);
    /// A texture placed in a memory block; not charged to its own category.
    Result<TextureHandle> createTexture(const TextureDesc& desc, const MemoryPlacement& placement);
    void destroyTexture(TextureHandle handle, Retire when = Retire::AfterSubmitted);
    /// Bindless slots; 0 when the texture lacks Sampled / Storage usage. The storage slot indexes
    /// gStorageTexturesUint for integer formats and gStorageTextures otherwise.
    [[nodiscard]] std::uint32_t sampledIndex(TextureHandle handle) const;
    [[nodiscard]] std::uint32_t storageIndex(TextureHandle handle) const;

    Result<SamplerHandle> createSampler(const SamplerDesc& desc);
    void destroySampler(SamplerHandle handle);
    [[nodiscard]] std::uint32_t samplerIndex(SamplerHandle handle) const;

    [[nodiscard]] MemoryStats memoryStats() const;

    /// Requirements of a resource placed with MemoryPlacement (no resource is created).
    [[nodiscard]] Result<MemoryRequirements> memoryRequirements(const TextureDesc& desc) const;
    [[nodiscard]] Result<MemoryRequirements> memoryRequirements(const BufferDesc& desc) const;
    /// Buffers and optimal-tiling textures sharing a memory block must not share a page of this
    /// size (VkPhysicalDeviceLimits::bufferImageGranularity).
    [[nodiscard]] std::uint64_t bufferImageGranularity() const noexcept;
    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& desc);
    /// Deferred like other resources; resources placed in the block must be destroyed first.
    void destroyMemoryBlock(MemoryBlockHandle handle);

    // --- Pipelines ---

    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& desc);
    Result<PipelineHandle> createMeshPipeline(const MeshPipelineDesc& desc);
    /// Returns immediately; the pipeline is compiled on the job system (Charter §7.5). The
    /// descriptor's spans are copied before returning.
    Result<PipelineHandle> createComputePipelineAsync(const ComputePipelineDesc& desc);
    Result<PipelineHandle> createMeshPipelineAsync(const MeshPipelineDesc& desc);
    [[nodiscard]] PipelineStatus pipelineStatus(PipelineHandle handle) const;
    /// Blocks until the pipeline is built, running queued jobs meanwhile; returns the build error
    /// if it failed. Owning thread only.
    [[nodiscard]] Result<void> waitPipeline(PipelineHandle handle);
    /// Waits for a pending asynchronous build, then retires the pipeline.
    void destroyPipeline(PipelineHandle handle);
    /// Writes DeviceDesc::pipelineCachePath if pipelines were built since that are not in the file.
    /// Takes tens of milliseconds.
    Result<void> savePipelineCache();
    [[nodiscard]] PipelineCacheStats pipelineCacheStats() const noexcept;

    // --- Acceleration structures ---

    Result<AccelerationStructureHandle> createBlas(const BlasDesc& desc);
    /// The sizes createBlas(desc) would report, without creating anything.
    [[nodiscard]] Result<AccelerationStructureSizes> blasSizes(const BlasDesc& desc) const;
    Result<AccelerationStructureHandle> createTlas(const TlasDesc& desc);
    /// An empty BLAS of `compactedSize` bytes with the source's geometry layout and flags (minus
    /// AllowCompaction), to receive CommandList::compactBlas(source, result).
    Result<AccelerationStructureHandle> createCompactedBlas(AccelerationStructureHandle source,
                                                            std::uint64_t compactedSize,
                                                            std::string_view debugName = {});
    /// The size CommandList::writeCompactedSize() recorded, once the GPU has written it;
    /// nullopt before that.
    [[nodiscard]] std::optional<std::uint64_t>
    compactedSize(AccelerationStructureHandle blas) const;
    void destroyAccelerationStructure(AccelerationStructureHandle handle);
    [[nodiscard]] AccelerationStructureSizes
    accelerationStructureSizes(AccelerationStructureHandle handle) const;
    [[nodiscard]] std::uint64_t
    accelerationStructureAddress(AccelerationStructureHandle handle) const;
    /// Alignment of `scratchOffset` in buildBlas()/buildTlas(); scratch buffers created with
    /// BufferUsage::AccelerationStructureScratch already start at this alignment.
    [[nodiscard]] std::uint64_t accelerationStructureScratchAlignment() const noexcept;

    // --- Presentation ---

    /// Whether this build, GPU and driver can generate frames. The first call loads the library.
    [[nodiscard]] bool frameGenerationAvailable();
    Result<SwapchainHandle> createSwapchain(const SwapchainDesc& desc);
    void destroySwapchain(SwapchainHandle handle);
    [[nodiscard]] SwapchainInfo swapchainInfo(SwapchainHandle handle) const;
    /// Acquires the next image, recreating the swapchain first when `extent` changed or the
    /// surface went out of date. Returns nullopt when nothing can be presented (zero extent);
    /// the caller skips presentation for this frame.
    Result<std::optional<AcquiredImage>> acquireNextImage(SwapchainHandle handle,
                                                          platform::Extent extent);
    /// Before every present() of a swapchain whose SwapchainInfo::frameGeneration is set.
    void setPresentOverlay(SwapchainHandle handle, const PresentOverlay& overlay);
    /// Abandons an acquired image that was never submitted (e.g. after a frame-build error),
    /// marking the swapchain out of date so the next acquireNextImage() rebuilds cleanly.
    void abandonAcquiredImage(SwapchainHandle handle);
    /// Presents the acquired image on the graphics queue after the submission that named it.
    Result<void> present(SwapchainHandle handle);
    /// Describes the content to the display, a hint: it reaches the display while the swapchain is
    /// HDR10 and OptionalFeatures::hdrMetadata is set, also after rebuilds. Cheap when unchanged,
    /// so it can follow the display transform every frame.
    void setHdrMetadata(SwapchainHandle handle, const HdrMetadata& metadata);

    // --- Diagnostics ---

    /// Validation-layer errors and warnings received so far (Info/Verbose are ignored).
    [[nodiscard]] std::size_t validationMessageCount() const;
    [[nodiscard]] std::vector<ValidationMessage> takeValidationMessages();

    /// Non-null once the device is lost.
    [[nodiscard]] const DeviceLostReport* deviceLostReport() const noexcept;
    /// Fault injection for tests (AGENTS.md §4.3): marks the device lost as if the driver had
    /// returned VK_ERROR_DEVICE_LOST, builds the report from the real breadcrumb buffer and
    /// `fault`, and makes every later fallible call fail with DeviceLost.
    void injectDeviceLost(const InjectedFault& fault);
    /// Fault injection for tests: the next rebuild of `swapchain` fails at `fault` with
    /// OutOfMemory, once. The swapchain stays unacquirable until a later rebuild succeeds.
    void injectSwapchainFault(SwapchainHandle swapchain, SwapchainFault fault);
    /// For tests: the next present() of `swapchain` with a generated frame also copies that frame
    /// and the rendered one after it, as displayed. Tightly packed, valid after waitIdle().
    void captureGeneration(SwapchainHandle swapchain, BufferHandle generated,
                           BufferHandle rendered);

    struct Impl;

private:
    explicit Device(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::rhi
