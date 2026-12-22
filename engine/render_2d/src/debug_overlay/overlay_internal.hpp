// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/debug_overlay.hpp>
#include <kagami/render_2d/frame_uploads.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <imgui.h>

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace kagami::render_2d {

struct DebugOverlay::Impl {
    explicit Impl(rhi::Device& gpu);
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    struct Texture {
        rhi::TextureHandle handle;
        bool written = false;  ///< In the shader-read layout.
        rg::TextureId current; ///< This frame's upload target.
    };
    /// Pixels on their way from the frame buffer to a texture.
    struct Copy {
        std::uint64_t offset = 0;
        rg::TextureId target;
        ImTextureData* source = nullptr;
        ImTextureRect rect{};
    };

    /// Makes this overlay's context the one ImGui calls use.
    void bind() const { ImGui::SetCurrentContext(context); }
    [[nodiscard]] Result<void> createPipeline(std::string_view shaderDirectory);
    /// Destroys the textures ImGui no longer needs.
    void releaseTextures(const ImDrawData& data);
    /// Creates the textures `data` asks for; returns the pixel bytes to upload.
    [[nodiscard]] Result<std::uint64_t> updateTextures(const ImDrawData& data);
    void writeGeometry(const ImDrawData& data, std::span<std::byte> mapped, std::uint64_t address,
                       platform::Extent extent);
    /// Copies the wanted pixels to `mapped` + `offset` and declares their uploads.
    [[nodiscard]] std::vector<rg::TextureId>
    uploadTextures(const ImDrawData& data, rg::RenderGraph& graph, rg::BufferId buffer,
                   std::span<std::byte> mapped, std::uint64_t offset);
    void key(const platform::KeyEvent& event);

    rhi::Device* device;
    ImGuiContext* context;
    rhi::PipelineHandle pipeline;
    rhi::SamplerHandle sampler;
    FrameUploads uploads;                     ///< Vertices, indices, then texture pixels.
    std::map<int, Texture> textures;          ///< By ImTextureData::UniqueID.
    std::vector<Copy> copies;                 ///< Of the recorded frame's upload pass.
    std::vector<gpu::UiTriangleParams> draws; ///< Of the recorded frame.
    std::bitset<static_cast<std::size_t>(platform::KeyCode::Count)> keys;
    platform::TextInputState textInput;
    bool textInputChanged = false;
    double scale = 0.0; ///< Content scale the style is sized for.
};

} // namespace kagami::render_2d
