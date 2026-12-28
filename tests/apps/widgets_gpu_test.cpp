// SPDX-License-Identifier: Apache-2.0
// Pictures of the component gallery (RFC 0006 §5.1) at content scales 1 and 2: at rest, and in the
// states that need the pointer or keys.

#include "gallery_fixture.hpp"
#include "widget_pictures.hpp"

#include <doctest/doctest.h>

namespace kagami::test {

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
    pictures.check<GalleryFixture>("palette", 2, [](GalleryFixture& page) {
        page.click("gallery-open-palette");
        page.press(platform::KeyCode::Down);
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
