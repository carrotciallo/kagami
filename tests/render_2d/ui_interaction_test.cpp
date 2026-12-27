// SPDX-License-Identifier: Apache-2.0
// Selection, dragging and transitions of the retained UI (docs/ui.md §6.3, §6.5).
#include "ui_fixture.hpp"

#include <doctest/doctest.h>

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;
using kagami::test::Fixture;
using kagami::test::RecordingWindow;

namespace {

constexpr p::ResizeEvent kViewport{200, 120, 2.0};

} // namespace

TEST_CASE("UI text fields copy, cut, paste and undo with the keyboard") {
    Fixture f;
    RecordingWindow window;
    const auto field = f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 30});
    const auto other = f.add({.kind = ui::UiKind::TextField, .id = "other", .height = 30});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    f.type("你好");
    const auto control = [&](p::KeyCode key) {
        f.press(p::KeyCode::LeftControl);
        CHECK(f.press(key));
        f.release(p::KeyCode::LeftControl);
        f.tree.sync(window);
    };
    control(p::KeyCode::C); // Nothing is selected.
    CHECK(window.textInput);
    CHECK(window.clipboard.empty());
    control(p::KeyCode::A);
    control(p::KeyCode::C);
    CHECK(window.clipboard == "你好");
    CHECK(f.text(field) == "你好");
    control(p::KeyCode::X);
    CHECK(f.text(field).empty());

    CHECK_FALSE(f.tree.route(p::PasteEvent{"unasked"}));
    control(p::KeyCode::V);
    CHECK(window.pastes == 1);
    CHECK(f.tree.route(p::PasteEvent{"one\ntwo"}));
    CHECK(f.text(field) == "one two");
    control(p::KeyCode::Z);
    CHECK(f.text(field).empty());
    f.press(p::KeyCode::LeftShift);
    control(p::KeyCode::Z);
    f.release(p::KeyCode::LeftShift);
    CHECK(f.text(field) == "one two");
    control(p::KeyCode::Z);
    control(p::KeyCode::Y);
    CHECK(f.text(field) == "one two");

    // The answer comes later; it belongs to the field that asked.
    control(p::KeyCode::V);
    REQUIRE(f.tree.focus(other));
    CHECK_FALSE(f.tree.route(p::PasteEvent{"late"}));
    CHECK(f.text(other).empty());
}

TEST_CASE("UI chooses the shape of the pointer, and a drag keeps it") {
    Fixture f;
    RecordingWindow window;
    f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 20});
    f.add(
        {.kind = ui::UiKind::Button, .id = "number", .height = 20, .drag = ui::UiDrag::Horizontal});
    f.add({.kind = ui::UiKind::Button, .id = "button", .height = 20});
    f.tree.layout(kViewport);
    const auto at = [&](double y) {
        f.move(20, y);
        f.tree.sync(window);
        return window.cursor;
    };
    CHECK((at(20) == p::CursorShape::Text));
    CHECK((at(60) == p::CursorShape::ResizeHorizontal));
    CHECK((at(100) == p::CursorShape::Arrow));
    CHECK((at(60) == p::CursorShape::ResizeHorizontal));
    f.button(true);
    CHECK((at(100) == p::CursorShape::ResizeHorizontal));
    f.button(false);
    CHECK((at(100) == p::CursorShape::Arrow));
}

TEST_CASE("UI text fields select with Shift, Ctrl+A and the pointer, and typing replaces it") {
    Fixture f;
    const auto field = f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 30});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    f.type("你好ab");
    f.press(p::KeyCode::LeftShift);
    CHECK(f.press(p::KeyCode::Left));
    CHECK(f.press(p::KeyCode::Left));
    f.release(p::KeyCode::LeftShift);
    f.type("界");
    CHECK(f.text(field) == "你好界");

    f.press(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::A));
    f.release(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::Backspace));
    CHECK(f.text(field).empty());

    f.type("one");
    f.tree.layout(kViewport);
    f.move(1, 20);
    f.button(true);
    f.move(190, 20);
    f.button(false);
    f.type("two");
    CHECK(f.text(field) == "two");

    REQUIRE(f.tree.selectAll(field));
    CHECK(f.press(p::KeyCode::Left)); // Only drops the selection, to its start.
    f.type("0");
    CHECK(f.text(field) == "0two");
}

TEST_CASE("UI drags go down or both ways, with a pointer that shows it") {
    Fixture f;
    RecordingWindow window;
    f.add({.kind = ui::UiKind::Button, .id = "edge", .height = 20, .drag = ui::UiDrag::Vertical});
    f.add({.kind = ui::UiKind::Button, .id = "corner", .height = 20, .drag = ui::UiDrag::Corner});
    f.add({.kind = ui::UiKind::Button, .id = "title", .height = 20, .drag = ui::UiDrag::Move});
    f.tree.layout(kViewport);
    const auto drag = [&](double y) {
        f.move(20, y);
        f.button(true);
        (void)f.tree.takeEvents();
        f.move(40, y + 30);
        f.tree.sync(window);
        f.button(false);
        return f.tree.takeEvents().at(0).value;
    };
    CHECK(std::get<float>(drag(20)) == 15.0F);
    CHECK((window.cursor == p::CursorShape::ResizeVertical));
    CHECK((std::get<ui::UiPoint>(drag(60)) == ui::UiPoint{10, 15}));
    CHECK((window.cursor == p::CursorShape::ResizeCorner));
    CHECK((std::get<ui::UiPoint>(drag(100)) == ui::UiPoint{10, 15}));
    CHECK((window.cursor == p::CursorShape::Arrow));
}

TEST_CASE("UI drags start after a few pixels, report logical ones and press no button") {
    Fixture f;
    f.add(
        {.kind = ui::UiKind::Button, .id = "number", .height = 30, .drag = ui::UiDrag::Horizontal});
    f.tree.layout(kViewport);
    f.move(20, 20);
    f.button(true);
    (void)f.tree.takeEvents(); // The focus.
    f.move(24, 20);
    CHECK(f.tree.takeEvents().empty());
    f.move(40, 100); // The capture holds beside the node.
    f.move(30, 100);
    f.button(false);
    const auto events = f.tree.takeEvents();
    REQUIRE(events.size() == 3);
    CHECK(events[0].kind == ui::UiEventKind::Drag);
    CHECK(std::get<float>(events[0].value) == 10.0F);
    CHECK(std::get<float>(events[1].value) == -5.0F);
    CHECK(events[2].kind == ui::UiEventKind::DragEnd);

    f.move(20, 20);
    f.button(true);
    f.move(22, 20);
    f.button(false);
    const auto click = f.tree.takeEvents();
    REQUIRE(click.size() == 1);
    CHECK(click[0].kind == ui::UiEventKind::Activate);
}

TEST_CASE("UI transitions end, and an idle tree asks for no new picture") {
    Fixture f;
    f.add({.kind = ui::UiKind::Button, .id = "button", .height = 30, .transition = 0.1F});
    const auto popup = f.add({.id = "popup", .height = 10, .transition = 0.1F, .shown = false});
    f.tree.layout(kViewport);
    const auto frames = [&] {
        int count = 0;
        while (f.tree.advance(0.04F)) {
            REQUIRE(++count < 10);
        }
        return count;
    };
    (void)frames();
    CHECK_FALSE(f.tree.advance(0.04F));
    f.move(20, 20);
    CHECK(frames() == 3);
    f.move(24, 20); // Still the same node.
    CHECK_FALSE(f.tree.advance(0.04F));
    CHECK(f.tree.setShown(popup, true));
    CHECK(frames() == 3);
    f.move(20, 110);
    CHECK(frames() == 3);
}
