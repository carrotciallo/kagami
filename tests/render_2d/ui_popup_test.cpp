// SPDX-License-Identifier: Apache-2.0
// Menus, dialogs and hints of the retained UI (docs/ui.md §6.3).
#include "ui_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;
using kagami::test::Fixture;

namespace {

constexpr p::ResizeEvent kViewport{400, 300, 2.0}; // 200 x 150 logical.

/// A bar of two buttons above a text field, and hidden popups.
struct Popups : Fixture {
    ui::UiNodeId bar = add({.id = "bar", .style = {.direction = ui::UiDirection::Row}});
    ui::UiNodeId file = button(bar, "file");
    ui::UiNodeId edit = button(bar, "edit");
    ui::UiNodeId field = add({.kind = ui::UiKind::TextField, .id = "field", .height = 20});
    ui::UiNodeId menu = popup("menu");
    ui::UiNodeId open = button(menu, "open");
    ui::UiNodeId recent = button(menu, "recent");
    ui::UiNodeId submenu = popup("submenu");
    ui::UiNodeId last = button(submenu, "last");
    ui::UiNodeId dialog = popup("dialog");
    ui::UiNodeId yes = button(dialog, "yes");
    ui::UiNodeId no = button(dialog, "no");

    Popups() { layout(); }
    using Fixture::button;
    ui::UiNodeId button(ui::UiNodeId parent, std::string id) {
        return tree
            .add(parent,
                 {.kind = ui::UiKind::Button, .id = std::move(id), .width = 50, .height = 20})
            .value();
    }
    ui::UiNodeId popup(std::string id) { return add({.id = std::move(id), .shown = false}); }
    void layout() { tree.layout(kViewport); }
    bool show(ui::UiNodeId id, const ui::UiPopup& desc) {
        const bool opened = tree.openPopup(id, desc);
        layout();
        return opened;
    }
    [[nodiscard]] ui::UiRect rect(ui::UiNodeId id) const {
        const auto found = tree.rect(id);
        REQUIRE(found.has_value());
        return found.value_or(ui::UiRect{});
    }
    bool clickOn(ui::UiNodeId id) {
        const ui::UiRect at = rect(id);
        const bool used = click(at.x + (at.width / 2), at.y + (at.height / 2));
        layout();
        return used;
    }
    [[nodiscard]] bool shown(ui::UiNodeId id) const { return tree.describe(id)->shown; }
    /// How often `id` reported `kind` since the last call; forgets the other events.
    int count(ui::UiEventKind kind, std::string_view id) {
        return static_cast<int>(std::ranges::count_if(
            tree.takeEvents(), [&](const auto& e) { return e.kind == kind && e.id == id; }));
    }
};

} // namespace

TEST_CASE("UI popups stand by their anchor and stay in the window") {
    Popups f;
    const auto place = [&](const ui::UiPopup& desc) {
        REQUIRE(f.show(f.menu, desc));
        const ui::UiRect rect = f.rect(f.menu);
        CHECK(f.tree.closePopup(f.menu));
        return std::array{rect.x, rect.y, rect.width, rect.height};
    };
    using Rect = std::array<float, 4>;
    CHECK(place({.anchor = f.edit, .gap = 3}) == Rect{100, 46, 100, 80});
    CHECK(place({.placement = ui::UiPlacement::Beside, .anchor = f.file, .gap = 0}) ==
          Rect{100, 0, 100, 80});
    CHECK(place({.anchor = f.field, .gap = 0}) == Rect{0, 80, 400, 80}); // As wide as the field.
    CHECK(place({.placement = ui::UiPlacement::Window}) == Rect{0, 0, 400, 300});

    f.move(100, 60);
    CHECK(place({.placement = ui::UiPlacement::Pointer, .gap = 0}) == Rect{100, 60, 100, 80});
    f.move(390, 290); // No room below, nor at the right.
    CHECK(place({.placement = ui::UiPlacement::Pointer, .gap = 0}) == Rect{300, 210, 100, 80});

    REQUIRE(f.tree.setStyle(f.menu, {.minWidth = 70, .maxHeight = 30}));
    CHECK(place({.anchor = f.file, .gap = 0}) == Rect{0, 40, 140, 60});
}

TEST_CASE("UI opens hidden children of the root only, and each once") {
    Popups f;
    CHECK_FALSE(f.show(f.root, {}));
    CHECK_FALSE(f.show(f.field, {}));
    CHECK_FALSE(f.show(f.open, {}));
    CHECK_FALSE(f.tree.closePopup(f.menu));
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK_FALSE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.shown(f.menu));
    // The popup takes no room among the other children.
    CHECK(f.rect(f.field).y == 40);
}

TEST_CASE("UI menus close on a press beside them, which only another button takes as well") {
    Popups f;
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.click(300, 250));
    CHECK_FALSE(f.shown(f.menu));
    CHECK(f.count(ui::UiEventKind::Closed, "menu") == 1);
    CHECK_FALSE(f.click(300, 250)); // For the scene again.

    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.clickOn(f.file)); // The anchor would open it again.
    CHECK_FALSE(f.shown(f.menu));
    CHECK(f.count(ui::UiEventKind::Activate, "file") == 0);

    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.clickOn(f.edit));
    CHECK_FALSE(f.shown(f.menu));
    CHECK(f.count(ui::UiEventKind::Activate, "edit") == 1);

    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.clickOn(f.open));
    CHECK(f.shown(f.menu)); // The program closes it, or not, as for a check mark.
    CHECK(f.count(ui::UiEventKind::Activate, "open") == 1);

    f.tree.route(p::FocusEvent{false});
    CHECK_FALSE(f.shown(f.menu));
}

TEST_CASE("UI menus open above each other and close from the top") {
    Popups f;
    const auto openBoth = [&] {
        REQUIRE(f.show(f.menu, {.anchor = f.file}));
        REQUIRE(f.show(f.submenu,
                       {.placement = ui::UiPlacement::Beside, .anchor = f.recent, .gap = 0}));
        CHECK(f.rect(f.submenu).x == 100);
        CHECK(f.rect(f.submenu).y == f.rect(f.recent).y);
    };
    openBoth();
    CHECK(f.press(p::KeyCode::Escape));
    CHECK_FALSE(f.shown(f.submenu));
    CHECK(f.shown(f.menu));
    CHECK(f.tree.gamepad(p::GamepadButton::East));
    CHECK_FALSE(f.shown(f.menu));
    CHECK_FALSE(f.press(p::KeyCode::Escape));

    openBoth();
    CHECK(f.clickOn(f.open)); // Beside the submenu, and in its parent.
    CHECK_FALSE(f.shown(f.submenu));
    CHECK(f.shown(f.menu));
    CHECK(f.tree.closePopup(f.menu));

    openBoth();
    CHECK(f.tree.closePopup(f.menu));
    CHECK_FALSE(f.shown(f.submenu));
}

TEST_CASE("UI menus of an item stay when the item is pressed, and long menus scroll") {
    Popups f;
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    REQUIRE(f.show(f.submenu, {.placement = ui::UiPlacement::Beside, .anchor = f.recent}));
    CHECK(f.clickOn(f.recent));
    CHECK(f.shown(f.submenu));
    CHECK(f.count(ui::UiEventKind::Activate, "recent") == 1);
    REQUIRE(f.tree.closePopup(f.menu));

    const auto tall =
        f.add({.kind = ui::UiKind::Scroll, .id = "tall", .style = {.padding = 5}, .shown = false});
    const auto item = f.tree.add(tall, {.id = "item", .width = 90, .height = 20}).value();
    REQUIRE(f.show(tall, {.placement = ui::UiPlacement::Pointer, .gap = 0}));
    CHECK(f.rect(tall).width == 200);
    CHECK(f.rect(tall).height == 60);
    REQUIRE(f.tree.closePopup(tall));
    REQUIRE(f.tree.add(tall, {.id = "more", .width = 90, .height = 400}));
    REQUIRE(f.show(tall, {.placement = ui::UiPlacement::Pointer, .gap = 0}));
    CHECK(f.rect(tall).height == 300);
    CHECK(f.tree.route(p::ScrollEvent{0, -1}));
    f.layout();
    CHECK(f.rect(item).y < f.rect(tall).y);
}

TEST_CASE("UI dialogs keep all input until they close") {
    Popups f;
    REQUIRE(f.tree.focus(f.field));
    f.tree.addShortcut(p::KeyCode::S, {.control = true}, "save");
    REQUIRE(f.show(f.dialog, {.kind = ui::UiPopupKind::Dialog,
                              .placement = ui::UiPlacement::Beside,
                              .anchor = f.edit,
                              .gap = 0}));
    CHECK(f.tree.focused() != f.field);
    (void)f.tree.takeEvents();

    CHECK(f.clickOn(f.file));
    CHECK(f.tree.route(p::ScrollEvent{0, 1}));
    CHECK(f.press(p::KeyCode::W));
    f.press(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::S));
    f.release(p::KeyCode::LeftControl);
    CHECK(f.tree.takeEvents().empty());
    CHECK(f.shown(f.dialog));

    // A menu of the dialog is no way out of it.
    REQUIRE(f.show(f.menu, {.anchor = f.yes}));
    CHECK(f.click(10, 290));
    CHECK_FALSE(f.shown(f.menu));
    CHECK(f.shown(f.dialog));

    CHECK(f.press(p::KeyCode::Tab));
    CHECK(f.tree.focused() == f.yes);
    CHECK(f.press(p::KeyCode::Tab));
    CHECK(f.press(p::KeyCode::Tab));
    CHECK(f.tree.focused() == f.yes);
    CHECK(f.press(p::KeyCode::Escape));
    CHECK_FALSE(f.shown(f.dialog));
    CHECK(f.tree.focused() == f.field);
}

TEST_CASE("UI menus take the arrow keys, and give the focus back") {
    Popups f;
    REQUIRE(f.tree.focus(f.edit));
    REQUIRE(f.show(f.menu, {.anchor = f.edit}));
    CHECK(f.press(p::KeyCode::Down));
    CHECK(f.tree.focused() == f.open);
    CHECK(f.press(p::KeyCode::Down));
    CHECK(f.tree.focused() == f.recent);
    CHECK(f.press(p::KeyCode::Enter));
    CHECK(f.count(ui::UiEventKind::Activate, "recent") == 1);
    CHECK(f.tree.closePopup(f.menu));
    CHECK(f.tree.focused() == f.edit);

    // What had the focus may be gone by then.
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    REQUIRE(f.tree.setShown(f.bar, false));
    CHECK(f.press(p::KeyCode::Escape));
    CHECK_FALSE(f.tree.focused().isValid());
}

TEST_CASE("UI hints follow the pointer and take no input") {
    Popups f;
    REQUIRE(f.tree.focus(f.edit));
    f.move(20, 20);
    REQUIRE(
        f.show(f.dialog,
               {.kind = ui::UiPopupKind::Hint, .placement = ui::UiPlacement::Pointer, .gap = 0}));
    CHECK(f.tree.focused() == f.edit);
    CHECK(f.tree.hitTest(20, 20) == f.file);
    CHECK_FALSE(f.press(p::KeyCode::Escape));
    CHECK(f.clickOn(f.file));
    CHECK(f.count(ui::UiEventKind::Activate, "file") == 1);
    CHECK(f.shown(f.dialog));
    f.move(80, 100);
    f.layout();
    CHECK(f.rect(f.dialog).x == 80);
    CHECK(f.rect(f.dialog).y == 100);

    // Closing the hint leaves a menu that opened after it.
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    CHECK(f.tree.closePopup(f.dialog));
    CHECK(f.shown(f.menu));
}

TEST_CASE("UI popups end with their anchor or their node") {
    Popups f;
    REQUIRE(f.show(f.menu, {.anchor = f.file}));
    REQUIRE(f.show(f.submenu, {.placement = ui::UiPlacement::Beside, .anchor = f.recent}));
    REQUIRE(f.tree.remove(f.bar));
    f.layout();
    CHECK_FALSE(f.shown(f.menu));
    CHECK_FALSE(f.shown(f.submenu));

    REQUIRE(f.show(f.menu, {.anchor = f.field}));
    REQUIRE(f.tree.setShown(f.menu, false));
    CHECK_FALSE(f.tree.closePopup(f.menu));
    REQUIRE(f.show(f.menu, {.anchor = f.field}));
    REQUIRE(f.tree.remove(f.menu));
    f.layout();
    CHECK_FALSE(f.press(p::KeyCode::Escape));
}
