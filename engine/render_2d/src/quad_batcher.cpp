// SPDX-License-Identifier: Apache-2.0

#include <kagami/core/assert.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/rhi/spirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace kagami::render_2d {
namespace {

constexpr rhi::Format kTargetFormat = rhi::Format::Rgba16Float;
constexpr std::uint64_t kMinBufferBytes = std::uint64_t{64} << 10U;
constexpr std::size_t kMaxQuads =
    std::size_t{rhi::kMaxMeshTaskGroupsX} * std::size_t{gpu::kUiQuadsPerGroup};
constexpr std::size_t kMaxClips = std::size_t{1} << 24U; // UiQuad::kindClip bits 8-31
constexpr float kUnbounded = std::numeric_limits<float>::max();
constexpr gpu::UiClip kNoClip{.min = {-kUnbounded, -kUnbounded}, .max = {kUnbounded, kUnbounded}};

} // namespace

Result<std::unique_ptr<QuadBatcher>> QuadBatcher::create(rhi::Device& device,
                                                         std::string_view shaderDirectory) {
    const auto spirv = rhi::loadSpirv(shaderDirectory, "ui_quads");
    if (!spirv) {
        return std::unexpected(spirv.error());
    }
    std::unique_ptr<QuadBatcher> batcher(new QuadBatcher(device));
    constexpr std::array kFormats{kTargetFormat};
    constexpr std::array kBlend{rhi::ColorBlend::PremultipliedOver};
    auto pipeline = device.createMeshPipeline(
        rhi::MeshPipelineDesc{.mesh = {.spirv = *spirv, .entryPoint = "uiMeshMain"},
                              .fragment = {.spirv = *spirv, .entryPoint = "uiFragmentMain"},
                              .colorFormats = kFormats,
                              .colorBlend = kBlend,
                              .debugName = "ui_quads"});
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    batcher->pipeline_ = *pipeline;
    auto sampler =
        device.createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                              .addressV = rhi::AddressMode::ClampToEdge,
                                              .addressW = rhi::AddressMode::ClampToEdge});
    if (!sampler) {
        return std::unexpected(sampler.error());
    }
    batcher->sampler_ = *sampler;
    batcher->clear();
    return batcher;
}

QuadBatcher::~QuadBatcher() {
    for (const FrameBuffer& frame : frames_) {
        device_->destroyBuffer(frame.buffer);
    }
    device_->destroySampler(sampler_);
    device_->destroyPipeline(pipeline_);
}

void QuadBatcher::clear() {
    quads_.clear();
    clips_.assign(1, kNoClip);
    clip_ = 0;
}

void QuadBatcher::setClip(const std::optional<UiRect>& rect) {
    if (!rect) {
        clip_ = 0;
        return;
    }
    KAGAMI_ASSERT(clips_.size() < kMaxClips, "too many UI clip rectangles");
    clip_ = static_cast<std::uint32_t>(clips_.size());
    clips_.push_back(gpu::UiClip{.min = {rect->x, rect->y},
                                 .max = {rect->x + rect->width, rect->y + rect->height}});
}

void QuadBatcher::add(const UiRect& rect, gpu::UiQuad quad, std::uint32_t kind) {
    KAGAMI_ASSERT(quads_.size() < kMaxQuads, "too many UI quads for one draw");
    quad.position = {rect.x, rect.y};
    quad.size = {rect.width, rect.height};
    quad.kindClip = kind | (clip_ << 8U);
    quads_.push_back(quad);
}

void QuadBatcher::solid(const UiRect& rect, std::uint32_t color) {
    add(rect, gpu::UiQuad{.color = color}, gpu::kUiSolid);
}

void QuadBatcher::rounded(const UiRect& rect, float radius, std::uint32_t color,
                          float borderWidth) {
    add(rect, gpu::UiQuad{.uv0 = {radius, 0.0F}, .color = color, .param = borderWidth},
        gpu::kUiRounded);
}

void QuadBatcher::image(const UiRect& rect, rhi::TextureHandle texture, const UiRect& uv,
                        std::uint32_t color) {
    add(rect,
        gpu::UiQuad{.uv0 = {uv.x, uv.y},
                    .uv1 = {uv.x + uv.width, uv.y + uv.height},
                    .color = color,
                    .texture = device_->sampledIndex(texture)},
        gpu::kUiImage);
}

Result<rg::TextureId> QuadBatcher::record(rg::RenderGraph& graph, rg::TextureId target,
                                          platform::Extent extent) {
    if (quads_.empty()) {
        return target;
    }
    const auto clips = std::as_bytes(std::span(clips_));
    const auto quads = std::as_bytes(std::span(quads_));
    FrameBuffer& frame = frames_.at(device_->frameIndex() % frames_.size());
    if (const std::uint64_t size = clips.size() + quads.size(); frame.capacity < size) {
        const std::uint64_t capacity = std::bit_ceil(std::max(size, kMinBufferBytes));
        auto buffer =
            device_->createBuffer(rhi::BufferDesc{.size = capacity,
                                                  .usage = rhi::BufferUsage::Storage,
                                                  .location = rhi::MemoryLocation::Upload,
                                                  .category = rhi::MemoryCategory::Staging,
                                                  .debugName = "ui_quads"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        device_->destroyBuffer(frame.buffer);
        frame = {.buffer = *buffer, .capacity = capacity};
    }
    const std::span<std::byte> mapped = device_->mappedBytes(frame.buffer);
    std::ranges::copy(clips, mapped.begin());
    std::ranges::copy(quads, mapped.subspan(clips.size()).begin());

    const std::uint64_t address = device_->bufferAddress(frame.buffer);
    const gpu::UiParams params{.quads = address + clips.size(),
                               .clips = address,
                               .extent = {extent.width, extent.height},
                               .quadCount = static_cast<std::uint32_t>(quads_.size()),
                               .sampler = device_->samplerIndex(sampler_)};
    const rg::BufferId buffer =
        graph.importBuffer(frame.buffer, rg::ImportDesc{.name = "ui_quads"});
    auto pass = graph.addPass(
        "ui_quads", rhi::QueueType::Graphics, [this, params, target](rg::PassContext& c) {
            const std::array colors{rhi::ColorAttachment{.texture = c.texture(target)}};
            c.commands().beginRendering(rhi::RenderingDesc{
                .colors = colors, .width = params.extent.x, .height = params.extent.y});
            c.commands().bindPipeline(pipeline_);
            c.commands().pushConstants(params);
            c.commands().drawMeshTasks(
                (params.quadCount + gpu::kUiQuadsPerGroup - 1) / gpu::kUiQuadsPerGroup, 1, 1);
            c.commands().endRendering();
        });
    pass.read(buffer, rg::Access::StorageRead, rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    return pass.write(target, rg::Access::ColorAttachmentWrite);
}

} // namespace kagami::render_2d
