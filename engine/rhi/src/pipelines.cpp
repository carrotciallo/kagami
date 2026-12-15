// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace kagami::rhi {
namespace {

/// A shader module destroyed at scope exit; pipelines keep no reference to it.
class ShaderModule {
public:
    ShaderModule(VkDevice device, std::span<const std::uint32_t> spirv) : device_(device) {
        const VkShaderModuleCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = spirv.size_bytes(),
            .pCode = spirv.data(),
        };
        result_ = vkCreateShaderModule(device, &info, nullptr, &module_);
    }
    ShaderModule(const ShaderModule&) = delete;
    ShaderModule& operator=(const ShaderModule&) = delete;
    ShaderModule(ShaderModule&&) = delete;
    ShaderModule& operator=(ShaderModule&&) = delete;
    ~ShaderModule() { vkDestroyShaderModule(device_, module_, nullptr); }

    [[nodiscard]] VkResult result() const noexcept { return result_; }
    [[nodiscard]] VkShaderModule get() const noexcept { return module_; }

private:
    VkDevice device_;
    VkShaderModule module_ = VK_NULL_HANDLE;
    VkResult result_ = VK_SUCCESS;
};

void runPipelineJob(void* data);

constexpr auto kWriteAllComponents = VkColorComponentFlags{VK_COLOR_COMPONENT_R_BIT} |
                                     VkColorComponentFlags{VK_COLOR_COMPONENT_G_BIT} |
                                     VkColorComponentFlags{VK_COLOR_COMPONENT_B_BIT} |
                                     VkColorComponentFlags{VK_COLOR_COMPONENT_A_BIT};

[[nodiscard]] VkPipelineColorBlendAttachmentState blendState(ColorBlend mode) noexcept {
    VkPipelineColorBlendAttachmentState state{.colorWriteMask = kWriteAllComponents};
    switch (mode) {
    case ColorBlend::Replace:
        return state;
    case ColorBlend::PremultipliedOver:
        state.blendEnable = VK_TRUE;
        state.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        state.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        state.colorBlendOp = VK_BLEND_OP_ADD;
        state.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        state.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        state.alphaBlendOp = VK_BLEND_OP_ADD;
        return state;
    case ColorBlend::Max:
        state.blendEnable = VK_TRUE;
        state.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        state.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        state.colorBlendOp = VK_BLEND_OP_MAX;
        state.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        state.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        state.alphaBlendOp = VK_BLEND_OP_MAX;
        return state;
    }
    return state;
}

} // namespace

Result<void> Device::Impl::loadPipelineCache() {
    std::vector<std::byte> initial;
    if (!pipelineCachePath.empty()) {
        if (auto bytes = platform::readFile(pipelineCachePath)) {
            initial = std::move(*bytes);
        }
    }
    // Vulkan validates the header (vendor, device, pipelineCacheUUID) and ignores stale data.
    const VkPipelineCacheCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = initial.size(),
        .pInitialData = initial.empty() ? nullptr : initial.data(),
    };
    if (const VkResult result = vkCreatePipelineCache(device, &info, nullptr, &pipelineCache);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreatePipelineCache"));
    }
    return {};
}

Result<void> Device::savePipelineCache() {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (d.pipelineCachePath.empty()) {
        return makeError(ErrorCode::InvalidArgument, "no pipeline cache path configured");
    }
    std::size_t size = 0;
    if (const VkResult result = vkGetPipelineCacheData(d.device, d.pipelineCache, &size, nullptr);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkGetPipelineCacheData"));
    }
    std::vector<std::byte> data(size);
    if (const VkResult result =
            vkGetPipelineCacheData(d.device, d.pipelineCache, &size, data.data());
        result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return std::unexpected(d.fail(result, "vkGetPipelineCacheData"));
    }
    data.resize(size);
    if (const auto written = platform::writeFileAtomic(d.pipelineCachePath, data); !written) {
        return makeError(ErrorCode::Io,
                         std::format("cannot write pipeline cache '{}'", d.pipelineCachePath));
    }
    return {};
}

std::unique_lock<std::mutex> Device::Impl::lockPipelineBuild() {
    // Driver compilation of instrumented shaders can use several GiB per pipeline (#44).
    std::unique_lock lock(gpuAssistedPipelineMutex, std::defer_lock);
    if (serializePipelineBuilds) {
        lock.lock();
    }
    return lock;
}

Result<VkPipeline> Device::Impl::buildComputePipeline(const ComputePipelineDesc& pipelineDesc) {
    if (pipelineDesc.compute.spirv.empty()) {
        return makeError(ErrorCode::InvalidArgument, "compute pipeline without SPIR-V");
    }
    const auto buildLock = lockPipelineBuild();
    const ShaderModule module(device, pipelineDesc.compute.spirv);
    if (module.result() != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(module.result(), "vkCreateShaderModule"));
    }
    const std::string entry(pipelineDesc.compute.entryPoint);
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroupSize{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = pipelineDesc.requiredSubgroupSize};
    const bool fixedSubgroup = pipelineDesc.requiredSubgroupSize != 0;
    VkPipelineShaderStageCreateFlags stageFlags = 0;
    if (fixedSubgroup) {
        stageFlags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
    }
    const VkComputePipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .pNext = fixedSubgroup ? &subgroupSize : nullptr,
                  .flags = stageFlags,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = module.get(),
                  .pName = entry.c_str()},
        .layout = pipelineLayout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult result =
            vkCreateComputePipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreateComputePipelines"));
    }
    setDebugName(VK_OBJECT_TYPE_PIPELINE, pipeline, pipelineDesc.debugName);
    return pipeline;
}

Result<VkPipeline> Device::Impl::buildMeshPipeline(const MeshPipelineDesc& pipelineDesc) {
    const auto buildLock = lockPipelineBuild();
    if (pipelineDesc.colorFormats.size() > kMaxColorAttachments) {
        return makeError(ErrorCode::InvalidArgument, "too many color attachments");
    }
    if (pipelineDesc.mesh.spirv.empty() || pipelineDesc.fragment.spirv.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh pipeline without mesh or fragment SPIR-V");
    }
    const bool hasTask = !pipelineDesc.task.spirv.empty();
    std::optional<ShaderModule> task;
    if (hasTask) {
        task.emplace(device, pipelineDesc.task.spirv);
    }
    const ShaderModule mesh(device, pipelineDesc.mesh.spirv);
    const ShaderModule fragment(device, pipelineDesc.fragment.spirv);
    for (const ShaderModule* module : {hasTask ? &*task : &mesh, &mesh, &fragment}) {
        if (module->result() != VK_SUCCESS) {
            return std::unexpected(vk::makeVkError(module->result(), "vkCreateShaderModule"));
        }
    }
    const std::string taskEntry(pipelineDesc.task.entryPoint);
    const std::string meshEntry(pipelineDesc.mesh.entryPoint);
    const std::string fragmentEntry(pipelineDesc.fragment.entryPoint);

    std::vector<VkPipelineShaderStageCreateInfo> stages;
    if (hasTask) {
        stages.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          .stage = VK_SHADER_STAGE_TASK_BIT_EXT,
                          .module = task->get(),
                          .pName = taskEntry.c_str()});
    }
    stages.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_MESH_BIT_EXT,
                      .module = mesh.get(),
                      .pName = meshEntry.c_str()});
    stages.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                      .module = fragment.get(),
                      .pName = fragmentEntry.c_str()});

    std::array<VkFormat, kMaxColorAttachments> colorFormats{};
    std::array<VkPipelineColorBlendAttachmentState, kMaxColorAttachments> blend{};
    const auto colorCount = static_cast<std::uint32_t>(pipelineDesc.colorFormats.size());
    KAGAMI_ASSERT(pipelineDesc.colorBlend.empty() || pipelineDesc.colorBlend.size() == colorCount,
                  "MeshPipelineDesc::colorBlend needs one entry per color attachment");
    for (std::uint32_t i = 0; i < colorCount; ++i) {
        colorFormats[i] = vk::toVk(pipelineDesc.colorFormats[i]);
        blend[i] = blendState(pipelineDesc.colorBlend.empty() ? ColorBlend::Replace
                                                              : pipelineDesc.colorBlend[i]);
    }
    const VkPipelineRenderingCreateInfo rendering{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = colorCount,
        .pColorAttachmentFormats = colorFormats.data(),
        .depthAttachmentFormat = vk::toVk(pipelineDesc.depthFormat),
    };
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = vk::toVk(pipelineDesc.cullMode),
        .frontFace = pipelineDesc.frontFaceCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                            : VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0F,
    };
    const VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    const VkPipelineDepthStencilStateCreateInfo depth{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = pipelineDesc.depthTest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = pipelineDesc.depthWrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk::toVk(pipelineDesc.depthCompare),
    };
    const VkPipelineColorBlendStateCreateInfo colorBlend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = colorCount,
        .pAttachments = blend.data(),
    };
    // Vulkan 1.3 core: VK_DYNAMIC_STATE_CULL_MODE needs no extension or feature.
    const std::array<VkDynamicState, 3> dynamicStates{
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE};
    const VkPipelineDynamicStateCreateInfo dynamic{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = pipelineDesc.dynamicCullMode ? 3U : 2U,
        .pDynamicStates = dynamicStates.data(),
    };
    const VkGraphicsPipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering,
        .stageCount = static_cast<std::uint32_t>(stages.size()),
        .pStages = stages.data(),
        .pViewportState = &viewport,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &depth,
        .pColorBlendState = &colorBlend,
        .pDynamicState = &dynamic,
        .layout = pipelineLayout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult result =
            vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreateGraphicsPipelines"));
    }
    setDebugName(VK_OBJECT_TYPE_PIPELINE, pipeline, pipelineDesc.debugName);
    return pipeline;
}

namespace {

void runPipelineJob(void* data) {
    auto* job = static_cast<PipelineBuildJob*>(data);
    Device::Impl& d = *job->device;
    Result<VkPipeline> pipeline = VK_NULL_HANDLE;
    if (job->mesh) {
        MeshPipelineDesc desc = job->meshDesc;
        desc.task = ShaderStage{job->spirv[0], job->entryPoints[0]};
        desc.mesh = ShaderStage{job->spirv[1], job->entryPoints[1]};
        desc.fragment = ShaderStage{job->spirv[2], job->entryPoints[2]};
        desc.colorFormats = job->colorFormats;
        desc.colorBlend = job->colorBlend;
        desc.debugName = job->debugName;
        pipeline = d.buildMeshPipeline(desc);
    } else {
        pipeline = d.buildComputePipeline(
            ComputePipelineDesc{.compute = ShaderStage{job->spirv[0], job->entryPoints[0]},
                                .debugName = job->debugName,
                                .requiredSubgroupSize = job->requiredSubgroupSize});
    }
    // The record outlives the job: destroyPipeline() and ~Impl wait for the counter first.
    PipelineRecord* record = d.pipelines.get(job->handle);
    if (pipeline) {
        record->pipeline.store(*pipeline, std::memory_order_release);
        record->status.store(PipelineStatus::Ready, std::memory_order_release);
    } else {
        logError("rhi: pipeline '{}' failed: {}", job->debugName, pipeline.error().message);
        record->error = Error{
            .code = pipeline.error().code,
            .message = std::format("pipeline '{}': {}", job->debugName, pipeline.error().message)};
        record->status.store(PipelineStatus::Failed, std::memory_order_release);
    }
}

std::unique_ptr<PipelineBuildJob> makeJob(Device::Impl& device, std::string_view debugName) {
    auto job = std::make_unique<PipelineBuildJob>();
    job->device = &device;
    job->debugName = std::string(debugName);
    return job;
}

void copyStage(PipelineBuildJob& job, std::size_t index, const ShaderStage& stage) {
    job.spirv[index].assign(stage.spirv.begin(), stage.spirv.end());
    job.entryPoints[index] = std::string(stage.entryPoint);
}

Result<PipelineHandle> launch(Device::Impl& d, std::unique_ptr<PipelineBuildJob> job,
                              VkPipelineBindPoint bindPoint) {
    auto handle = d.pipelines.emplace();
    if (!handle) {
        return handle;
    }
    PipelineRecord& record = *d.pipelines.get(*handle);
    record.bindPoint = bindPoint;
    job->handle = *handle;
    record.job = std::move(job);
    if (d.desc.jobs == nullptr) {
        runPipelineJob(record.job.get());
        record.job.reset();
        return handle;
    }
    record.counter = std::make_unique<JobCounter>();
    const Job work{.function = runPipelineJob, .userData = record.job.get()};
    d.desc.jobs->submit(std::span<const Job>(&work, 1), *record.counter);
    d.pendingPipelineJobs.push_back(*handle);
    return handle;
}

Result<PipelineHandle> storeReady(Device::Impl& d, Result<VkPipeline> pipeline,
                                  VkPipelineBindPoint bindPoint) {
    if (!pipeline) {
        // Builds also run on job workers, so they only report errors; the device-lost
        // transition happens here, on the owning thread.
        if (pipeline.error().code == ErrorCode::DeviceLost) {
            return std::unexpected(d.fail(VK_ERROR_DEVICE_LOST, pipeline.error().message));
        }
        return std::unexpected(pipeline.error());
    }
    auto handle = d.pipelines.emplace();
    if (!handle) {
        vkDestroyPipeline(d.device, *pipeline, nullptr);
        return handle;
    }
    PipelineRecord& record = *d.pipelines.get(*handle);
    record.bindPoint = bindPoint;
    record.pipeline.store(*pipeline);
    record.status.store(PipelineStatus::Ready);
    return handle;
}

} // namespace

Result<PipelineHandle> Device::createComputePipeline(const ComputePipelineDesc& desc) {
    if (auto lost = impl_->lostError()) {
        return std::unexpected(*lost);
    }
    return storeReady(*impl_, impl_->buildComputePipeline(desc), VK_PIPELINE_BIND_POINT_COMPUTE);
}

Result<PipelineHandle> Device::createMeshPipeline(const MeshPipelineDesc& desc) {
    if (auto lost = impl_->lostError()) {
        return std::unexpected(*lost);
    }
    return storeReady(*impl_, impl_->buildMeshPipeline(desc), VK_PIPELINE_BIND_POINT_GRAPHICS);
}

Result<PipelineHandle> Device::createComputePipelineAsync(const ComputePipelineDesc& desc) {
    if (auto lost = impl_->lostError()) {
        return std::unexpected(*lost);
    }
    auto job = makeJob(*impl_, desc.debugName);
    copyStage(*job, 0, desc.compute);
    job->requiredSubgroupSize = desc.requiredSubgroupSize;
    return launch(*impl_, std::move(job), VK_PIPELINE_BIND_POINT_COMPUTE);
}

Result<PipelineHandle> Device::createMeshPipelineAsync(const MeshPipelineDesc& desc) {
    if (auto lost = impl_->lostError()) {
        return std::unexpected(*lost);
    }
    auto job = makeJob(*impl_, desc.debugName);
    job->mesh = true;
    copyStage(*job, 0, desc.task);
    copyStage(*job, 1, desc.mesh);
    copyStage(*job, 2, desc.fragment);
    job->colorFormats.assign(desc.colorFormats.begin(), desc.colorFormats.end());
    job->colorBlend.assign(desc.colorBlend.begin(), desc.colorBlend.end());
    job->meshDesc = desc;
    return launch(*impl_, std::move(job), VK_PIPELINE_BIND_POINT_GRAPHICS);
}

void Device::Impl::reapPipelineJobs() {
    std::erase_if(pendingPipelineJobs, [&](PipelineHandle handle) {
        PipelineRecord* record = pipelines.get(handle);
        if (record == nullptr) {
            return true; // Destroyed; destroyPipeline() waited for the job.
        }
        if (record->counter && !record->counter->isDone()) {
            return false;
        }
        record->job.reset();
        record->counter.reset();
        return true;
    });
}

PipelineStatus Device::pipelineStatus(PipelineHandle handle) const {
    const PipelineRecord* record = impl_->pipelines.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid PipelineHandle");
    return record->status.load(std::memory_order_acquire);
}

Result<void> Device::waitPipeline(PipelineHandle handle) {
    Impl& d = *impl_;
    const PipelineRecord* record = d.pipelines.get(handle);
    KAGAMI_ASSERT(record != nullptr, "stale or invalid PipelineHandle");
    if (record->counter) {
        d.desc.jobs->wait(*record->counter);
    }
    const PipelineStatus status = record->status.load(std::memory_order_acquire);
    KAGAMI_ASSERT(status != PipelineStatus::Pending, "pipeline build finished without a status");
    if (status == PipelineStatus::Ready) {
        return {};
    }
    // Builds run on job workers and only report errors; the device-lost transition happens
    // here, on the owning thread.
    if (record->error.code == ErrorCode::DeviceLost) {
        return std::unexpected(d.fail(VK_ERROR_DEVICE_LOST, record->error.message));
    }
    return std::unexpected(record->error);
}

void Device::destroyPipeline(PipelineHandle handle) {
    Impl& d = *impl_;
    PipelineRecord* record = d.pipelines.get(handle);
    if (record == nullptr) {
        return;
    }
    if (record->counter && d.desc.jobs != nullptr) {
        d.desc.jobs->wait(*record->counter);
    }
    d.retire(RetiredObject{
        .payload = RetiredPipeline{.pipeline = record->pipeline.load(std::memory_order_acquire)}});
    d.pipelines.remove(handle);
}

} // namespace kagami::rhi
