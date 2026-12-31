// SPDX-License-Identifier: Apache-2.0
#pragma once

// UI quad batcher (docs/ui.md §3): collects the quads of one frame and draws them, in submission
// order, with a single mesh-shader draw. Colors are sRGB 0xRRGGBBAA with straight alpha, like
// TextStyle::color; rectangles are framebuffer pixels from the top-left corner.

#include <kagami/core/error.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/frame_uploads.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/image_store.hpp>
#include <kagami/render_2d/text.hpp>
#include <kagami/render_2d/ui_layout.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

struct UiGradient;

class QuadBatcher {
public:
    /// `shaderDirectory` holds the compiled shaders/ modules. text() needs `glyphs`, which serves
    /// this batcher alone. The device and the atlas outlive the batcher.
    [[nodiscard]] static Result<std::unique_ptr<QuadBatcher>>
    create(rhi::Device& device, std::string_view shaderDirectory, GlyphAtlas* glyphs = nullptr);
    ~QuadBatcher();
    QuadBatcher(const QuadBatcher&) = delete;
    QuadBatcher& operator=(const QuadBatcher&) = delete;
    QuadBatcher(QuadBatcher&&) = delete;
    QuadBatcher& operator=(QuadBatcher&&) = delete;

    /// The images that UiTree::draw() finds by name.
    [[nodiscard]] ImageStore& images() noexcept { return images_; }

    /// Starts a new UI frame: drops every quad and the clip rectangle, and packs finished glyphs.
    void clear();
    /// Clips the quads added from now on; nullopt ends clipping.
    void setClip(const std::optional<UiRect>& rect);
    void solid(const UiRect& rect, std::uint32_t color);
    /// A rounded rectangle, or only its border of `borderWidth` pixels inside the edge when that
    /// is positive.
    void rounded(const UiRect& rect, float radius, std::uint32_t color, float borderWidth = 0.0F);
    /// The shadow of a rounded rectangle: its shape blurred over about `blur` pixels to each side.
    void shadow(const UiRect& rect, float radius, float blur, std::uint32_t color);
    /// A rounded rectangle with a color at each corner.
    void gradient(const UiRect& rect, float radius, const UiGradient& colors);
    /// A line with round ends, `width` pixels wide.
    void line(float fromX, float fromY, float toX, float toY, float width, std::uint32_t color);
    /// Everything added from now on, clip rectangles too, moves down by `offsetY` pixels and has
    /// its alpha multiplied by `opacity`, quad by quad. clear() ends it.
    void setGroup(float offsetY, float opacity);
    /// The part `uv` of a texture with Sampled usage in the shader-read layout, times `color`.
    void image(const UiRect& rect, rhi::TextureHandle texture, const UiRect& uv = {0, 0, 1, 1},
               std::uint32_t color = 0xFFFFFFFFU);

    /// Text with its layout box's top-left corner at (x, y); baselines snap to whole pixels. Glyphs
    /// still being rendered are left out and appear in a later frame.
    void text(const TextLayout& layout, float x, float y);
    /// The glyph shapes in one color, their edges moved outward by `width` pixels: the outline or,
    /// shifted, the shadow to draw before text(). The atlas limits the width to about
    /// pixelSize / 9 - 0.5 pixels.
    void textOutline(const TextLayout& layout, float x, float y, std::uint32_t color, float width);

    /// Compares the unplaced drawing with the previous prepared drawing. Call once per frame
    /// before rendering, and forget the comparison history if the frame fails.
    /// nullopt means the whole target must be updated.
    [[nodiscard]] std::optional<rhi::RenderingArea> damage(platform::Extent extent);
    void forgetDamage() noexcept;

    /// Where record() puts the quads.
    struct Placement {
        float x = 0.0F; ///< Of the origin of all coordinates.
        float y = 0.0F;
        std::optional<platform::Extent> clip; ///< Nothing is drawn beyond it, from the origin.
        bool over = false; ///< The target keeps what is in it, which came from another batcher.
        std::optional<rhi::RenderingArea> area; ///< Clears and draws in this area only.
    };
    /// Declares the pass that clears `target` (UIColorAndAlpha, RGBA16F) and draws the quads.
    /// Returns the target's new version, or `target` when there is nothing to draw. Call at most
    /// once per device frame.
    [[nodiscard]] Result<rg::TextureId> record(rg::RenderGraph& graph, rg::TextureId target,
                                               platform::Extent extent, const Placement& placement);
    [[nodiscard]] Result<rg::TextureId> record(rg::RenderGraph& graph, rg::TextureId target,
                                               platform::Extent extent) {
        return record(graph, target, extent, Placement{});
    }

private:
    QuadBatcher(rhi::Device& device, GlyphAtlas* glyphs)
        : device_(&device), glyphs_(glyphs), uploads_(device, "ui_quads"), images_(device) {}
    void add(const UiRect& rect, gpu::UiQuad quad, std::uint32_t kind);
    void addGlyph(const LayoutGlyph& glyph, float x, float baseline, gpu::UiQuad quad,
                  std::uint32_t kind);
    void addUnderlines(const TextLayoutLine& line, float x, float baseline);
    [[nodiscard]] Result<void> createPages();
    [[nodiscard]] std::vector<rg::TextureId>
    uploadGlyphs(rg::RenderGraph& graph, rg::BufferId buffer, std::uint64_t offset);

    struct Draw {
        gpu::UiQuad quad;
        gpu::UiClip clip;
    };
    std::vector<Draw> previousDraw_;
    std::vector<Draw> currentDraw_;
    bool damagePrepared_ = false;
    std::optional<rhi::RenderingArea> recordedArea_;

    struct Page {
        rhi::TextureHandle texture;
        bool written = false; ///< In the shader-read layout.
    };
    /// A glyph image on its way from the frame buffer to its page.
    struct Copy {
        std::uint64_t offset = 0;
        std::uint32_t page = 0;
        rg::TextureId target;
        AtlasRect rect;
    };

    rhi::Device* device_;
    GlyphAtlas* glyphs_;
    rhi::PipelineHandle pipeline_;
    rhi::SamplerHandle sampler_;
    FrameUploads uploads_; ///< The clip rectangles, the quads, then new glyph images.
    ImageStore images_;
    std::vector<gpu::UiClip> clips_;
    std::vector<gpu::UiQuad> quads_; ///< Glyph quads hold their page in `texture`.
    std::vector<Page> pages_;        ///< Parallel to the atlas pages.
    std::vector<Copy> copies_;       ///< Of the recorded frame's upload pass.
    std::uint32_t clip_ = 0;         ///< Index in clips_; entry 0 clips nothing.
    float groupOffset_ = 0.0F;
    float groupOpacity_ = 1.0F;
};

} // namespace kagami::render_2d
