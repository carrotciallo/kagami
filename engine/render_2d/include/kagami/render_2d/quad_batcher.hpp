// SPDX-License-Identifier: Apache-2.0
#pragma once

// UI quad batcher (docs/ui.md §3): collects the quads of one frame and draws them, in submission
// order, with a single mesh-shader draw. Colors are sRGB 0xRRGGBBAA with straight alpha, like
// TextStyle::color; rectangles are framebuffer pixels from the top-left corner.

#include <kagami/core/error.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/ui_layout.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

class QuadBatcher {
public:
    /// `shaderDirectory` holds the compiled shaders/ modules; the device outlives the batcher.
    [[nodiscard]] static Result<std::unique_ptr<QuadBatcher>>
    create(rhi::Device& device, std::string_view shaderDirectory);
    ~QuadBatcher();
    QuadBatcher(const QuadBatcher&) = delete;
    QuadBatcher& operator=(const QuadBatcher&) = delete;
    QuadBatcher(QuadBatcher&&) = delete;
    QuadBatcher& operator=(QuadBatcher&&) = delete;

    /// Starts a new UI frame: drops every quad and the clip rectangle.
    void clear();
    /// Clips the quads added from now on; nullopt ends clipping.
    void setClip(const std::optional<UiRect>& rect);
    void solid(const UiRect& rect, std::uint32_t color);
    /// A rounded rectangle, or only its border of `borderWidth` pixels inside the edge when that
    /// is positive.
    void rounded(const UiRect& rect, float radius, std::uint32_t color, float borderWidth = 0.0F);
    /// The part `uv` of a texture with Sampled usage in the shader-read layout, times `color`.
    void image(const UiRect& rect, rhi::TextureHandle texture, const UiRect& uv = {0, 0, 1, 1},
               std::uint32_t color = 0xFFFFFFFFU);

    /// Declares the pass that clears `target` (UIColorAndAlpha, RGBA16F) and draws the quads.
    /// Returns the target's new version, or `target` when there is nothing to draw. Call at most
    /// once per device frame.
    [[nodiscard]] Result<rg::TextureId> record(rg::RenderGraph& graph, rg::TextureId target,
                                               platform::Extent extent);

private:
    explicit QuadBatcher(rhi::Device& device) : device_(&device) {}
    void add(const UiRect& rect, gpu::UiQuad quad, std::uint32_t kind);

    struct FrameBuffer {
        rhi::BufferHandle buffer; ///< The clip rectangles, then the quads.
        std::uint64_t capacity = 0;
    };

    rhi::Device* device_;
    rhi::PipelineHandle pipeline_;
    rhi::SamplerHandle sampler_;
    std::array<FrameBuffer, rhi::kFramesInFlight> frames_;
    std::vector<gpu::UiClip> clips_;
    std::vector<gpu::UiQuad> quads_;
    std::uint32_t clip_ = 0; ///< Index in clips_; entry 0 clips nothing.
};

} // namespace kagami::render_2d
