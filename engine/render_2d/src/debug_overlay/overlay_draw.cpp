// SPDX-License-Identifier: Apache-2.0
// Drawing of the debug overlay: Dear ImGui's textures and triangle lists through mesh shaders.
#include "overlay_internal.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/rhi/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstring>

namespace kagami::render_2d {
namespace {

constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead,
                                     .stages = rg::ShaderStages::Fragment};

static_assert(sizeof(ImDrawVert) == sizeof(gpu::UiVertex) &&
              offsetof(ImDrawVert, pos) == offsetof(gpu::UiVertex, position) &&
              offsetof(ImDrawVert, uv) == offsetof(gpu::UiVertex, uv) &&
              offsetof(ImDrawVert, col) == offsetof(gpu::UiVertex, color));
static_assert(sizeof(ImDrawIdx) == sizeof(std::uint32_t));

/// The parts of a texture that need an upload.
std::vector<ImTextureRect> wantedRects(const ImTextureData& texture) {
    if (texture.Status == ImTextureStatus_WantCreate) {
        return {ImTextureRect{.x = 0,
                              .y = 0,
                              .w = static_cast<unsigned short>(texture.Width),
                              .h = static_cast<unsigned short>(texture.Height)}};
    }
    if (texture.Status == ImTextureStatus_WantUpdates) {
        return {texture.Updates.begin(), texture.Updates.end()};
    }
    return {};
}

std::uint64_t pixelBytes(const ImTextureRect& rect) {
    return std::uint64_t{rect.w} * rect.h * sizeof(std::uint32_t);
}

/// Bindless slots start at 0, which ImGui reserves for "no texture".
ImTextureID textureId(const rhi::Device& device, rhi::TextureHandle texture) {
    return ImTextureID{device.sampledIndex(texture)} + 1;
}

} // namespace

Result<void> DebugOverlay::Impl::createPipeline(std::string_view shaderDirectory) {
    const auto mesh = rhi::loadSpirv(shaderDirectory, "ui_triangles_uiTriangleMeshMain");
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    const auto fragment = rhi::loadSpirv(shaderDirectory, "ui_triangles_uiTriangleFragmentMain");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    constexpr std::array kFormats{rhi::Format::Rgba16Float};
    constexpr std::array kBlend{rhi::ColorBlend::PremultipliedOver};
    auto created = device->createMeshPipeline(rhi::MeshPipelineDesc{
        .mesh = {.spirv = *mesh, .entryPoint = "uiTriangleMeshMain"},
        .fragment = {.spirv = *fragment, .entryPoint = "uiTriangleFragmentMain"},
        .colorFormats = kFormats,
        .colorBlend = kBlend,
        .debugName = "ui_triangles"});
    if (!created) {
        return std::unexpected(created.error());
    }
    pipeline = *created;
    auto linear =
        device->createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                               .addressV = rhi::AddressMode::ClampToEdge,
                                               .addressW = rhi::AddressMode::ClampToEdge});
    if (!linear) {
        return std::unexpected(linear.error());
    }
    sampler = *linear;
    return {};
}

void DebugOverlay::Impl::releaseTextures(const ImDrawData& data) {
    for (ImTextureData* texture : *data.Textures) {
        if (texture->Status != ImTextureStatus_WantDestroy) {
            continue;
        }
        if (const auto it = textures.find(texture->UniqueID); it != textures.end()) {
            device->destroyTexture(it->second.handle);
            textures.erase(it);
        }
        texture->SetTexID(ImTextureID_Invalid);
        texture->SetStatus(ImTextureStatus_Destroyed);
    }
}

Result<std::uint64_t> DebugOverlay::Impl::updateTextures(const ImDrawData& data) {
    std::uint64_t bytes = 0;
    for (ImTextureData* texture : *data.Textures) {
        KAGAMI_ASSERT(texture->Format == ImTextureFormat_RGBA32, "unexpected texture format");
        if (texture->Status == ImTextureStatus_WantCreate) {
            auto created = device->createTexture(rhi::TextureDesc{
                .width = static_cast<std::uint32_t>(texture->Width),
                .height = static_cast<std::uint32_t>(texture->Height),
                .format = rhi::Format::Rgba8Unorm,
                .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                .debugName = "debug_overlay_atlas"});
            if (!created) {
                return std::unexpected(created.error());
            }
            // A texture created here whose frame then failed is asked for again.
            if (const auto old = textures.find(texture->UniqueID); old != textures.end()) {
                device->destroyTexture(old->second.handle);
            }
            textures.insert_or_assign(texture->UniqueID, Texture{.handle = *created});
            texture->SetTexID(textureId(*device, *created));
        }
        for (const ImTextureRect& rect : wantedRects(*texture)) {
            bytes += pixelBytes(rect);
        }
    }
    return bytes;
}

void DebugOverlay::Impl::writeGeometry(const ImDrawData& data, std::span<std::byte> mapped,
                                       std::uint64_t address, platform::Extent extent) {
    draws.clear();
    std::uint64_t vertices = 0;
    std::uint64_t indices = static_cast<std::uint64_t>(data.TotalVtxCount) * sizeof(ImDrawVert);
    for (const ImDrawList* list : data.CmdLists) {
        const auto vertexBytes = std::as_bytes(
            std::span(list->VtxBuffer.Data, static_cast<std::size_t>(list->VtxBuffer.Size)));
        const auto indexBytes = std::as_bytes(
            std::span(list->IdxBuffer.Data, static_cast<std::size_t>(list->IdxBuffer.Size)));
        std::ranges::copy(vertexBytes, mapped.subspan(vertices).begin());
        std::ranges::copy(indexBytes, mapped.subspan(indices).begin());
        for (const ImDrawCmd& command : list->CmdBuffer) {
            KAGAMI_ASSERT(command.UserCallback == nullptr, "the overlay adds no draw callbacks");
            if (command.ElemCount == 0) {
                continue;
            }
            draws.push_back(gpu::UiTriangleParams{
                .vertices = address + vertices + (command.VtxOffset * sizeof(ImDrawVert)),
                .indices = address + indices + (command.IdxOffset * sizeof(ImDrawIdx)),
                .clip = {.min = {command.ClipRect.x, command.ClipRect.y},
                         .max = {command.ClipRect.z, command.ClipRect.w}},
                .extent = {extent.width, extent.height},
                .triangleCount = command.ElemCount / 3,
                .texture = static_cast<std::uint32_t>(command.GetTexID() - 1),
                .sampler = device->samplerIndex(sampler)});
        }
        vertices += vertexBytes.size();
        indices += indexBytes.size();
    }
}

std::vector<rg::TextureId> DebugOverlay::Impl::uploadTextures(const ImDrawData& data,
                                                              rg::RenderGraph& graph,
                                                              rg::BufferId buffer,
                                                              std::span<std::byte> mapped,
                                                              std::uint64_t offset) {
    copies.clear();
    std::vector<Texture*> uploaded;
    for (ImTextureData* source : *data.Textures) {
        const auto rects = wantedRects(*source);
        if (rects.empty()) {
            continue;
        }
        Texture& texture = textures.at(source->UniqueID);
        texture.current = graph.importTexture(
            texture.handle, {.state = texture.written ? kSampled : rg::ResourceState{},
                             .name = "debug_overlay_atlas"});
        uploaded.push_back(&texture);
        for (const ImTextureRect& rect : rects) {
            copies.push_back(
                {.offset = offset, .target = texture.current, .source = source, .rect = rect});
            const std::size_t rowBytes = std::size_t{rect.w} * sizeof(std::uint32_t);
            for (int row = 0; row < int{rect.h}; ++row) {
                std::memcpy(mapped.subspan(offset, rowBytes).data(),
                            source->GetPixelsAt(rect.x, rect.y + row), rowBytes);
                offset += rowBytes;
            }
        }
    }
    if (uploaded.empty()) {
        return {};
    }
    auto pass = graph.addPass(
        "debug_overlay_upload", rhi::QueueType::Graphics, [this, buffer](rg::PassContext& c) {
            for (const Copy& copy : copies) {
                c.commands().copyBufferToTextureRegion(c.buffer(buffer), copy.offset,
                                                       c.texture(copy.target), 0, copy.rect.x,
                                                       copy.rect.y, copy.rect.w, copy.rect.h);
                // Only now: a frame that fails before this pass records declares them again.
                textures.at(copy.source->UniqueID).written = true;
                copy.source->SetStatus(ImTextureStatus_OK);
            }
        });
    pass.read(buffer, rg::Access::TransferSrc);
    std::vector<rg::TextureId> written;
    written.reserve(uploaded.size());
    for (const Texture* texture : uploaded) {
        written.push_back(pass.write(texture->current, rg::Access::TransferDst));
    }
    return written;
}

Result<rg::TextureId> DebugOverlay::record(rg::RenderGraph& graph, rg::TextureId target,
                                           platform::Extent extent, rhi::LoadOp load) {
    impl_->bind();
    ImGui::Render();
    const ImDrawData& data = *ImGui::GetDrawData();
    impl_->releaseTextures(data); // Also when nothing shows.
    if (data.TotalIdxCount == 0) {
        return target;
    }
    const auto pixels = impl_->updateTextures(data);
    if (!pixels) {
        return std::unexpected(pixels.error());
    }
    const std::uint64_t geometry =
        (static_cast<std::uint64_t>(data.TotalVtxCount) * sizeof(ImDrawVert)) +
        (static_cast<std::uint64_t>(data.TotalIdxCount) * sizeof(ImDrawIdx));
    const auto frame = impl_->uploads.reserve(geometry + *pixels);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    const std::span<std::byte> mapped = impl_->device->mappedBytes(*frame);
    impl_->writeGeometry(data, mapped, impl_->device->bufferAddress(*frame), extent);
    const rg::BufferId buffer = graph.importBuffer(*frame, rg::ImportDesc{.name = "debug_overlay"});
    const auto written = impl_->uploadTextures(data, graph, buffer, mapped, geometry);

    auto pass = graph.addPass(
        "debug_overlay", rhi::QueueType::Graphics,
        [impl = impl_.get(), target, extent, load](rg::PassContext& c) {
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(target), .load = load}};
            c.commands().beginRendering(rhi::RenderingDesc{
                .colors = colors, .width = extent.width, .height = extent.height});
            c.commands().bindPipeline(impl->pipeline);
            for (const gpu::UiTriangleParams& draw : impl->draws) {
                c.commands().pushConstants(draw);
                c.commands().drawMeshTasks((draw.triangleCount + gpu::kUiTrianglesPerGroup - 1) /
                                               gpu::kUiTrianglesPerGroup,
                                           1, 1);
            }
            c.commands().endRendering();
        });
    pass.read(buffer, rg::Access::StorageRead, rg::ShaderStages::Mesh);
    for (const rg::TextureId texture : written) {
        pass.read(texture, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        graph.exportTexture(texture, kSampled);
    }
    return pass.write(target, rg::Access::ColorAttachmentWrite);
}

} // namespace kagami::render_2d
