// SPDX-License-Identifier: Apache-2.0
// Shortcuts, double and right clicks, and drag and drop of the retained UI (docs/ui.md §6.3).
#include "ui_fixture.hpp"

#include <doctest/doctest.h>

#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;
using kagami::test::Fixture;
using kagami::test::RecordingWindow;
using Kind = ui::UiEventKind;

namespace {

constexpr p::ResizeEvent kViewport{200, 200, 1.0};

using Events = std::vector<std::pair<Kind, std::string>>;

/// The events since the last call, without changes of the focus.
Events happened(ui::UiTree& tree) {
    Events out;
    for (const auto& event : tree.takeEvents()) {
        if (event.kind != Kind::FocusChanged) {
            out.emplace_back(event.kind, event.id);
        }
    }
    return out;
}

} // namespace

TEST_CASE("UI buttons report a double click after both clicks") {
    Fixture f;
    f.add({.kind = ui::UiKind::Button, .id = "row", .height = 20});
    f.tree.layout(kViewport);
    f.click(5, 5, 1);
    f.click(5, 5, 2);
    f.click(5, 5, 3);
    CHECK((happened(f.tree) == Events{{Kind::Activate, "row"},
                                      {Kind::Activate, "row"},
                                      {Kind::DoubleClick, "row"},
                                      {Kind::Activate, "row"}}));
}

TEST_CASE("UI text fields select a word on a double click and all on a triple click") {
    Fixture f;
    const auto field =
        f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 20, .text = "one two_2, x"});
    f.tree.layout(kViewport);
    RecordingWindow window;
    const auto copied = [&] {
        f.press(p::KeyCode::LeftControl);
        f.press(p::KeyCode::C);
        f.release(p::KeyCode::LeftControl);
        f.tree.sync(window);
        return window.clipboard;
    };
    const auto end = [&] {
        for (float x = 0;; ++x) { // The width of the text, by where a click puts the caret.
            f.click(x, 10);
            f.type("|");
            const bool last = f.text(field).ends_with("x|");
            f.press(p::KeyCode::Backspace);
            if (last) {
                return x;
            }
        }
    }();
    f.click(end * 0.5F, 10, 2);
    CHECK(copied() == "two_2");
    f.move(end, 10); // A move between the clicks leaves the word selected.
    CHECK(copied() == "two_2");
    f.click(end * 0.5F, 10, 3);
    CHECK(copied() == "one two_2, x");
    f.click(end + 20, 10, 2);
    CHECK(copied() == "x");
}

TEST_CASE("UI reports a right click at the nearest node with a context menu") {
    Fixture f;
    const auto list = f.add({.id = "list", .height = 60, .contextMenu = true});
    REQUIRE(f.tree.add(list, {.kind = ui::UiKind::Button, .id = "row", .height = 20}));
    f.add({.kind = ui::UiKind::Button, .id = "other", .height = 20});
    f.tree.layout(kViewport);
    const auto right = [&](double y) {
        f.move(5, y);
        const bool used = f.button(true, 1, p::MouseButton::Right);
        f.button(false, 1, p::MouseButton::Right);
        return used;
    };
    CHECK(right(5));
    CHECK(right(50));
    CHECK_FALSE(right(70));
    CHECK((happened(f.tree) == Events{{Kind::ContextMenu, "list"}, {Kind::ContextMenu, "list"}}));
}

TEST_CASE("UI carries a button onto a node that accepts it") {
    Fixture f;
    RecordingWindow window;
    f.add({.kind = ui::UiKind::Button, .id = "lamp", .height = 20, .carries = "entity"});
    const auto group = f.add({.id = "group", .height = 40, .accepts = "entity"});
    const auto inner =
        f.tree.add(group, {.kind = ui::UiKind::Button, .id = "inner", .height = 20}).value();
    f.add({.id = "images", .height = 40, .accepts = "image"});
    f.tree.layout(kViewport);
    const auto pickUp = [&] {
        f.move(5, 5);
        f.button(true);
        f.move(6, 6);
        CHECK_FALSE(f.tree.dropTarget().isValid());
        f.move(5, 25);
        CHECK(f.tree.dropTarget() == group);
        CHECK(f.tree.hovered() == inner);
    };
    f.click(5, 5); // Without a move it is a click.
    CHECK((happened(f.tree) == Events{{Kind::Activate, "lamp"}}));

    pickUp();
    f.tree.sync(window);
    CHECK((window.cursor == p::CursorShape::Arrow));
    f.button(false);
    const auto events = f.tree.takeEvents();
    REQUIRE(events.size() == 3);
    CHECK((events[0].kind == Kind::CarryStart));
    CHECK((events[1].kind == Kind::Drop));
    CHECK(events[1].id == "group");
    CHECK(std::get<std::string>(events[1].value) == "lamp");
    CHECK((events[2].kind == Kind::DragEnd));
    CHECK(events[2].id == "lamp");
    CHECK_FALSE(f.tree.dropTarget().isValid());

    pickUp();
    f.move(5, 70); // Images only.
    f.tree.sync(window);
    CHECK((window.cursor == p::CursorShape::NotAllowed));
    f.button(false);
    CHECK((happened(f.tree) == Events{{Kind::CarryStart, "lamp"}, {Kind::DragEnd, "lamp"}}));

    pickUp();
    CHECK(f.press(p::KeyCode::Escape));
    CHECK_FALSE(f.tree.captured().isValid());
    f.button(false);
    CHECK((happened(f.tree) == Events{{Kind::CarryStart, "lamp"}, {Kind::DragEnd, "lamp"}}));

    pickUp();
    REQUIRE(f.tree.remove(group)); // By an agent, say.
    CHECK_FALSE(f.tree.dropTarget().isValid());
    f.button(false);
    CHECK((happened(f.tree) == Events{{Kind::CarryStart, "lamp"}, {Kind::DragEnd, "lamp"}}));
}

TEST_CASE("UI shortcuts go by the label of the key and its modifiers") {
    Fixture f;
    f.tree.addShortcut(p::KeyCode::Z, {.control = true}, "undo");
    f.tree.addShortcut(p::KeyCode::Z, {.control = true, .shift = true}, "redo");
    f.tree.addShortcut(p::KeyCode::F4, {}, "view");
    f.add({.kind = ui::UiKind::Button, .id = "button", .height = 20});
    f.tree.layout(kViewport);
    const auto german = [&](p::KeyCode key, p::KeyCode label) {
        return f.tree.route(p::KeyEvent{.key = key, .pressed = true, .label = label});
    };
    CHECK_FALSE(f.press(p::KeyCode::Z));
    f.press(p::KeyCode::RightControl);
    CHECK(german(p::KeyCode::Y, p::KeyCode::Z));
    CHECK_FALSE(german(p::KeyCode::Z, p::KeyCode::Y));
    f.press(p::KeyCode::RightShift);
    CHECK(german(p::KeyCode::Y, p::KeyCode::Z));
    CHECK_FALSE(f.press(p::KeyCode::F4));
    f.release(p::KeyCode::RightShift);
    CHECK((f.tree.modifiers() == ui::UiModifiers{.control = true}));

    f.press(p::KeyCode::RightAlt); // AltGr of Windows, which types.
    CHECK((f.tree.modifiers() == ui::UiModifiers{}));
    CHECK_FALSE(f.press(p::KeyCode::Z));
    f.release(p::KeyCode::RightAlt);
    CHECK((happened(f.tree) == Events{{Kind::Shortcut, "undo"}, {Kind::Shortcut, "redo"}}));

    f.tree.route(p::FocusEvent{false}); // Its release goes to another window.
    CHECK_FALSE(f.press(p::KeyCode::Z));
    CHECK(f.press(p::KeyCode::F4));
    CHECK((happened(f.tree) == Events{{Kind::Shortcut, "view"}}));
}

TEST_CASE("UI text fields edit and type before shortcuts") {
    Fixture f;
    f.tree.addShortcut(p::KeyCode::Z, {.control = true}, "undo");
    f.tree.addShortcut(p::KeyCode::S, {.control = true}, "save");
    f.tree.addShortcut(p::KeyCode::W, {}, "move");
    f.tree.addShortcut(p::KeyCode::F4, {}, "view");
    const auto field = f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 20});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    f.type("abc");
    CHECK((happened(f.tree) == Events{{Kind::ValueChanged, "field"}}));
    CHECK(f.press(p::KeyCode::W));
    CHECK(f.press(p::KeyCode::F4));
    f.press(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::S));
    CHECK(f.press(p::KeyCode::D)); // Nobody's, but not for gameplay.
    CHECK((happened(f.tree) == Events{{Kind::Shortcut, "view"}, {Kind::Shortcut, "save"}}));
    CHECK(f.press(p::KeyCode::Z));
    CHECK(f.text(field).empty());
    CHECK((happened(f.tree) == Events{{Kind::ValueChanged, "field"}}));
}

TEST_CASE("UI nodes that are disabled take no input, with all they hold") {
    Fixture f;
    RecordingWindow window;
    const auto group = f.add({.id = "group", .height = 40, .accepts = "entity"});
    const auto inner =
        f.tree.add(group, {.kind = ui::UiKind::Button, .id = "inner", .height = 20}).value();
    const auto field =
        f.tree.add(group, {.kind = ui::UiKind::TextField, .id = "field", .height = 20}).value();
    const auto lamp =
        f.add({.kind = ui::UiKind::Button, .id = "lamp", .height = 20, .carries = "entity"});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    REQUIRE(f.tree.setEnabled(group, false));
    CHECK_FALSE(f.tree.focused().isValid());
    CHECK_FALSE(f.tree.enabled(inner));
    CHECK(f.tree.enabled(lamp));
    CHECK_FALSE(f.tree.focus(field));
    CHECK_FALSE(f.tree.activate(inner).has_value());
    CHECK_FALSE(f.click(5, 5));
    f.move(5, 30); // Over the field.
    f.tree.sync(window);
    CHECK((window.cursor == p::CursorShape::Arrow));
    CHECK(f.press(p::KeyCode::Tab));
    CHECK(f.tree.focused() == lamp);
    f.press(p::KeyCode::Tab);
    CHECK(f.tree.focused() == lamp);
    f.move(5, 50);
    f.button(true);
    f.move(5, 5);
    CHECK_FALSE(f.tree.dropTarget().isValid());
    f.button(false);
    CHECK((happened(f.tree) == Events{{Kind::CarryStart, "lamp"}, {Kind::DragEnd, "lamp"}}));

    REQUIRE(f.tree.setEnabled(group, true));
    CHECK(f.click(5, 5));
    CHECK((happened(f.tree) == Events{{Kind::Activate, "inner"}}));
}

TEST_CASE("UI scroll bars follow the pointer and jump to a press beside the thumb") {
    Fixture f;
    const auto list = f.add(
        {.kind = ui::UiKind::Scroll, .id = "list", .height = 100, .paint = {.thumb = 0xFFFFFFFFU}});
    const auto content =
        f.tree.add(list, {.kind = ui::UiKind::Button, .id = "row", .height = 400}).value();
    f.tree.layout(kViewport);
    const auto top = [&] {
        f.tree.layout(kViewport);
        const auto rect = f.tree.rect(content);
        REQUIRE(rect.has_value());
        return rect.value_or(ui::UiRect{}).y;
    };
    f.move(195, 5); // The thumb is 24 pixels high and starts at 2.
    CHECK(f.button(true));
    CHECK(top() == 0);
    f.move(100, 5 + 36); // Half of its way, and beside the bar.
    CHECK(top() == doctest::Approx(-150));
    f.move(195, 500);
    CHECK(top() == doctest::Approx(-300));
    f.button(false);
    f.move(195, 5);
    CHECK(top() == doctest::Approx(-300));
    f.click(195, 50); // The middle of the bar.
    CHECK(top() == doctest::Approx(-150));
    CHECK(happened(f.tree).empty()); // No click on what the bar covers.
    CHECK(f.click(100, 50));
    CHECK((happened(f.tree) == Events{{Kind::Activate, "row"}}));
}
