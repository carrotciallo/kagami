// SPDX-License-Identifier: Apache-2.0
#pragma once

// Menu-only frames with text: the bundled fonts, a glyph atlas and a quad batcher.

#include "renderer_fixtures.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace kagami::test {

struct TextFixture {
    RendererFixture f;
    std::vector<std::vector<std::byte>> fontFiles;
    render_2d::FontLibrary fonts;
    std::vector<render_2d::FontId> chain;
    std::unique_ptr<JobSystem> jobs = value(JobSystem::create({}), "JobSystem::create");
    std::unique_ptr<render_2d::GlyphAtlas> atlas;
    std::unique_ptr<render_2d::QuadBatcher> batcher;

    explicit TextFixture(const render_2d::GlyphAtlasDesc& desc = {}) {
        for (const char* name : {"NotoSans-Regular.ttf", "NotoSansArabic-Regular.ttf",
                                 "NotoSansHebrew-Regular.ttf", "NotoSansSC-Regular.otf"}) {
            std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / name, std::ios::binary);
            REQUIRE_MESSAGE(file.good(), "missing font " << name);
            const std::vector<char> chars{std::istreambuf_iterator<char>(file), {}};
            const auto bytes = std::as_bytes(std::span(chars));
            fontFiles.emplace_back(bytes.begin(), bytes.end());
            chain.push_back(value(fonts.addFont(fontFiles.back()), "addFont"));
        }
        atlas = std::make_unique<render_2d::GlyphAtlas>(fonts, *jobs, desc);
        batcher = value(render_2d::QuadBatcher::create(*f.device, KAGAMI_SHADER_DIR, atlas.get()),
                        "QuadBatcher::create");
    }

    [[nodiscard]] render_2d::TextLayout layout(const std::string& text, render_2d::TextStyle style,
                                               float maxWidth) const {
        const std::array runs{render_2d::TextStyleRun{
            .endByte = static_cast<std::uint32_t>(text.size()), .style = style}};
        return value(render_2d::layoutParagraph(fonts, chain, runs, text, maxWidth,
                                                render_2d::TextAlign::Start),
                     "layoutParagraph");
    }

    /// Green channel of a menu-only frame, linear with 1.0 = UI white. `draw` fills the batcher and
    /// runs again once the glyphs it asked for are ready.
    template <typename Draw>
    [[nodiscard]] std::vector<double> render(platform::Extent extent, const Draw& draw) {
        draw();
        atlas->waitForGlyphs();
        draw();
        return renderRecorded(extent);
    }
    [[nodiscard]] std::vector<double> renderRecorded(platform::Extent extent) const {
        const auto frame = renderOverlay(extent, rhi::DisplayEncoding::Scrgb);
        std::vector<double> image;
        for (std::uint32_t y = 0; y < frame.height; ++y) {
            for (std::uint32_t x = 0; x < frame.width; ++x) {
                image.push_back(scrgbAt(frame, x, y, 1));
            }
        }
        return image;
    }
    /// The batcher's quads on a menu-only frame; UI white is scRGB 1.0 or SDR code 255.
    [[nodiscard]] renderer::FrameReadback renderOverlay(platform::Extent extent,
                                                        rhi::DisplayEncoding encoding) const {
        return f.render(
            {}, {.extent = extent,
                 .encoding = encoding,
                 .readbacks = renderer::Readback::Display,
                 .overlay =
                     renderer::OverlayRecorder{
                         .record =
                             [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                                platform::Extent size) {
                                 return static_cast<render_2d::QuadBatcher*>(context)->record(
                                     graph, target, size);
                             },
                         .context = batcher.get()},
                 .paperWhiteNits = 80.0F,
                 .scene3d = false});
    }
};

} // namespace kagami::test
