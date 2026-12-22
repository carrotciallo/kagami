// SPDX-License-Identifier: Apache-2.0
// Captures for the VLM gate of docs/ui.md §8: a settings screen and text specimens over the
// Mirror-0 room, in every locale of tests/data/ui_gallery.ui.json. Opt-in:
//   KAGAMI_UI_GALLERY_DIR=<dir> kagami_agent_mcp_gpu_tests --no-skip -tc="VLM gate*"

#include "bundled_fonts.hpp"
#include "mcp_fixtures.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/runtime/ui_runtime.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

constexpr platform::Extent kExtent{.width = 1920, .height = 1080};
constexpr double kScale = 1.5;
constexpr float kPaperWhite = 203.0F;
constexpr std::uint32_t kFrames = 48;

void save(const std::filesystem::path& file, std::span<const std::uint8_t> rgba) {
    unwrap(platform::writeFileAtomic(
               file.string(),
               value(agent_mcp::encodePng(kExtent.width, kExtent.height, rgba), "encodePng")),
           "writeFileAtomic");
}

/// Displayed luminance of an HDR10 frame in false color, relative to paper white.
[[nodiscard]] std::vector<std::uint8_t> hdrFalseColor(const renderer::FrameReadback& frame) {
    std::array<float, 1024> nits{};
    for (std::size_t code = 0; code < nits.size(); ++code) {
        nits.at(code) = static_cast<float>(pqDecode(static_cast<int>(code)));
    }
    std::vector<float> radiance;
    radiance.reserve(frame.display.size() * 4);
    for (std::uint32_t y = 0; y < frame.height; ++y) {
        for (std::uint32_t x = 0; x < frame.width; ++x) {
            for (const int code : displayCode(frame, x, y)) {
                radiance.push_back(nits.at(static_cast<std::size_t>(code)));
            }
            radiance.push_back(1.0F);
        }
    }
    return agent_mcp::falseColor(radiance, std::log2(kPaperWhite / 1.2F));
}

} // namespace

TEST_CASE("VLM gate: UI captures in every locale" * doctest::skip()) {
    const std::filesystem::path out = environmentValue("KAGAMI_UI_GALLERY_DIR");
    REQUIRE_MESSAGE(!out.empty(), "set KAGAMI_UI_GALLERY_DIR");
    McpRoom room;
    const BundledFonts fonts;
    const auto jobs = value(JobSystem::create({}), "JobSystem::create");
    render_2d::GlyphAtlas atlas(fonts.fonts, *jobs);
    const auto batcher =
        value(render_2d::QuadBatcher::create(*room.device, KAGAMI_SHADER_DIR, &atlas),
              "QuadBatcher::create");
    const auto actions = value(runtime::ActionMap::create({}), "ActionMap::create");
    const auto document = value(platform::readFile(KAGAMI_UI_GALLERY_DOCUMENT), "readFile");
    std::string json;
    std::ranges::transform(document, std::back_inserter(json),
                           [](std::byte b) { return static_cast<char>(b); });
    auto ui =
        value(runtime::UiRuntime::load(json, fonts.fonts, fonts.chain, actions), "UiRuntime::load");
    room.world.advance(kTickNs);
    const renderer::FrameDesc frame =
        value(room.builder.build(room.world, room.assets, *room.renderer), "build");

    for (const std::string_view locale : {"en", "zh", "ar", "he"}) {
        ui.setLocale(locale);
        ui.layout({kExtent.width, kExtent.height, kScale});
        for (int i = 0; i < 2; ++i) { // The second pass has the glyphs the first one asked for.
            batcher->clear();
            ui.tree().draw(*batcher);
            atlas.waitForGlyphs();
        }
        for (const auto encoding : {rhi::DisplayEncoding::Sdr, rhi::DisplayEncoding::Hdr10}) {
            const renderer::FrameReadback shown = room.render(
                frame,
                {.extent = kExtent,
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
                 .paperWhiteNits = kPaperWhite},
                kFrames);
            if (encoding == rhi::DisplayEncoding::Hdr10) {
                save(out / std::format("ui_{}.hdr_false_color.png", locale), hdrFalseColor(shown));
                continue;
            }
            std::vector<std::uint8_t> rgba;
            rgba.reserve(shown.display.size() * 4);
            for (const std::uint32_t word : shown.display) {
                for (const unsigned shift : {0U, 8U, 16U}) {
                    rgba.push_back(static_cast<std::uint8_t>((word >> shift) & 0xFFU));
                }
                rgba.push_back(255);
            }
            save(out / std::format("ui_{}.sdr.png", locale), rgba);
        }
    }
}

} // namespace kagami::test
