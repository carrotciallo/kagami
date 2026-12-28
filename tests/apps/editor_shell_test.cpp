// SPDX-License-Identifier: Apache-2.0
#include "editor_font.hpp"
#include "shell.hpp"

#include <doctest/doctest.h>

#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace {
namespace p = kagami::platform;
namespace rt = kagami::runtime;

constexpr p::ResizeEvent kViewport{1280, 720, 1.25};

struct Fixture {
    rt::Registry scene;
    rt::Entity box = scene.create();
    rt::Entity lamp = scene.create();
    kagami::editor::Shell shell{filled(), "garden", kagami::test::editorFont().fonts,
                                kagami::test::editorFont().chain,
                                kagami::test::editorFont().numbers};

    const rt::Registry& filled() {
        scene.set(box, rt::Name{"Box"});
        scene.set(box, rt::Transform{.position = {1.23456, 0, 0}});
        scene.set(lamp, rt::Name{"灯"});
        scene.set(lamp, rt::Transform{.position = {3.5, 0, 0}});
        scene.set(lamp, rt::Light{.kind = rt::LightKind::Spot, .intensity = 100.0F});
        return scene;
    }
    [[nodiscard]] bool layout() { return shell.layout(kViewport, 1.0F); }
    void settle() {
        for (int i = 0; layout(); ++i) {
            REQUIRE(i < 10);
        }
    }
    /// The place of a node that must be there.
    kagami::render_2d::UiRect rect(std::string_view name) {
        const auto placed = shell.tree().rect(shell.tree().find(name));
        REQUIRE_MESSAGE(placed.has_value(), std::string(name));
        return placed.value_or(kagami::render_2d::UiRect{});
    }
    void press(std::string_view name) {
        const auto place = rect(name);
        shell.route(
            p::MouseMoveEvent{place.x + (place.width * 0.5), place.y + (place.height * 0.5)});
        REQUIRE(shell.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    }
    void release() {
        REQUIRE(shell.route(p::MouseButtonEvent{p::MouseButton::Left, false}));
        settle();
    }
    void click(std::string_view name) {
        press(name);
        release();
    }
    bool key(p::KeyCode code) { return shell.route(p::KeyEvent{.key = code, .pressed = true}); }
    void type(const char* text) { REQUIRE(shell.route(p::TextInputEvent{p::Commit{text}})); }
    [[nodiscard]] std::string text(std::string_view name) {
        return shell.tree().describe(shell.tree().find(name))->text;
    }
    [[nodiscard]] bool shown(std::string_view name) {
        return shell.tree().visible(shell.tree().find(name));
    }
    [[nodiscard]] static std::string row(rt::Entity entity) {
        return std::format("row-{}", entity.packed());
    }
};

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
    CHECK_FALSE(f.shown(Fixture::row(f.box)));
    f.click(Fixture::row(f.lamp));
    CHECK(f.text("selection") == "灯");
    CHECK(f.text("x-value") == "3.500");
    CHECK(f.shown("intensity"));
    f.click("group-light");
    CHECK(f.shown(Fixture::row(f.lamp))); // A search looks into closed groups.
}

TEST_CASE("ED0a: number fields drag, take typed values and give up on Escape") {
    Fixture f;
    f.settle();
    CHECK(f.shell.takeCommands().empty());
    const auto position = [&] {
        const auto commands = f.shell.takeCommands();
        REQUIRE(commands.size() == 1);
        const auto& set = std::get<rt::SetTransform>(commands[0]);
        CHECK(set.entity == f.box);
        return set.transform.position;
    };
    f.press("y");
    const auto rect = f.rect("y");
    f.shell.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 25, rect.y + 2.0});
    f.shell.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 50, rect.y + 2.0});
    auto moved = position(); // One command for both steps.
    CHECK(moved.y == doctest::Approx(0.4));
    CHECK(moved.x == 1.23456); // Not the rounded number of its field.
    f.release();
    CHECK(f.shell.takeCommands().empty());

    f.click("x");
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK(f.shell.takeCommands().empty()); // Nothing was typed.
    f.click("x");
    f.type("-2.5"); // Over the selected number.
    CHECK(f.key(p::KeyCode::Enter));
    CHECK(position().x == -2.5);
    f.settle();
    for (const auto& [text, end] :
         {std::pair{"7", p::KeyCode::Escape}, {"abc", p::KeyCode::Enter}}) {
        f.click("x");
        f.type(text);
        CHECK(f.key(end));
        f.settle();
        CHECK(f.text("x-value") == "-2.500");
        CHECK(f.shell.takeCommands().empty());
    }

    f.click(Fixture::row(f.lamp));
    CHECK_FALSE(f.shell.tree().enabled(f.shell.tree().find("tool-revert"))); // It has no edit.
    f.click(Fixture::row(f.box));
    f.click("object");
    f.click("revert");
    moved = position();
    CHECK(moved.x == 1.23456);
    CHECK(moved.y == 0.0);
    CHECK(f.text("x-value") == "1.235");
}

TEST_CASE("ED0a: a rotation keeps its other angles") {
    Fixture f;
    f.settle();
    for (const auto& [name, angle] : {std::pair{"ry", "30"}, {"rx", "-20"}, {"rz", "75"}}) {
        f.click(name);
        f.type(angle);
        CHECK(f.key(p::KeyCode::Enter));
        f.settle();
    }
    const auto commands = f.shell.takeCommands();
    REQUIRE(commands.size() == 1);
    f.scene.set(f.box, std::get<rt::SetTransform>(commands[0]).transform);
    f.click(Fixture::row(f.lamp));
    f.click(Fixture::row(f.box)); // Read back from the quaternion.
    CHECK(f.text("rx-value") == "-20.0");
    CHECK(f.text("ry-value") == "30.0");
    CHECK(f.text("rz-value") == "75.0");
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
    const auto last = f.rect("sz");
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

TEST_CASE("ED0c: dropped files get an answer") {
    Fixture f;
    f.settle();
    REQUIRE(f.shell.route(p::FileDropEvent{.paths = {u8"/a/灯.glb", "/a/b"}, .x = 5, .y = 5}));
    f.settle();
    CHECK(f.text("toast-0-text") == "灯.glb +1: files cannot be imported yet");
}
} // namespace
