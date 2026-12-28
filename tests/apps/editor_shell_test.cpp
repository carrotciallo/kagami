// SPDX-License-Identifier: Apache-2.0
#include "shell.hpp"
#include "shell_fixture.hpp"

#include <doctest/doctest.h>

#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {
namespace p = kagami::platform;
namespace rt = kagami::runtime;

using kagami::test::kViewport;
using Fixture = kagami::test::ShellFixture;

TEST_CASE("ED0a: an idle panel needs no new picture") {
    Fixture f;
    CHECK(f.layout());
    f.settle();
    CHECK_FALSE(f.layout());
    f.shell.route(p::MouseMoveEvent{640, 300}); // Over the scene.
    CHECK_FALSE(f.shell.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
    CHECK_FALSE(f.layout());
    f.shell.route(p::MouseMoveEvent{100, 700}); // Over the outliner: no look around.
    CHECK(f.shell.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
}

TEST_CASE("ED0a: the outliner filters by composed text and shows the selection") {
    Fixture f;
    f.settle();
    f.click("filter");
    REQUIRE(f.shell.tree().takeTextInputState().value_or(p::TextInputState{}).enabled);
    REQUIRE(f.shell.route(p::TextInputEvent{p::Preedit{"灯", 3, 3}}));
    f.settle();
    CHECK(f.text("filter").empty());
    CHECK(f.shown(Fixture::row(f.box)));
    f.type("灯");
    f.settle();
    CHECK_FALSE(f.shell.tree().find(Fixture::row(f.box)).isValid());
    f.click(Fixture::row(f.lamp));
    CHECK(f.text("selection") == "灯");
    CHECK(f.text("field-Transform.position-x-value") == "3.500");
    CHECK(f.shown("field-Light.intensity"));
    f.click("filter");
    f.click("filter-clear");
    f.click("row-1-fold");
    CHECK_FALSE(f.shell.tree().find(Fixture::row(f.lamp)).isValid());
    f.click("filter");
    f.type("灯");
    f.settle();
    CHECK(f.shown(Fixture::row(f.lamp))); // A search looks into closed groups.
}

TEST_CASE("ED0a: number fields drag, take typed values and give up on Escape") {
    Fixture f;
    f.settle();
    CHECK(f.shell.takeActions().empty());
    f.press("field-Transform.position-y");
    const auto rect = f.rect("field-Transform.position-y");
    f.shell.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 25, rect.y + 2.0});
    f.shell.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 50, rect.y + 2.0});
    const auto moved = f.edited().position; // One edit for both steps.
    CHECK(moved.y == doctest::Approx(0.4));
    CHECK(moved.x == 1.23456); // Not the rounded number of its field.
    f.release();
    CHECK(f.shell.takeActions().empty());

    f.click("field-Transform.position-x");
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK(f.shell.takeActions().empty()); // Nothing was typed.
    f.click("field-Transform.position-x");
    f.type("-2.5"); // Over the selected number.
    CHECK(f.key(p::KeyCode::Enter));
    CHECK(f.edited().position.x == -2.5);
    f.settle();
    for (const auto& [text, end] :
         {std::pair{"7", p::KeyCode::Escape}, {"abc", p::KeyCode::Enter}}) {
        f.click("field-Transform.position-x");
        f.type(text);
        CHECK(f.key(end));
        f.settle();
        CHECK(f.text("field-Transform.position-x-value") == "-2.500");
        CHECK(f.shell.takeActions().empty());
    }
}

TEST_CASE("ED0a: a rotation keeps its other angles") {
    Fixture f;
    f.settle();
    for (const auto& [name, angle] : {std::pair{"field-Transform.rotation-y", "30"},
                                      {"field-Transform.rotation-x", "-20"},
                                      {"field-Transform.rotation-z", "75"}}) {
        f.click(name);
        f.type(angle);
        CHECK(f.key(p::KeyCode::Enter));
        f.settle();
        f.edited();
    }
    f.click(Fixture::row(f.lamp));
    f.click(Fixture::row(f.box)); // Read back from the quaternion.
    CHECK(f.text("field-Transform.rotation-x-value") == "-20.0");
    CHECK(f.text("field-Transform.rotation-y-value") == "30.0");
    CHECK(f.text("field-Transform.rotation-z-value") == "75.0");
}

TEST_CASE("ED0a: menus close on a click beside them, and the full view hides the outliner") {
    Fixture f;
    f.settle();
    f.click("view");
    CHECK(f.shown("view-menu"));
    f.shell.route(p::MouseMoveEvent{640, 500});
    CHECK(f.shell.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    f.settle();
    CHECK_FALSE(f.shown("view-menu"));
    f.click("view");
    f.click("toggle");
    CHECK_FALSE(f.shown("inspector"));
    f.click("view");
    f.click("toggle");
    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK_FALSE(f.shown("outliner"));
    const auto panel = f.rect("inspector");
    const auto last = f.rect("field-Transform.scale-z");
    CHECK(last.y + last.height < panel.y + panel.height);
    CHECK(panel.height < 400); // As high as its rows.
    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK(f.shown("outliner"));

    f.press("exposure");
    const auto track = f.rect("exposure");
    f.shell.route(p::MouseMoveEvent{track.x + (track.width * 0.75), track.y + 1.0});
    f.release();
    CHECK(f.shell.exposureOffset() == doctest::Approx(2.0));
    f.click("reset");
    CHECK(f.shell.exposureOffset() == 0);
}

TEST_CASE("ED0b: a page of data components covers the scene and comes to rest") {
    Fixture f;
    f.settle();
    f.click("view");
    f.click("toggle-data");
    REQUIRE(f.shown("data-table-0"));
    CHECK_FALSE(f.shown("gallery-components"));
    CHECK_FALSE(f.layout());
    f.click("data-table-3");
    CHECK(f.text("selection") == "Box"); // The scene has a selection of its own.
    f.click("view");
    f.click("toggle-data");
    CHECK_FALSE(f.shown("data-table-0"));
}

TEST_CASE("ED0b: panels dock elsewhere in the work view, and the full view keeps its own places") {
    Fixture f;
    f.settle();
    CHECK(f.rect("outliner").x == 0.0F);
    f.press("dock-tab-outliner");
    f.shell.route(p::MouseMoveEvent{1276, 400});
    f.settle();
    CHECK(f.shown("dock-preview"));
    f.release();
    CHECK(f.rect("dock-center").x == 0.0F);
    const auto docked = f.rect("outliner");
    CHECK(docked.x + docked.width == 1280.0F);
    CHECK(f.shown(Fixture::row(f.lamp)));

    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK_FALSE(f.shell.tree().find("dock-tab-outliner").isValid());
    CHECK(f.shown("inspector"));
    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK(f.rect("outliner") == docked);
    f.click("dock-close-inspector");
    CHECK_FALSE(f.shown("inspector"));

    f.click("view");
    f.click("reset-panels");
    CHECK(f.rect("outliner").x == 0.0F);
    CHECK(f.shown("inspector"));
    CHECK_FALSE(f.layout());
}

TEST_CASE("ED0c: the scene fills what the docked panels leave") {
    Fixture f;
    f.settle();
    const auto between = f.shell.sceneRect();
    const auto outliner = f.rect("outliner");
    const auto inspector = f.rect("inspector");
    const auto strip = f.rect("exposure-strip");
    CHECK(static_cast<float>(between.x) >= outliner.x + outliner.width);
    CHECK(static_cast<float>(between.x + between.extent.width) <= inspector.x);
    CHECK(static_cast<float>(between.y + between.extent.height) == strip.y);
    CHECK(between.extent.width > 400);
    f.shell.route(p::MouseMoveEvent{static_cast<double>(between.x) + 50.0, 300});
    CHECK_FALSE(f.shell.route(p::MouseButtonEvent{p::MouseButton::Right, true}));

    f.click("dock-close-inspector");
    CHECK(f.shell.sceneRect().extent.width > between.extent.width + 300);
    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    const auto all = f.shell.sceneRect();
    CHECK(all.x + all.y == 0);
    CHECK(all.extent == p::Extent{.width = kViewport.width, .height = kViewport.height});
}

TEST_CASE("ED0c: the panels come back where the last run left them") {
    Fixture f;
    f.settle();
    f.click("dock-close-inspector");
    const std::string left = f.shell.panelText();
    Fixture next;
    CHECK(next.shell.panelText() != left);
    REQUIRE(next.shell.setPanels(left));
    next.settle();
    CHECK(next.shell.panelText() == left);
    CHECK_FALSE(next.shown("inspector"));
    CHECK(next.shown("outliner"));
    CHECK_FALSE(next.shell.setPanels("nothing of this kind"));
    CHECK(next.shell.panelText() == left);
}

TEST_CASE("ED0c: menus, tool bar, keys and palette give the same commands") {
    Fixture f;
    f.settle();
    f.click("tool-toggle");
    CHECK_FALSE(f.shown("inspector"));
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
    REQUIRE(f.key(p::KeyCode::Digit2));
    f.settle();
    CHECK(f.shown("inspector"));

    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftShift, .pressed = true});
    REQUIRE(f.key(p::KeyCode::P));
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftShift, .pressed = false});
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = false});
    f.settle();
    REQUIRE(f.shown("palette"));
    CHECK_FALSE(f.shell.takeCameraReset());
    f.type("相机"); // The interface is English.
    f.settle();
    CHECK_FALSE(f.shown("palette-toggle"));
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK_FALSE(f.shown("palette"));
    CHECK(f.shell.takeCameraReset());
    CHECK_FALSE(f.shell.takeCameraReset());
    CHECK(f.key(p::KeyCode::R));
    CHECK(f.shell.takeCameraReset());
}

TEST_CASE("ED0c: the key for the filter opens the outliner, in both views") {
    Fixture f;
    f.settle();
    const auto find = [&] {
        f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
        REQUIRE(f.key(p::KeyCode::F));
        f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = false});
        f.settle();
        CHECK(f.shown("outliner"));
        CHECK(f.shell.tree().focused() == f.shell.tree().find("filter"));
    };
    f.click("dock-close-outliner");
    CHECK_FALSE(f.shown("outliner"));
    find();
    f.type("Box");
    find();
    f.type("灯"); // In place of the old text.
    f.settle();
    CHECK(f.text("filter") == "灯");
    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK_FALSE(f.shown("outliner"));
    find();
}

TEST_CASE("ED1: each drag has a group of its own, and typed numbers have none") {
    Fixture f;
    f.settle();
    const auto group = [&] {
        const auto actions = f.shell.takeActions();
        REQUIRE(actions.size() == 1);
        const auto& info = std::get<kagami::editor::SceneEdit>(actions[0]).info;
        CHECK(info.name == "Position (Box)");
        return info.group;
    };
    const auto rect = f.rect("field-Transform.position-y");
    const auto drag = [&](double pixels) {
        f.shell.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + pixels, rect.y + 2.0});
    };
    f.press("field-Transform.position-y");
    drag(20);
    const auto first = group();
    CHECK(first != 0);
    drag(40);
    CHECK(group() == first);
    f.release();
    f.press("field-Transform.position-y");
    drag(20);
    CHECK(group() != first);
    f.release();
    f.click("field-Transform.position-y");
    f.type("3");
    REQUIRE(f.key(p::KeyCode::Enter));
    // Before the world has it, a new selection of the same entity knows it.
    f.settle();
    f.click(Fixture::row(f.box));
    CHECK(f.text("field-Transform.position-y-value") == "3.000");
    CHECK(group() == 0);
}

TEST_CASE("ED1: the outliner selects several entities, and follows the scene") {
    namespace ed = kagami::editor;
    Fixture f;
    f.settle();
    const auto action = [&] {
        const auto actions = f.shell.takeActions();
        REQUIRE(actions.size() == 1);
        return std::get<ed::EntityAction>(actions[0]);
    };
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
    f.click(Fixture::row(f.lamp));
    REQUIRE(f.key(p::KeyCode::D));
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = false});
    CHECK(f.text("selection") == "灯 +1"); // The one that was clicked last.
    const auto duplicate = action();
    CHECK(duplicate.kind == ed::EntityAction::Kind::Duplicate);
    CHECK(duplicate.entities == std::vector{f.box, f.lamp});
    REQUIRE(f.key(p::KeyCode::Delete));
    CHECK(action().kind == ed::EntityAction::Kind::Remove);

    const rt::Entity added = f.scene.create();
    f.scene.set(added, rt::Name{"New"});
    f.scene.destroy(f.lamp);
    f.shell.reload();
    f.settle();
    CHECK(f.text("selection") == "Box");
    CHECK(f.shown(Fixture::row(added)));
    CHECK_FALSE(f.shell.tree().find("row-1").isValid()); // No light is left.
    f.shell.select({added});
    f.settle();
    CHECK(f.text("selection") == "New");
    CHECK_FALSE(f.shown("field-Transform-section"));

    const auto place = f.rect(Fixture::row(f.box));
    f.shell.route(p::MouseMoveEvent{place.x + 60.0, place.y + 5.0});
    REQUIRE(f.shell.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
    f.shell.route(p::MouseButtonEvent{p::MouseButton::Right, false});
    f.settle();
    CHECK(f.text("selection") == "Box"); // The menu is about the row below it.
    f.click("context-copy");
    CHECK(action().entities == std::vector{f.box});

    f.scene.destroy(f.box);
    f.scene.destroy(added);
    f.shell.reload();
    f.settle();
    CHECK(f.text("selection") == "Scene");
    CHECK_FALSE(f.shell.tree().enabled(f.shell.tree().find("delete")));
    CHECK(f.key(p::KeyCode::Delete));
    CHECK(f.shell.takeActions().empty());

    CHECK(f.shell.route(p::PasteEvent{"text"}));
    const auto pasted = f.shell.takeActions();
    REQUIRE(pasted.size() == 1);
    CHECK(std::get<ed::PasteText>(pasted[0]).text == "text");
    f.click("create");
    f.click("create-rect");
    const auto created = f.shell.takeActions();
    REQUIRE(created.size() == 1);
    CHECK(std::get<ed::Create>(created[0]).kind == ed::NewEntity::Rect);
}

TEST_CASE("ED1: undo, redo and save are there when they do something") {
    namespace ed = kagami::editor;
    Fixture f;
    f.settle();
    const auto only = [&]<typename T>(std::type_identity<T>) {
        const auto actions = f.shell.takeActions();
        REQUIRE(actions.size() == 1);
        REQUIRE(std::holds_alternative<T>(actions[0]));
        return std::get<T>(actions[0]);
    };
    const auto press = [&](p::KeyCode code) {
        f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
        f.key(code);
        f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = false});
        f.settle();
    };
    for (const auto code : {p::KeyCode::Z, p::KeyCode::Y, p::KeyCode::S}) {
        press(code);
    }
    CHECK(f.shell.takeActions().empty());
    const auto menu = f.rect("file");
    f.shell.show({.canUndo = true, .canRedo = true, .modified = true});
    f.settle();
    CHECK(f.rect("file") == menu); // The mark of the change moves nothing.
    press(p::KeyCode::Z);
    (void)only(std::type_identity<ed::Undo>{});
    press(p::KeyCode::Y);
    (void)only(std::type_identity<ed::Redo>{});
    f.click("edit");
    f.click("undo");
    (void)only(std::type_identity<ed::Undo>{});
    f.click("tool-save");
    CHECK_FALSE(only(std::type_identity<ed::Save>{}).overwrite);
    press(p::KeyCode::Q);
    CHECK_FALSE(only(std::type_identity<ed::Quit>{}).discard);

    f.shell.askQuit();
    f.settle();
    f.click("quit-stay");
    CHECK(f.shell.takeActions().empty());
    f.shell.askQuit(); // Before the tree has told that the dialog closed.
    f.settle();
    REQUIRE(f.key(p::KeyCode::Escape));
    f.settle();
    CHECK_FALSE(f.shown("quit-dialog"));
    f.shell.askQuit();
    f.settle();
    f.click("quit-discard");
    CHECK(only(std::type_identity<ed::Quit>{}).discard);
    f.shell.askQuit();
    f.settle();
    f.click("quit-save");
    const auto save = only(std::type_identity<ed::Save>{});
    CHECK(save.quit);
    f.shell.askOverwrite(save); // The file is another one: the question keeps what comes after.
    f.settle();
    f.shell.askQuit();
    f.settle();
    CHECK_FALSE(f.shown("quit-dialog")); // One question at a time.
    REQUIRE(f.key(p::KeyCode::Enter));   // Which loses nothing by itself.
    CHECK(f.shell.takeActions().empty());
    f.settle();
    f.shell.askOverwrite(save);
    f.settle();
    f.click("overwrite-save");
    const auto over = only(std::type_identity<ed::Save>{});
    CHECK(over.overwrite);
    CHECK(over.quit);
}

TEST_CASE("ED0c: dropped files get an answer") {
    Fixture f;
    f.settle();
    REQUIRE(f.shell.route(p::FileDropEvent{.paths = {u8"/a/灯.glb", "/a/b"}, .x = 5, .y = 5}));
    f.settle();
    CHECK(f.text("toast-0-text") == "灯.glb +1: files cannot be imported yet");
}
} // namespace
