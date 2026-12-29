// SPDX-License-Identifier: Apache-2.0
// The debug panel of Mirror-0 (docs/ui.md §7), driven by keys and the pointer.
#include "debug_panel_fixture.hpp"
#include "editor_font.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <string>

namespace kagami::test {
namespace {
namespace p = platform;

struct Fixture : DebugPanelFixture {
    Fixture() : DebugPanelFixture(editorFont().fonts, editorFont().chain, editorFont().numbers) {
        frame();
    }

    /// Whether some node in view shows this text.
    [[nodiscard]] bool shows(std::string_view text) {
        const auto& tree = panel.tree();
        return std::ranges::any_of(tree.nodes(), [&](render_2d::UiNodeId id) {
            return tree.visible(id) && tree.describe(id)->text == text;
        });
    }
};

} // namespace

TEST_CASE("F3 shows the debug panel, and hidden it takes no input") {
    Fixture f;
    CHECK_FALSE(f.shown);
    f.move(100, 100);
    CHECK_FALSE(f.button(true));
    CHECK_FALSE(f.button(false));
    f.toggle();
    CHECK(f.shown);
    CHECK(f.shows("2560 x 1440"));
    CHECK(f.shows("visibility"));
    CHECK(f.shows("3.500")); // 350,000 ticks of 10 ns.
    f.toggle();
    CHECK_FALSE(f.shown);
    f.toggle();
    f.click("debug-close-statistics");
    CHECK_FALSE(f.shown);
}

TEST_CASE("the debug panel leaves the scene its input, except over itself and while one types") {
    Fixture f;
    f.toggle();
    CHECK_FALSE(f.key(p::KeyCode::W));
    f.move(700, 300);
    CHECK_FALSE(f.button(true));
    CHECK_FALSE(f.button(false));
    CHECK_FALSE(f.panel.route(p::ScrollEvent{.dx = 0, .dy = 1}));
    f.move(100, 60);
    CHECK(f.panel.route(p::ScrollEvent{.dx = 0, .dy = 1}));
    CHECK(f.panel.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
    CHECK_FALSE(f.panel.route(p::MouseButtonEvent{p::MouseButton::Right, false}));

    f.click("statistics-filter");
    CHECK(f.key(p::KeyCode::W));
    CHECK(f.panel.route(p::TextInputEvent{p::Commit{"restir"}}));
    f.frame();
    f.frame();
    CHECK(f.shows("restir_gi"));
    CHECK_FALSE(f.shows("visibility"));
    CHECK(f.shows("GPU passes, ms"));
    f.move(700, 300); // A press on the scene gives the keys back to it.
    CHECK_FALSE(f.button(true));
    CHECK_FALSE(f.key(p::KeyCode::W));
}

TEST_CASE("the numbers of the debug panel change slowly enough to read, and its sections fold") {
    Fixture f;
    f.toggle();
    f.stats.ev100 = 3.25F;
    f.frame();
    CHECK(f.shows("9.50"));
    for (int i = 0; i < 40; ++i) {
        f.frame();
    }
    CHECK(f.shows("3.25"));
    f.click("statistics-row-0-fold");
    CHECK_FALSE(f.shows("3.25"));
    CHECK(f.shows("visibility"));
}

TEST_CASE("the debug panel moves by its header") {
    Fixture f;
    f.toggle();
    const auto header = f.rect("debug-header-statistics");
    f.move(header.x + header.width - 20, header.y + 10);
    CHECK(f.button(true));
    f.move(header.x + header.width + 180, header.y + 40);
    CHECK(f.button(false));
    f.frame();
    CHECK(f.rect("debug-header-statistics").x == header.x + 200);
}

} // namespace kagami::test
