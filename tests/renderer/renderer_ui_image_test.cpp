// SPDX-License-Identifier: Apache-2.0
// Images of the UI (docs/ui.md §6.5): nine-slice borders, and textures that a document names by
// GUID.

#include "cook_output.hpp"
#include "cook_texture.hpp"
#include "scratch_dir.hpp"
#include "text_fixture.hpp"

#include <kagami/render_2d/ui.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/ui_runtime.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <vector>

namespace kagami::test {
namespace {

constexpr platform::Extent kExtent{.width = 160, .height = 100};
constexpr std::uint32_t kSize = 16;
constexpr std::uint32_t kBorder = 4;

constexpr std::array<std::uint8_t, 4> kCorner{200, 30, 20, 255};
constexpr std::array<std::uint8_t, 4> kEdge{20, 160, 60, 255};
constexpr std::array<std::uint8_t, 4> kCenter{30, 60, 220, 255};

/// A frame of kBorder pixels around kCenter.
[[nodiscard]] std::vector<std::uint8_t> panel() {
    std::vector<std::uint8_t> rgba;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const bool column = x < kBorder || x >= kSize - kBorder;
            const bool row = y < kBorder || y >= kSize - kBorder;
            const auto& side = column || row ? kEdge : kCenter;
            const auto& color = column && row ? kCorner : side;
            rgba.insert(rgba.end(), color.begin(), color.end());
        }
    }
    return rgba;
}

void checkColor(const renderer::FrameReadback& frame, std::uint32_t x, std::uint32_t y,
                const std::array<std::uint8_t, 4>& color) {
    const auto code = displayCode(frame, x, y);
    INFO(std::format("({}, {}): {} {} {}", x, y, code[0], code[1], code[2]));
    bool near = true;
    for (std::size_t i = 0; i < 3; ++i) {
        near = near && std::abs(code.at(i) - color.at(i)) <= 3; // BC7 rounds.
    }
    CHECK(near);
}

/// The panel over (20, 20, 100, 60), with borders of `border` pixels.
void checkPanel(const renderer::FrameReadback& frame, std::uint32_t border) {
    const std::uint32_t inside = border - 2;
    const std::uint32_t past = border + 1;
    checkColor(frame, 20, 20, kCorner);
    checkColor(frame, 20 + inside, 20 + inside, kCorner);
    checkColor(frame, 119, 79, kCorner);
    checkColor(frame, 119 - inside, 79 - inside, kCorner);
    checkColor(frame, 20 + past + 2, 21, kEdge);
    checkColor(frame, 119 - past - 2, 78, kEdge);
    checkColor(frame, 21, 20 + past + 2, kEdge);
    checkColor(frame, 70, 50, kCenter);
    checkColor(frame, 119 - past - 4, 79 - past - 4, kCenter);
    CHECK(displayCode(frame, 19, 50) == std::array{0, 0, 0});
    CHECK(displayCode(frame, 120, 50) == std::array{0, 0, 0});
}

} // namespace

TEST_CASE("UI images: a slice keeps its size while the rest stretches") {
    using namespace render_2d;
    TextFixture t;
    const std::vector<std::uint8_t> texels = panel();
    const auto bytes = std::as_bytes(std::span(texels));
    const std::array mips{std::vector<std::byte>(bytes.begin(), bytes.end())};
    const UiImageData data{
        .width = kSize, .height = kSize, .format = rhi::Format::Rgba8Srgb, .mips = mips};
    unwrap(t.batcher->images().add("panel", data), "ImageStore::add");
    unwrap(t.batcher->images().add("panel", data), "ImageStore::add"); // Replaces a pending one.
    UiTree tree(t.fonts, t.chain, 4);
    const auto root = value(tree.add({}, {.id = "root"}), "root");
    (void)value(tree.add(root, {.kind = UiKind::Image,
                                .id = "panel",
                                .style = {.absolute = UiRect{10, 10, 50, 30}},
                                .image = "panel",
                                .slice = {kBorder, kBorder, kBorder, kBorder}}),
                "panel");
    tree.layout({kExtent.width, kExtent.height, 2.0});
    for (int frame = 0; frame < 3; ++frame) { // The upload, and frames without one.
        t.batcher->clear();
        tree.draw(*t.batcher);
        checkPanel(t.renderOverlay(kExtent, rhi::DisplayEncoding::Sdr), 2 * kBorder);
    }
}

TEST_CASE("UI images: a document names a cooked texture by GUID") {
    const Guid guid = deriveGuid(Guid{}, "ui-panel");
    const Guid missing = deriveGuid(Guid{}, "ui-missing");
    const ScratchDir directory("ui-image");
    CookOutput output(directory.path());
    output.add(guid, runtime::cooked::AssetType::Texture,
               runtime::writeKtx2(cooker::encodeRgba8(kSize, kSize, panel(),
                                                      cooker::TextureRole::Color, nullptr)));
    output.finish();
    const auto assets = value(runtime::AssetLibrary::open(directory.path()), "AssetLibrary::open");

    TextFixture t;
    const runtime::UiFonts fonts;
    const auto actions = value(runtime::ActionMap::create({}), "ActionMap::create");
    auto ui = value(runtime::UiRuntime::load(
                        std::format(R"({{"root": {{"kind": "box", "id": "root", "children": [
                {{"kind": "image", "id": "panel", "image": "{}", "slice": [4, 4, 4, 4],
                  "style": {{"absolute": {{"x": 20, "y": 20, "width": 100, "height": 60}}}}}},
                {{"kind": "image", "id": "missing", "image": "{}",
                  "style": {{"absolute": {{"x": 130, "y": 20, "width": 20, "height": 20}}}}}}]}}}})",
                                    toString(guid), toString(missing)),
                        fonts, actions),
                    "UiRuntime::load");
    ui.loadImages(assets, *t.batcher);
    ui.layout({kExtent.width, kExtent.height, 1.0});
    t.batcher->clear();
    ui.tree().draw(*t.batcher);
    const auto frame = t.renderOverlay(kExtent, rhi::DisplayEncoding::Sdr);
    checkPanel(frame, kBorder);
    CHECK(displayCode(frame, 140, 30) == std::array{255, 0, 255});
}

} // namespace kagami::test
