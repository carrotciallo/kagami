// SPDX-License-Identifier: Apache-2.0
// Pictures of the component gallery (RFC 0006 §5.1) at content scales 1 and 2: at rest, and in the
// states that need the pointer or keys.

#include "gallery_fixture.hpp"
#include "golden.hpp"
#include "text_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <string>

namespace kagami::test {
namespace {

/// An error that shows when one flips between two pictures, and the share of pixels that may have
/// one: drivers round differently at the edges of glyphs.
constexpr float kVisible = 0.1F;
constexpr double kVisibleShare = 0.0002;

struct Pictures {
    TextFixture t;

    /// `act` brings a new page into the state to show, at the content scales 1 to `scales`.
    template <typename Page, typename Act>
    void check(const std::string& name, std::uint32_t scales, const Act& act) {
        for (std::uint32_t scale = 1; scale <= scales; ++scale) {
            const std::array font{t.chain.back()}; // Noto Sans SC alone, as in the editor.
            Page page(t.fonts, font);
            page.viewport = {800 * scale, 700 * scale, static_cast<double>(scale)};
            page.frame();
            page.frame(); // Lists need a layout for their rows.
            act(page);
            page.frame();
            page.tree.advance(1.0F);      // Past the fades.
            for (int i = 0; i < 2; ++i) { // The second pass has the glyphs the first one asked for.
                t.batcher->clear();
                page.tree.draw(*t.batcher);
                t.atlas->waitForGlyphs();
            }
            const auto shown = compareGolden(
                std::format("widgets_{}_{}x", name, scale),
                t.renderOverlay({.width = page.viewport.width, .height = page.viewport.height},
                                rhi::DisplayEncoding::Sdr));
            const auto wrong =
                std::ranges::count_if(shown.error, [](float e) { return e > kVisible; });
            CAPTURE(name);
            CAPTURE(scale);
            MESSAGE(name << " " << scale << "x: mean FLIP " << shown.mean << ", " << wrong
                         << " pixels differ visibly");
            CHECK(static_cast<double>(wrong) <=
                  kVisibleShare * page.viewport.width * page.viewport.height);
        }
    }
};

} // namespace

TEST_CASE("widgets: the gallery looks as its goldens") {
    Pictures pictures;
    pictures.check<GalleryFixture>("rest", 2, [](GalleryFixture&) {});
    pictures.check<GalleryFixture>("menu", 2, [](GalleryFixture& page) {
        page.click("gallery-search");
        page.type("灯 light");
        page.click("gallery-open-menu");
        page.click("gallery-add");
        page.click("gallery-light");
        page.over("gallery-spot");
    });
    pictures.check<GalleryFixture>("hint", 1, [](GalleryFixture& page) {
        page.click("gallery-toast-good");
        page.click("gallery-toast-bad");
        page.press(platform::KeyCode::Tab);
        page.over("gallery-revert");
        page.frame();
        page.frame(0.6F);
    });
    pictures.check<GalleryFixture>("dialog", 1, [](GalleryFixture& page) {
        page.click("gallery-open-dialog");
        page.over("gallery-lose");
        page.button(true);
    });
    pictures.check<GalleryFixture>("focus", 1, [](GalleryFixture& page) {
        page.click("gallery-hint");
        page.type("Lantern 灯笼");
        page.over("gallery-primary");
    });
}

TEST_CASE("widgets: the data components look as their goldens") {
    Pictures pictures;
    pictures.check<DataFixture>("data", 2, [](DataFixture& page) {
        page.click("data-table-column-1");
        page.click("data-table-4");
        page.over("data-graph-plot");
    });
    pictures.check<DataFixture>("color", 2, [](DataFixture& page) {
        page.click("data-grid-shadows");
        page.click("data-outliner-2-fold");
        page.click("data-grid-color");
    });
}

TEST_CASE("widgets: docked panels look as their goldens") {
    Pictures pictures;
    pictures.check<DockFixture>("dock", 2, [](DockFixture&) {});
    pictures.check<DockFixture>("dock_drag", 1, [](DockFixture& page) {
        page.over("sample-dock-tab-history");
        page.button(true);
        page.tree.route(platform::MouseMoveEvent{480, 480});
        page.frame();
    });
}

} // namespace kagami::test
