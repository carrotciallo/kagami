// SPDX-License-Identifier: Apache-2.0
#include "trial.hpp"

#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <array>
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
    kagami::render_2d::FontLibrary fonts;
    std::array<kagami::render_2d::FontId, 1> chain{font()};
    kagami::editor::Trial trial{filled(), fonts, chain};

    kagami::render_2d::FontId font() {
        const auto bytes = p::readFile(KAGAMI_EDITOR_FONT);
        REQUIRE(bytes);
        return fonts.addFont(*bytes).value();
    }
    const rt::Registry& filled() {
        scene.set(box, rt::Name{"Box"});
        scene.set(box, rt::Transform{.position = {1.23456, 0, 0}});
        scene.set(lamp, rt::Name{"灯"});
        scene.set(lamp, rt::Transform{.position = {3.5, 0, 0}});
        scene.set(lamp, rt::Light{.kind = rt::LightKind::Spot, .intensity = 100.0F});
        return scene;
    }
    [[nodiscard]] bool layout() { return trial.layout(kViewport, 1.0F); }
    void settle() {
        for (int i = 0; layout(); ++i) {
            REQUIRE(i < 10);
        }
    }
    /// The place of a node that must be there.
    kagami::render_2d::UiRect rect(std::string_view name) {
        const auto placed = trial.tree().rect(trial.tree().find(name));
        REQUIRE_MESSAGE(placed.has_value(), std::string(name));
        return placed.value_or(kagami::render_2d::UiRect{});
    }
    void press(std::string_view name) {
        const auto place = rect(name);
        trial.route(
            p::MouseMoveEvent{place.x + (place.width * 0.5), place.y + (place.height * 0.5)});
        REQUIRE(trial.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    }
    void release() {
        REQUIRE(trial.route(p::MouseButtonEvent{p::MouseButton::Left, false}));
        settle();
    }
    void click(std::string_view name) {
        press(name);
        release();
    }
    bool key(p::KeyCode code) { return trial.route(p::KeyEvent{.key = code, .pressed = true}); }
    void type(const char* text) { REQUIRE(trial.route(p::TextInputEvent{p::Commit{text}})); }
    [[nodiscard]] std::string text(std::string_view name) {
        return trial.tree().describe(trial.tree().find(name))->text;
    }
    [[nodiscard]] bool shown(std::string_view name) {
        return trial.tree().visible(trial.tree().find(name));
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
    f.trial.route(p::MouseMoveEvent{640, 300}); // Over the scene.
    CHECK_FALSE(f.trial.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
    CHECK_FALSE(f.layout());
    f.trial.route(p::MouseMoveEvent{100, 700}); // Over the outliner: no look around.
    CHECK(f.trial.route(p::MouseButtonEvent{p::MouseButton::Right, true}));
}

TEST_CASE("ED0a: the outliner filters by composed text and shows the selection") {
    Fixture f;
    f.settle();
    f.click("filter");
    REQUIRE(f.trial.tree().takeTextInputState().value_or(p::TextInputState{}).enabled);
    REQUIRE(f.trial.route(p::TextInputEvent{p::Preedit{"灯", 3, 3}}));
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
    CHECK(f.trial.takeCommands().empty());
    const auto position = [&] {
        const auto commands = f.trial.takeCommands();
        REQUIRE(commands.size() == 1);
        const auto& set = std::get<rt::SetTransform>(commands[0]);
        CHECK(set.entity == f.box);
        return set.transform.position;
    };
    f.press("y");
    const auto rect = f.rect("y");
    f.trial.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 25, rect.y + 2.0});
    f.trial.route(p::MouseMoveEvent{rect.x + (rect.width * 0.5) + 50, rect.y + 2.0});
    auto moved = position(); // One command for both steps.
    CHECK(moved.y == doctest::Approx(0.4));
    CHECK(moved.x == 1.23456); // Not the rounded number of its field.
    f.release();
    CHECK(f.trial.takeCommands().empty());

    f.click("x");
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK(f.trial.takeCommands().empty()); // Nothing was typed.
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
        CHECK(f.trial.takeCommands().empty());
    }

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
    const auto commands = f.trial.takeCommands();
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
    f.trial.route(p::MouseMoveEvent{640, 500});
    CHECK(f.trial.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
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
    f.trial.route(p::MouseMoveEvent{track.x + (track.width * 0.75), track.y + 1.0});
    f.release();
    CHECK(f.trial.exposureOffset() == doctest::Approx(2.0));
    f.click("reset");
    CHECK(f.trial.exposureOffset() == 0);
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
    f.trial.route(p::MouseMoveEvent{1276, 400});
    f.settle();
    CHECK(f.shown("dock-preview"));
    f.release();
    CHECK(f.rect("dock-center").x == 0.0F);
    const auto docked = f.rect("outliner");
    CHECK(docked.x + docked.width == 1280.0F);
    CHECK(f.shown(Fixture::row(f.lamp)));

    REQUIRE(f.key(p::KeyCode::F4));
    f.settle();
    CHECK_FALSE(f.trial.tree().find("dock-tab-outliner").isValid());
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
} // namespace
