// SPDX-License-Identifier: Apache-2.0
// The components that show data (RFC 0006 §5.1), driven through their gallery page.
#include "editor_font.hpp"
#include "gallery_fixture.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <string>

namespace kagami::test {
namespace {

struct Fixture : DataFixture {
    Fixture() : DataFixture(editorFont().fonts, editorFont().chain, editorFont().numbers) {}

    [[nodiscard]] bool selected(std::string_view row) const {
        return node(row).paint.fill == w::theme::kSelected;
    }
    [[nodiscard]] bool exists(std::string_view id) const { return tree.find(id).isValid(); }
};

} // namespace

TEST_CASE("tables have nodes only for the rows in view, and an idle page changes nothing") {
    Fixture f;
    CHECK_FALSE(f.frame());
    CHECK(f.exists("data-table-0"));
    CHECK_FALSE(f.exists("data-table-100"));
    const std::size_t nodes = f.tree.nodes().size();
    f.over("data-table");
    f.tree.route(p::ScrollEvent{.dx = 0, .dy = -100});
    f.frame();
    CHECK_FALSE(f.exists("data-table-0"));
    CHECK(f.shown("data-table-140"));
    CHECK(f.tree.nodes().size() < nodes + 40);

    f.viewport = {3840, 2160, 1.0};
    f.frame();
    f.frame();
    CHECK(f.shown("data-table-170"));
}

TEST_CASE("tables sort by a column and move the border between two") {
    Fixture f;
    f.click("data-table-column-2");
    CHECK(f.node("data-table-0-cell-2").text == "2 KiB");
    f.click("data-table-column-2");
    CHECK_FALSE(f.exists("data-table-0"));
    CHECK(f.node("data-table-column-2-title").textStyle.color == w::theme::kPrimary);

    f.click("data-table-column-0");
    const float before = f.rect("data-table-0-cell-1").x;
    f.drag("data-table-column-1-border", 30, 0);
    CHECK(f.rect("data-table-0-cell-1").x == before + 30);
    CHECK(f.rect("data-table-column-1-cell").x == before + 30);
    f.drag("data-table-column-2-border", -500, 0); // The column before keeps a little room.
    CHECK(f.rect("data-table-0-cell-1").width == 32.0F);
}

TEST_CASE("tables select with the pointer, with Control and with Shift") {
    Fixture f;
    f.click("data-table-2");
    CHECK(f.tree.focused() == f.tree.find("data-table"));
    f.hold(p::KeyCode::LeftShift, true);
    f.click("data-table-5");
    CHECK(f.selected("data-table-2"));
    CHECK(f.selected("data-table-4"));
    f.press(p::KeyCode::Up);
    CHECK_FALSE(f.selected("data-table-5"));
    CHECK(f.selected("data-table-4"));
    f.hold(p::KeyCode::LeftShift, false);
    f.hold(p::KeyCode::LeftControl, true);
    f.click("data-table-3");
    f.hold(p::KeyCode::LeftControl, false);
    CHECK_FALSE(f.selected("data-table-3"));
    CHECK(f.selected("data-table-2"));
    f.click("data-table-6");
    CHECK_FALSE(f.selected("data-table-2"));

    f.press(p::KeyCode::End);
    CHECK(f.shown("data-table-9999"));
    CHECK(f.selected("data-table-9999"));
    f.press(p::KeyCode::PageUp);
    CHECK(f.shown("data-table-9999")); // At the lower edge now, or just above it.
    f.press(p::KeyCode::Home);
    CHECK(f.selected("data-table-0"));
}

TEST_CASE("trees fold with the pointer and the arrow keys") {
    Fixture f;
    REQUIRE(f.selected("data-outliner-5"));
    CHECK(f.rect("data-outliner-5-cell-0").x > f.rect("data-outliner-4-cell-0").x);
    f.click("data-outliner-2-fold");
    CHECK_FALSE(f.exists("data-outliner-3"));
    CHECK_FALSE(f.exists("data-outliner-5"));
    CHECK(f.shown("data-outliner-6"));
    CHECK_FALSE(f.selected("data-outliner-2")); // Folding selects nothing,

    f.press(p::KeyCode::Right); // but the keys go on from there.
    CHECK(f.selected("data-outliner-5"));
    f.press(p::KeyCode::Right);
    CHECK(f.selected("data-outliner-3"));
    f.press(p::KeyCode::Left);
    CHECK(f.selected("data-outliner-2"));
    f.press(p::KeyCode::Left);
    CHECK_FALSE(f.exists("data-outliner-3"));
    f.press(p::KeyCode::Enter);
    CHECK(f.node("toast-0-text").text == "Opened row 2");
    f.click("data-outliner-7-fold"); // Nothing to fold: a click on the row.
    CHECK(f.selected("data-outliner-7"));
}

TEST_CASE("trees move a row onto another, also after it has scrolled out of view") {
    Fixture f;
    const auto from = f.rect("data-outliner-7");
    const auto to = f.rect("data-outliner-2");
    f.drag("data-outliner-7", 0, to.y - from.y);
    CHECK(f.node("toast-0-text").text == "Moved row 7 onto row 2");

    f.over("data-outliner-7");
    f.button(true);
    f.tree.route(p::MouseMoveEvent{from.x + 50.0, from.y - 40.0});
    f.tree.route(p::ScrollEvent{.dx = 0, .dy = -20});
    f.frame();
    CHECK_FALSE(f.shown("data-outliner-7"));
    f.over("data-outliner-30");
    f.button(false);
    CHECK(f.node("toast-1-text").text == "Moved row 7 onto row 30");
    CHECK_FALSE(f.exists("data-outliner-7"));
}

TEST_CASE("property grids edit values, mark them and bring them back") {
    Fixture f;
    CHECK_FALSE(f.shown("data-grid-position-revert"));
    f.drag("data-grid-position-x", 25, 0);
    CHECK(f.node("data-grid-position-x-value").text == "1.500");
    REQUIRE(f.shown("data-grid-position-revert"));
    f.click("data-grid-position-revert");
    CHECK(f.node("data-grid-position-x-value").text == "1.250");
    CHECK_FALSE(f.shown("data-grid-position-revert"));

    f.click("data-grid-shadows");
    CHECK(f.node("data-grid-shadows").value == 0.0F);
    CHECK(f.shown("data-grid-shadows-revert"));
    f.click("data-grid-kind");
    f.click("data-grid-kind-2");
    CHECK(f.node("data-grid-kind-value").text == "Rect");
    CHECK(f.shown("data-grid-kind-revert"));
    f.click("data-grid-name");
    f.type("!");
    CHECK_FALSE(f.shown("data-grid-name-revert")); // Not before Enter.
    f.press(p::KeyCode::Enter);
    CHECK(f.shown("data-grid-name-revert"));

    f.click("data-grid-light");
    CHECK_FALSE(f.shown("data-grid-shadows"));
    CHECK(f.shown("data-grid-position-x"));
}

TEST_CASE("property grids keep the nodes, the drag and the typed text of what stays") {
    Fixture f;
    const auto root = w::Kit(f.tree).add(f.root, {.id = "own", .height = 300});
    w::PropertyGrid grid(f.tree, root, "grid");
    const auto number = [](double value) { return w::Numbers{.values = {value}}; };
    grid.show(
        {{.id = "a",
          .title = "A",
          .properties = {{.id = "one", .label = "One", .value = number(1)},
                         {.id = "color", .label = "Color", .value = w::Color{1, 0, 0}}}},
         {.id = "b", .title = "B", .properties = {{.id = "two", .label = "Two", .value = true}}}});
    f.frame();
    const auto one = f.tree.find("grid-one");
    REQUIRE(f.exists("grid-color-picker"));
    REQUIRE(f.tree.focus(one));

    // Another object has the first number too, in another place, and a number for `two`.
    grid.show({{.id = "b",
                .title = "B",
                .properties = {{.id = "two", .label = "Two", .value = number(2)}}},
               {.id = "a",
                .title = "A",
                .properties = {{.id = "three", .label = "Three", .value = std::string("3")},
                               {.id = "one", .label = "One", .value = number(1)}}}});
    f.frame();
    CHECK(f.tree.find("grid-one") == one);
    CHECK(f.tree.focused() == one);
    CHECK(f.node("grid-two-value").text == "2.000");
    CHECK(f.rect("grid-b").y < f.rect("grid-a").y);
    CHECK(f.rect("grid-three").y < f.rect("grid-one").y);
    CHECK_FALSE(f.exists("grid-color-picker"));
}

TEST_CASE("property grids mark what differs, and say how a number changed") {
    Fixture f;
    const auto root = w::Kit(f.tree).add(f.root, {.id = "own", .height = 400});
    w::PropertyGrid grid(f.tree, root, "grid");
    w::PropertySection section{.id = "a", .title = "A", .removable = true};
    section.properties = {
        {.id = "place", .label = "P", .value = w::Numbers{.values = {1, 2, 3}}, .mixed = 2},
        {.id = "on", .label = "On", .value = true, .mixed = 1},
        {.id = "kind",
         .label = "Kind",
         .value = w::Option{.options = {"One", "Two"}, .selected = 1},
         .mixed = 1},
        {.id = "color", .label = "Color", .value = w::Color{1, 0, 0}, .mixed = 1},
        {.id = "asset", .label = "Asset", .value = w::Reference{.name = "vase", .icon = {}}},
        {.id = "power",
         .label = "Power",
         .value = w::Numbers{.values = {12345.678}, .adaptive = true, .unit = "lm"}}};
    grid.show({section});
    f.frame();
    CHECK(f.node("grid-place-x-value").text == "1.000");
    CHECK(f.node("grid-place-y-value").text == w::kMixed);
    CHECK(f.node("grid-kind-value").text == w::kMixed);
    CHECK(f.node("grid-color-value").text == w::kMixed);
    CHECK(f.node("grid-power-value").text == "12346");

    std::vector<w::PropertyEdit> edits;
    const auto take = [&] {
        for (const auto& event : f.events) {
            if (auto edit = grid.handle(event)) {
                edits.push_back(std::move(*edit));
            }
        }
    };
    const auto click = [&](std::string_view id) {
        edits.clear();
        f.over(id);
        f.button(true);
        take();
        f.button(false);
        take();
        REQUIRE(edits.size() == 1);
        return edits.front();
    };
    const auto place = f.rect("grid-place-y");
    f.over("grid-place-y");
    f.button(true);
    take();
    f.tree.route(p::MouseMoveEvent{place.x + (place.width / 2.0) + 50.0, place.y + 2.0});
    f.frame();
    take();
    f.button(false);
    take();
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].part == 1);
    CHECK(edits[0].moved.value_or(0.0) == doctest::Approx(0.5));

    CHECK(click("grid-asset").id == "asset");
    const auto removed = click("grid-a-remove");
    CHECK(removed.id == "a");
    CHECK_FALSE(removed.value);
    CHECK(f.shown("grid-asset")); // The owner takes it away.
}

TEST_CASE("color fields pick by saturation, value and hue, and by a hex number") {
    Fixture f;
    CHECK(f.node("data-grid-color-value").text == "#FFCE84");
    f.click("data-grid-color");
    REQUIRE(f.shown("data-grid-color-pad"));
    f.drag("data-grid-color-pad", 500, -500); // Its corner: the pure hue.
    CHECK(f.node("data-grid-color-value").text == "#FF9A00");
    f.drag("data-grid-color-pad", 0, 500); // Black.
    CHECK(f.node("data-grid-color-value").text == "#000000");
    f.drag("data-grid-color-pad", 500, -500); // It remembers the hue.
    CHECK(f.node("data-grid-color-value").text == "#FF9A00");
    f.drag("data-grid-color-hue", -500, 0);
    CHECK(f.node("data-grid-color-value").text == "#FF0000");
    CHECK(f.node("data-grid-color-hex").text == "#FF0000");

    f.click("data-grid-color-hex");
    REQUIRE(f.tree.selectAll(f.tree.find("data-grid-color-hex")));
    f.type("80");
    CHECK(f.node("data-grid-color-hex").paint.border == w::theme::kDanger);
    CHECK(f.node("data-grid-color-value").text == "#FF0000");
    f.type("80ff");
    CHECK(f.node("data-grid-color-hex").paint.border == 0U);
    CHECK(f.node("data-grid-color-value").text == "#8080FF");
    CHECK(f.node("data-grid-color-B-value").text == "1.000");
    CHECK(f.node("data-grid-color-R-value").text == "0.216");
    f.press(p::KeyCode::Escape);
    f.frame();
    CHECK_FALSE(f.shown("data-grid-color-pad"));
    CHECK(f.shown("data-grid-color-revert"));
}

TEST_CASE("graphs follow their samples and show the ones under the pointer") {
    Fixture f;
    CHECK(f.node("data-graph-top").text == "0 to 20 ms");
    f.gallery.push(42.0F);
    CHECK(f.frame());
    CHECK_FALSE(f.frame());
    CHECK(f.node("data-graph-top").text == "0 to 50 ms");
    CHECK(f.node("data-graph-0-value").text == "42.0 ms");
    CHECK(f.node("data-graph-1-value").text == "16.8 ms");
    f.over("data-graph-plot");
    CHECK(f.frame());
    CHECK(f.node("data-graph-0-value").text != "42.0 ms");
    const auto plot = f.rect("data-graph-plot");
    f.tree.route(p::MouseMoveEvent{plot.x + 2.0, plot.y + 60.0}); // Before the first sample.
    CHECK(f.frame());
    CHECK(f.node("data-graph-0-value").text == "-");
}

} // namespace kagami::test
