// SPDX-License-Identifier: Apache-2.0
// Docked and floating panels (RFC 0006 §5.1): their layout alone, and driven through their page.
#include "dock_layout.hpp"
#include "editor_font.hpp"
#include "gallery_fixture.hpp"

#include <kagami/core/random.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace kagami::test {
namespace {

using w::DockLayout;
using w::DockSide;

constexpr ui::UiRect kArea{0, 0, 1000, 600};

ui::UiRect placeOf(const DockLayout& layout, std::string_view panel) {
    const auto places = layout.place(kArea);
    const auto node = layout.groupOf(panel);
    REQUIRE(node.has_value());
    const auto found =
        std::ranges::find(places.groups, node.value_or(0), &DockLayout::PlacedGroup::node);
    return found == places.groups.end() ? ui::UiRect{} : found->rect;
}

DockLayout threePanels() {
    DockLayout layout;
    layout.dock("left", w::DockEdge{.side = DockSide::Left, .size = 200});
    layout.dock("right", w::DockEdge{.side = DockSide::Right, .size = 300});
    layout.dock("below", w::DockBeside{.node = layout.groupOf("left").value_or(0),
                                       .side = DockSide::Bottom,
                                       .size = 100});
    return layout;
}

struct Fixture : DockFixture {
    Fixture() : DockFixture(editorFont().fonts, editorFont().chain, editorFont().numbers) {}

    [[nodiscard]] std::string group(std::string_view panel) const {
        std::string out;
        const auto& layout = gallery.dock().layout();
        for (const auto& tab : layout.group(layout.groupOf(panel).value_or(0)).tabs) {
            out += tab.panel + ' ';
        }
        return out;
    }
    /// Carries the tab of `panel` to a point of the window and holds it there.
    void carry(std::string_view panel, double x, double y) {
        over("sample-dock-tab-" + std::string(panel));
        button(true);
        tree.route(p::MouseMoveEvent{x * viewport.scale, y * viewport.scale});
        frame();
        frame();
    }
    void move(std::string_view panel, double x, double y) {
        carry(panel, x, y);
        button(false);
        frame();
    }
};

} // namespace

TEST_CASE("docked panels share the area around the center") {
    DockLayout layout = threePanels();
    CHECK((placeOf(layout, "left") == ui::UiRect{0, 0, 200, 496}));
    CHECK((placeOf(layout, "below") == ui::UiRect{0, 500, 200, 100}));
    CHECK((placeOf(layout, "right") == ui::UiRect{700, 0, 300, 600}));
    CHECK((layout.place(kArea).center == ui::UiRect{204, 0, 492, 600}));

    // The center takes what a larger window gives, and keeps some room in a small one.
    CHECK(layout.place({0, 0, 2000, 600}).center.width == 1492.0F);
    CHECK(layout.place({0, 0, 300, 600}).center.width == doctest::Approx(DockLayout::kLeast));

    layout.setOpen("left", false);
    CHECK((placeOf(layout, "below") == ui::UiRect{0, 0, 200, 600}));
    layout.setOpen("below", false);
    CHECK((layout.place(kArea).center == ui::UiRect{0, 0, 696, 600}));
    layout.setOpen("left", true);
    CHECK((placeOf(layout, "left") == ui::UiRect{0, 0, 200, 600})); // Where it was.
}

TEST_CASE("dividers move until a neighbor has only a little room left") {
    DockLayout layout = threePanels();
    layout.settle(kArea);
    const auto divider = layout.place(kArea).dividers.front();
    CHECK(layout.moveDivider(divider, 50) == 50.0F);
    CHECK(placeOf(layout, "left").width == 250.0F);
    CHECK(layout.place(kArea).center.width == 442.0F);
    CHECK(layout.moveDivider(divider, -500) == -170.0F);
    CHECK(placeOf(layout, "below").width == DockLayout::kLeast);
}

TEST_CASE("a layout reads back what it saved, and refuses broken text") {
    DockLayout layout = threePanels();
    layout.dock("tab", w::DockInto{.node = layout.groupOf("left").value_or(0), .index = 0});
    layout.dock("above", w::DockFloat{.rect = {100, 50, 320.5F, 200}});
    layout.setOpen("right", false);
    const std::string text = layout.save();
    std::vector<std::string> panels{"left", "right", "below", "tab", "above"};
    const auto read = DockLayout::parse(text, panels);
    REQUIRE(read);
    CHECK(read->save() == text);

    panels.erase(panels.begin()); // One is gone, and another one is new.
    panels.emplace_back("new");
    const auto other = DockLayout::parse(text, panels);
    REQUIRE(other);
    CHECK_FALSE(other->groupOf("left"));
    CHECK(other->groupOf("new"));
    CHECK_FALSE(other->isOpen("new"));
    CHECK(other->isOpen("tab"));

    for (std::size_t length = 0; length + 1 < text.size(); ++length) { // Cut off anywhere.
        const auto cut = DockLayout::parse(std::string_view(text).substr(0, length), panels);
        if (cut) {
            CHECK((cut->place(kArea).center.width > 0.0F));
        }
    }
    for (const std::string body :
         {"center 0\ncenter 0", "row 0 2\ncenter 0", "group 0 0 left",
          "row 0 2\ncenter 0\ngroup nan 0 tab", "row 0 0", "center -1", "center 0\nfloat 0 0 9",
          "center 0\nfloat 0 0 9 9\ncenter 0", "row 0 3\ncenter 0\ngroup 9 0 tab\ngroup 9 0 tab"}) {
        CAPTURE(body);
        CHECK_FALSE(DockLayout::parse("kagami-dock 1\n" + body, panels));
    }
}

TEST_CASE("random moves keep every panel and fill the area") {
    const std::array<std::string, 6> panels{"a", "b", "c", "d", "e", "f"};
    DockLayout layout;
    for (const auto& panel : panels) {
        layout.dock(panel, w::DockEdge{.side = DockSide::Left, .size = 90});
    }
    Pcg32 random(7, 1);
    const auto below = [&](std::uint32_t end) { return random.nextBounded(end); };
    for (int step = 0; step < 3000; ++step) {
        CAPTURE(step);
        layout.settle(kArea);
        const auto side = static_cast<DockSide>(below(4));
        const auto& panel = panels.at(below(6));
        const auto places = layout.place(kArea);
        const bool center = places.groups.empty() || below(4) == 0;
        const auto onto =
            center ? DockLayout::PlacedGroup{.node = layout.center()}
                   : places.groups[below(static_cast<std::uint32_t>(places.groups.size()))];
        switch (below(6)) {
        case 0:
            layout.setOpen(panel, below(3) != 0);
            break;
        case 1:
            layout.dock(panel, w::DockEdge{.side = side, .size = 120});
            break;
        case 2:
            layout.dock(panel, w::DockFloat{.rect = {900, 10, 300, 200}});
            break;
        case 3:
            if (!center) {
                layout.dock(panel, w::DockInto{.node = onto.node, .index = below(4)});
            }
            break;
        default:
            if (!onto.floating) {
                layout.dock(panel, w::DockBeside{.node = onto.node, .side = side, .size = 100});
            }
            break;
        }
        const auto now = layout.place(kArea);
        float covered = now.center.width * now.center.height;
        for (const auto& divider : now.dividers) {
            covered += divider.rect.width * divider.rect.height;
        }
        for (const auto& group : now.groups) {
            CHECK(group.rect.x + group.rect.width <= 1000.01F);
            covered += group.floating ? 0.0F : group.rect.width * group.rect.height;
        }
        CHECK(covered == doctest::Approx(1000.0 * 600.0).epsilon(0.001));
        std::size_t found = 0;
        for (const auto& each : panels) {
            found += layout.groupOf(each) ? 1U : 0U;
        }
        CHECK(found == panels.size());
        const auto read = DockLayout::parse(layout.save(), panels);
        REQUIRE(read);
        CHECK(read->save() == layout.save());
    }
}

TEST_CASE("tabs bring a panel to the front and close it, and the view of the rest stays") {
    Fixture f;
    CHECK_FALSE(f.frame());
    CHECK(f.shown("sample-console-0"));
    CHECK_FALSE(f.shown("sample-frame-0"));
    f.click("sample-dock-tab-frame");
    CHECK(f.shown("sample-frame-0"));
    CHECK_FALSE(f.shown("sample-console-0"));
    f.click("sample-dock-close-frame");
    CHECK(f.shown("sample-console-0"));
    const float before = f.rect("sample-view").height;
    f.click("sample-dock-close-console");
    CHECK(f.rect("sample-view").height > before);
    f.click("sample-restore");
    CHECK(f.shown("sample-console-0"));
    CHECK(f.rect("sample-view").height == before);
}

TEST_CASE("a carried tab shows where its panel goes, and the panel keeps what it holds") {
    Fixture f;
    f.click("sample-search");
    f.type("roof");
    const auto view = f.rect("sample-dock-center");
    f.carry("assets", view.x + (view.width * 0.8), view.y + (view.height * 0.5));
    CHECK(f.shown("sample-dock-preview"));
    f.press(p::KeyCode::Escape); // Gives up.
    f.button(false);
    CHECK_FALSE(f.shown("sample-dock-preview"));
    CHECK(f.rect("sample-dock-center") == view);

    f.move("assets", view.x + (view.width * 0.9), view.y + (view.height * 0.7)); // Right of it.
    CHECK_FALSE(f.shown("sample-dock-preview"));
    const auto moved = f.rect("sample-dock-frame-assets");
    CHECK(moved.x > view.x);
    CHECK(moved.x + moved.width == view.x + view.width);
    CHECK(f.rect("sample-dock-center").width < view.width);
    CHECK(f.node("sample-search").text == "roof");

    const auto console = f.rect("sample-dock-frame-console");
    f.move("assets", console.x + (console.width / 2), console.y + (console.height * 0.55));
    CHECK(f.group("assets") == "console frame assets ");
    CHECK(f.shown("sample-search"));
    CHECK(f.node("sample-search").text == "roof");
    f.move("assets", console.x + 4, console.y + 10); // Before the first tab.
    CHECK(f.group("assets") == "assets console frame ");
    f.move("console", 2, 300); // The left side of all.
    CHECK(f.rect("sample-dock-frame-console").x == 0.0F);
    CHECK(f.rect("sample-dock-frame-console").height == 700.0F);
}

TEST_CASE("floating panels move, grow and come to the front") {
    Fixture f;
    f.viewport = {1600, 1400, 2.0};
    f.frame();
    f.frame();
    const auto start = f.rect("sample-dock-frame-history");
    const auto header = f.rect("sample-dock-header-history");
    const auto pull = [&](double x, double y, double dx, double dy) {
        f.tree.route(p::MouseMoveEvent{x, y});
        f.button(true);
        f.tree.route(p::MouseMoveEvent{x + dx, y + dy});
        f.frame();
        f.button(false);
        f.frame();
    };
    pull(header.x + header.width - 12, header.y + 20, 60, 30);
    const auto moved = f.rect("sample-dock-frame-history");
    CHECK(moved.x == start.x + 60);
    CHECK(moved.y == start.y + 30);
    pull(moved.x + moved.width, moved.y + moved.height, 40, -2000);
    const auto sized = f.rect("sample-dock-frame-history");
    CHECK(sized.width == moved.width + 40);
    CHECK(sized.height == 200.0F); // The least.

    const auto view = f.rect("sample-dock-center");
    f.move("scene", (view.x + (view.width * 0.5)) / 2, (view.y + (view.height * 0.6)) / 2);
    const auto& layout = f.gallery.dock().layout();
    const auto top = [&] { return layout.place({0, 0, 800, 700}).groups.back().node; };
    CHECK(top() == layout.groupOf("scene"));
    f.click("sample-dock-tab-history");
    CHECK(top() == layout.groupOf("history"));
    f.move("history", 795, 300);
    CHECK(top() == layout.groupOf("scene"));
}

TEST_CASE("a divider follows the pointer again only where it left it") {
    Fixture f;
    const auto width = [&] { return f.rect("sample-dock-frame-scene").width; };
    const float before = width();
    std::size_t bar = 0; // The one at the right of the scene panel.
    for (std::size_t i = 0; f.tree.find("sample-dock-divider-" + std::to_string(i)).isValid();
         ++i) {
        bar = f.rect("sample-dock-divider-" + std::to_string(i)).x == before ? i : bar;
    }
    const auto at = f.rect("sample-dock-divider-" + std::to_string(bar));
    const auto to = [&](double x) {
        f.tree.route(p::MouseMoveEvent{x, at.y + 20.0});
        f.frame();
        f.frame();
    };
    to(at.x + 1);
    f.button(true);
    to(at.x + 41);
    CHECK(width() == before + 40);
    to(-300);
    CHECK(width() == DockLayout::kLeast);
    to(20); // Still beside it.
    CHECK(width() == DockLayout::kLeast);
    to(at.x + 1);
    CHECK(width() == before);
    f.button(false);
}

} // namespace kagami::test
