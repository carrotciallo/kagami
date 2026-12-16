// SPDX-License-Identifier: Apache-2.0

#include "device_impl.hpp"

#include <kagami/core/assert.hpp>

namespace kagami::rhi {

std::string_view toString(QueueType queue) noexcept {
    switch (queue) {
    case QueueType::Graphics:
        return "graphics";
    case QueueType::AsyncCompute:
        return "async_compute";
    case QueueType::Transfer:
        return "transfer";
    }
    return "unknown";
}

std::string_view toString(ValidationMode mode) noexcept {
    switch (mode) {
    case ValidationMode::Off:
        return "off";
    case ValidationMode::Core:
        return "core";
    case ValidationMode::Synchronization:
        return "synchronization";
    case ValidationMode::GpuAssisted:
        return "gpu-assisted";
    }
    return "unknown";
}

std::string_view toString(MemoryCategory category) noexcept {
    switch (category) {
    case MemoryCategory::Geometry:
        return "geometry";
    case MemoryCategory::Textures:
        return "textures";
    case MemoryCategory::AccelerationStructures:
        return "acceleration_structures";
    case MemoryCategory::TransientTargets:
        return "transient_targets";
    case MemoryCategory::Staging:
        return "staging";
    }
    return "unknown";
}

std::string_view toString(DisplayEncoding encoding) noexcept {
    switch (encoding) {
    case DisplayEncoding::Sdr:
        return "sdr";
    case DisplayEncoding::Hdr10:
        return "hdr10";
    case DisplayEncoding::Scrgb:
        return "scrgb";
    }
    return "unknown";
}

namespace {

struct FormatInfo {
    Format format;
    VkFormat vkFormat;
    std::uint32_t bytes;
    std::string_view name;
};

constexpr std::array kFormats{
    FormatInfo{Format::Undefined, VK_FORMAT_UNDEFINED, 0, "undefined"},
    FormatInfo{Format::R8Unorm, VK_FORMAT_R8_UNORM, 1, "r8_unorm"},
    FormatInfo{Format::Rg8Unorm, VK_FORMAT_R8G8_UNORM, 2, "rg8_unorm"},
    FormatInfo{Format::Rgba8Unorm, VK_FORMAT_R8G8B8A8_UNORM, 4, "rgba8_unorm"},
    FormatInfo{Format::Rgba8Srgb, VK_FORMAT_R8G8B8A8_SRGB, 4, "rgba8_srgb"},
    FormatInfo{Format::Bgra8Unorm, VK_FORMAT_B8G8R8A8_UNORM, 4, "bgra8_unorm"},
    FormatInfo{Format::Bgra8Srgb, VK_FORMAT_B8G8R8A8_SRGB, 4, "bgra8_srgb"},
    FormatInfo{Format::A2b10g10r10Unorm, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4,
               "a2b10g10r10_unorm"},
    FormatInfo{Format::B10g11r11Ufloat, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, "b10g11r11_ufloat"},
    FormatInfo{Format::R16Float, VK_FORMAT_R16_SFLOAT, 2, "r16_float"},
    FormatInfo{Format::Rg16Float, VK_FORMAT_R16G16_SFLOAT, 4, "rg16_float"},
    FormatInfo{Format::Rgba16Float, VK_FORMAT_R16G16B16A16_SFLOAT, 8, "rgba16_float"},
    FormatInfo{Format::R32Uint, VK_FORMAT_R32_UINT, 4, "r32_uint"},
    FormatInfo{Format::Rg32Uint, VK_FORMAT_R32G32_UINT, 8, "rg32_uint"},
    FormatInfo{Format::Rgba32Uint, VK_FORMAT_R32G32B32A32_UINT, 16, "rgba32_uint"},
    FormatInfo{Format::R32Float, VK_FORMAT_R32_SFLOAT, 4, "r32_float"},
    FormatInfo{Format::Rg32Float, VK_FORMAT_R32G32_SFLOAT, 8, "rg32_float"},
    FormatInfo{Format::Rgb32Float, VK_FORMAT_R32G32B32_SFLOAT, 12, "rgb32_float"},
    FormatInfo{Format::Rgba32Float, VK_FORMAT_R32G32B32A32_SFLOAT, 16, "rgba32_float"},
    FormatInfo{Format::D32Float, VK_FORMAT_D32_SFLOAT, 4, "d32_float"},
    FormatInfo{Format::Bc7Unorm, VK_FORMAT_BC7_UNORM_BLOCK, 16, "bc7_unorm"},
    FormatInfo{Format::Bc7Srgb, VK_FORMAT_BC7_SRGB_BLOCK, 16, "bc7_srgb"},
    FormatInfo{Format::Bc6hUfloat, VK_FORMAT_BC6H_UFLOAT_BLOCK, 16, "bc6h_ufloat"},
};

constexpr bool formatTableMatchesEnum() {
    for (std::size_t i = 0; i < kFormats.size(); ++i) {
        if (static_cast<std::size_t>(kFormats[i].format) != i) {
            return false;
        }
    }
    return true;
}
static_assert(formatTableMatchesEnum(), "kFormats must be indexed by Format");

const FormatInfo& info(Format format) noexcept {
    const auto index = static_cast<std::size_t>(format);
    KAGAMI_ASSERT(index < kFormats.size(), "invalid Format");
    return kFormats[index];
}

} // namespace

std::string_view toString(Format format) noexcept {
    return info(format).name;
}
std::uint32_t bytesPerTexel(Format format) noexcept {
    return info(format).bytes;
}
std::uint32_t blockExtent(Format format) noexcept {
    const bool compressed =
        format == Format::Bc7Unorm || format == Format::Bc7Srgb || format == Format::Bc6hUfloat;
    return compressed ? 4U : 1U;
}
bool isDepthFormat(Format format) noexcept {
    return format == Format::D32Float;
}

namespace vk {

VkFormat toVk(Format format) noexcept {
    return info(format).vkFormat;
}

Format fromVk(VkFormat format) noexcept {
    for (const FormatInfo& entry : kFormats) {
        if (entry.vkFormat == format) {
            return entry.format;
        }
    }
    return Format::Undefined;
}

VkPipelineStageFlags2 toVk(PipelineStage stages) noexcept {
    struct Entry {
        PipelineStage stage;
        VkPipelineStageFlags2 flags;
    };
    static constexpr std::array kTable{
        Entry{PipelineStage::DrawIndirect, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT},
        Entry{PipelineStage::TaskShader, VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT},
        Entry{PipelineStage::MeshShader, VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT},
        Entry{PipelineStage::FragmentShader, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT},
        Entry{PipelineStage::EarlyFragmentTests, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT},
        Entry{PipelineStage::LateFragmentTests, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT},
        Entry{PipelineStage::ColorAttachmentOutput,
              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT},
        Entry{PipelineStage::ComputeShader, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT},
        Entry{PipelineStage::Copy, VK_PIPELINE_STAGE_2_COPY_BIT},
        Entry{PipelineStage::Clear, VK_PIPELINE_STAGE_2_CLEAR_BIT},
        Entry{PipelineStage::AccelerationStructureBuild,
              VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR},
        Entry{PipelineStage::Host, VK_PIPELINE_STAGE_2_HOST_BIT},
        Entry{PipelineStage::AllCommands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
    };
    VkPipelineStageFlags2 flags = VK_PIPELINE_STAGE_2_NONE;
    for (const Entry& entry : kTable) {
        if (hasAny(stages, entry.stage)) {
            flags |= entry.flags;
        }
    }
    return flags;
}

VkAccessFlags2 toVk(Access access) noexcept {
    struct Entry {
        Access access;
        VkAccessFlags2 flags;
    };
    static constexpr std::array kTable{
        Entry{Access::IndirectRead, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT},
        Entry{Access::IndexRead, VK_ACCESS_2_INDEX_READ_BIT},
        Entry{Access::ShaderSampledRead, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT},
        Entry{Access::ShaderStorageRead, VK_ACCESS_2_SHADER_STORAGE_READ_BIT},
        Entry{Access::ShaderStorageWrite, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT},
        Entry{Access::ColorAttachmentRead, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT},
        Entry{Access::ColorAttachmentWrite, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT},
        Entry{Access::DepthStencilRead, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT},
        Entry{Access::DepthStencilWrite, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT},
        Entry{Access::TransferRead, VK_ACCESS_2_TRANSFER_READ_BIT},
        Entry{Access::TransferWrite, VK_ACCESS_2_TRANSFER_WRITE_BIT},
        Entry{Access::AccelerationStructureRead, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR},
        Entry{Access::AccelerationStructureWrite, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR},
        Entry{Access::HostRead, VK_ACCESS_2_HOST_READ_BIT},
        Entry{Access::HostWrite, VK_ACCESS_2_HOST_WRITE_BIT},
        Entry{Access::MemoryRead, VK_ACCESS_2_MEMORY_READ_BIT},
        Entry{Access::MemoryWrite, VK_ACCESS_2_MEMORY_WRITE_BIT},
    };
    VkAccessFlags2 flags = VK_ACCESS_2_NONE;
    for (const Entry& entry : kTable) {
        if (hasAny(access, entry.access)) {
            flags |= entry.flags;
        }
    }
    return flags;
}

VkImageLayout toVk(TextureLayout layout) noexcept {
    switch (layout) {
    case TextureLayout::Undefined:
        return VK_IMAGE_LAYOUT_UNDEFINED;
    case TextureLayout::General:
        return VK_IMAGE_LAYOUT_GENERAL;
    case TextureLayout::ColorAttachment:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case TextureLayout::DepthAttachment:
        return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    case TextureLayout::DepthReadOnly:
        return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
    case TextureLayout::ShaderReadOnly:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case TextureLayout::TransferSrc:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case TextureLayout::TransferDst:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case TextureLayout::Present:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

VkBufferUsageFlags toVk(BufferUsage usage) noexcept {
    VkBufferUsageFlags flags = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (hasAny(usage, BufferUsage::TransferSrc)) {
        flags |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if (hasAny(usage, BufferUsage::TransferDst)) {
        flags |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }
    if (hasAny(usage, BufferUsage::Storage | BufferUsage::AccelerationStructureScratch)) {
        flags |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (hasAny(usage, BufferUsage::Index)) {
        flags |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    }
    if (hasAny(usage, BufferUsage::Indirect)) {
        flags |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    }
    if (hasAny(usage, BufferUsage::AccelerationStructureInput)) {
        flags |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    return flags;
}

VkImageUsageFlags toVk(TextureUsage usage) noexcept {
    VkImageUsageFlags flags = 0;
    if (hasAny(usage, TextureUsage::Sampled)) {
        flags |= VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    if (hasAny(usage, TextureUsage::Storage)) {
        flags |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if (hasAny(usage, TextureUsage::ColorAttachment)) {
        flags |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (hasAny(usage, TextureUsage::DepthAttachment)) {
        flags |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    if (hasAny(usage, TextureUsage::TransferSrc)) {
        flags |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (hasAny(usage, TextureUsage::TransferDst)) {
        flags |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    return flags;
}

VkFilter toVkFilter(Filter filter) noexcept {
    return filter == Filter::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

VkSamplerMipmapMode toVkMipmap(Filter filter) noexcept {
    return filter == Filter::Nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                     : VK_SAMPLER_MIPMAP_MODE_LINEAR;
}

VkSamplerAddressMode toVk(AddressMode mode) noexcept {
    switch (mode) {
    case AddressMode::Repeat:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case AddressMode::MirroredRepeat:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case AddressMode::ClampToEdge:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

VkCompareOp toVk(CompareOp op) noexcept {
    switch (op) {
    case CompareOp::Never:
        return VK_COMPARE_OP_NEVER;
    case CompareOp::Less:
        return VK_COMPARE_OP_LESS;
    case CompareOp::Equal:
        return VK_COMPARE_OP_EQUAL;
    case CompareOp::LessOrEqual:
        return VK_COMPARE_OP_LESS_OR_EQUAL;
    case CompareOp::Greater:
        return VK_COMPARE_OP_GREATER;
    case CompareOp::NotEqual:
        return VK_COMPARE_OP_NOT_EQUAL;
    case CompareOp::GreaterOrEqual:
        return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case CompareOp::Always:
        return VK_COMPARE_OP_ALWAYS;
    }
    return VK_COMPARE_OP_ALWAYS;
}

VkCullModeFlags toVk(CullMode mode) noexcept {
    switch (mode) {
    case CullMode::None:
        return VK_CULL_MODE_NONE;
    case CullMode::Front:
        return VK_CULL_MODE_FRONT_BIT;
    case CullMode::Back:
        return VK_CULL_MODE_BACK_BIT;
    }
    return VK_CULL_MODE_NONE;
}

VkAttachmentLoadOp toVk(LoadOp op) noexcept {
    switch (op) {
    case LoadOp::Load:
        return VK_ATTACHMENT_LOAD_OP_LOAD;
    case LoadOp::Clear:
        return VK_ATTACHMENT_LOAD_OP_CLEAR;
    case LoadOp::DontCare:
        return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
}

VkAttachmentStoreOp toVk(StoreOp op) noexcept {
    return op == StoreOp::Store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
}

VkIndexType toVk(IndexType type) noexcept {
    return type == IndexType::Uint16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
}

VkBuildAccelerationStructureFlagsKHR toVk(AccelerationStructureFlags flags) noexcept {
    VkBuildAccelerationStructureFlagsKHR result = 0;
    if (hasAny(flags, AccelerationStructureFlags::AllowUpdate)) {
        result |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    }
    if (hasAny(flags, AccelerationStructureFlags::PreferFastTrace)) {
        result |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    }
    if (hasAny(flags, AccelerationStructureFlags::PreferFastBuild)) {
        result |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    }
    if (hasAny(flags, AccelerationStructureFlags::AllowCompaction)) {
        result |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    }
    return result;
}

std::string_view resultName(VkResult result) noexcept {
    switch (result) {
    case VK_SUCCESS:
        return "VK_SUCCESS";
    case VK_NOT_READY:
        return "VK_NOT_READY";
    case VK_TIMEOUT:
        return "VK_TIMEOUT";
    case VK_INCOMPLETE:
        return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR:
        return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
        return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED:
        return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST:
        return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_LAYER_NOT_PRESENT:
        return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT:
        return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT:
        return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER:
        return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
        return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_OUT_OF_POOL_MEMORY:
        return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_SURFACE_LOST_KHR:
        return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
        return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR:
        return "VK_ERROR_OUT_OF_DATE_KHR";
    default:
        return "VkResult(other)";
    }
}

} // namespace vk
} // namespace kagami::rhi
