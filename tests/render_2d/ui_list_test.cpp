// SPDX-License-Identifier: Apache-2.0
// Lists with nodes for some rows, keys and points (docs/ui.md §6.2, §6.3).
#include "ui_fixture.hpp"

#include <doctest/doctest.h>

#include <array>
#include <variant>
#include <vector>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;
using kagami::test::Fixture;

namespace {

constexpr p::ResizeEvent kViewport{100, 100, 1.0};

struct ListFixture : Fixture {
    ui::UiNodeId list =
        add({.kind = ui::UiKind::List, .id = "list", .height = 40, .rowHeight = 10, .keys = true});

    ui::UiNodeId row(const char* id) {
        return tree.add(list, {.kind = ui::UiKind::Button, .id = id}).value();
    }
};

} // namespace

TEST_CASE("UI lists place the nodes of some rows and scroll over all of them") {
    ListFixture f;
    REQUIRE(f.tree.setRowCount(f.list, 1000));
    f.tree.layout(kViewport);
    CHECK(f.tree.rowsInView(f.list).begin == 0);
    CHECK(f.tree.rowsInView(f.list).end == 5);

    REQUIRE(f.tree.revealRow(f.list, 500));
    CHECK(f.tree.rowsInView(f.list).begin == 496); // Row 500 is the lowest one.
    CHECK(f.tree.rowsInView(f.list).end == 502);
    const auto a = f.row("a");
    const auto b = f.row("b");
    REQUIRE(f.tree.setRows(f.list, std::array{ui::UiListRow{b, 499}, ui::UiListRow{a, 500}}));
    f.tree.layout(kViewport);
    CHECK(f.top(a) == 30.0F);
    CHECK(f.top(b) == 20.0F);
    CHECK(f.tree.nodes() == std::vector{f.root, f.list, b, a});
    REQUIRE(f.tree.revealRow(f.list, 498));
    f.tree.layout(kViewport);
    CHECK(f.top(b) == 20.0F); // It was in view already.

    // Fewer rows pull the view back.
    REQUIRE(f.tree.setRowCount(f.list, 10));
    CHECK(f.tree.rowsInView(f.list).begin == 5);
    CHECK_FALSE(f.tree.revealRow(f.list, 10));
    f.tree.layout(kViewport);
    CHECK_FALSE(f.tree.visible(a));

    CHECK_FALSE(f.tree.setRows(f.list, std::array{ui::UiListRow{a, 0}}));
    CHECK_FALSE(f.tree.setRows(f.list, std::array{ui::UiListRow{a, 0}, ui::UiListRow{a, 1}}));
    CHECK_FALSE(f.tree.setRowCount(f.root, 1));
}

TEST_CASE("UI children change their order and nothing else") {
    Fixture f;
    const auto a = f.add({.id = "a", .height = 10});
    const auto b = f.add({.id = "b", .height = 20});
    f.tree.layout(kViewport);
    CHECK_FALSE(f.tree.setOrder(f.root, std::array{b}));
    REQUIRE(f.tree.setOrder(f.root, std::array{b, a}));
    f.tree.layout(kViewport);
    CHECK(f.top(b) == 0.0F);
    CHECK(f.top(a) == 20.0F);
}

TEST_CASE("UI text fields with keys report those that do not edit a line") {
    Fixture f;
    const auto field =
        f.add({.kind = ui::UiKind::TextField, .id = "find", .height = 10, .keys = true});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    (void)f.tree.takeEvents();
    CHECK(f.press(p::KeyCode::Down));
    CHECK(f.tree.route(p::KeyRepeatEvent{.key = p::KeyCode::PageUp}));
    CHECK(f.press(p::KeyCode::Left)); // The caret.
    const auto events = f.tree.takeEvents();
    REQUIRE(events.size() == 2);
    CHECK(events[0].kind == ui::UiEventKind::Key);
    CHECK(events[0].value == ui::UiValue{ui::UiKey::Down});
    CHECK(events[1].value == ui::UiValue{ui::UiKey::PageUp});
}

TEST_CASE("UI lists with keys hold the focus of their rows and report the keys") {
    ListFixture f;
    f.row("a");
    const auto after = f.add({.kind = ui::UiKind::Button, .id = "after", .height = 10});
    f.tree.layout(kViewport);
    f.click(50, 5);
    CHECK(f.tree.focused() == f.list);
    auto events = f.tree.takeEvents();
    REQUIRE(events.size() == 2);
    CHECK(events[0].kind == ui::UiEventKind::FocusChanged);
    CHECK(events[0].id == "list");
    CHECK(events[1].kind == ui::UiEventKind::Activate);
    CHECK(events[1].id == "a");

    CHECK(f.press(p::KeyCode::Down));
    CHECK(f.press(p::KeyCode::End));
    CHECK(f.tree.route(p::KeyRepeatEvent{.key = p::KeyCode::Up}));
    CHECK(f.tree.gamepad(p::GamepadButton::DpadLeft));
    CHECK(f.press(p::KeyCode::Enter));
    events = f.tree.takeEvents();
    REQUIRE(events.size() == 5);
    CHECK(events[0].value == ui::UiValue{ui::UiKey::Down});
    CHECK(events[1].value == ui::UiValue{ui::UiKey::End});
    CHECK(events[2].value == ui::UiValue{ui::UiKey::Up});
    CHECK(events[3].value == ui::UiValue{ui::UiKey::Left});
    CHECK(events[4].kind == ui::UiEventKind::Activate);
    CHECK(events[4].id == "list");

    // Tab passes the rows, and a press beside them comes back to the list.
    CHECK(f.press(p::KeyCode::Tab));
    CHECK(f.tree.focused() == after);
    f.click(50, 30);
    CHECK(f.tree.focused() == f.list);
}

TEST_CASE("UI areas report where the pointer presses and drags, and stop at their edges") {
    Fixture f;
    f.add({.kind = ui::UiKind::Button, .id = "pad", .height = 50, .area = true});
    f.tree.layout(kViewport);
    const auto points = [&] {
        std::vector<ui::UiPoint> found;
        for (const auto& event : f.tree.takeEvents()) {
            if (event.kind == ui::UiEventKind::Point) {
                found.push_back(std::get<ui::UiPoint>(event.value));
            }
        }
        return found;
    };
    f.move(25, 25);
    CHECK(points().empty());
    CHECK(f.tree.pointerIn(f.tree.find("pad")) == ui::UiPoint{0.25F, 0.5F});
    f.button(true);
    f.move(50, 200);
    f.button(false);
    f.move(10, 10);
    CHECK(points() == std::vector{ui::UiPoint{0.25F, 0.5F}, ui::UiPoint{0.5F, 1.0F}});
}
