// SPDX-License-Identifier: Apache-2.0
// The tools of the viewport and the outliner with groups and prefabs (RFC 0006 §3.4 and §4 ED1).
#include "scene_document.hpp"
#include "shell.hpp"
#include "shell_fixture.hpp"

#include <doctest/doctest.h>

#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {
namespace ed = kagami::editor;
namespace p = kagami::platform;
namespace rt = kagami::runtime;

constexpr std::string_view kLamp = R"({
  "schema_version": 33,
  "entities": [
    {"id": 1, "components": {"Name": {"value": "post"}, "Transform": {}}},
    {"id": 2, "components": {"Name": {"value": "bulb"}, "Transform": {"position": [0, 1, 0]},
      "Light": {"kind": "Spot", "intensity": 5}}}
  ]
})";
constexpr std::string_view kScene = R"({
  "schema_version": 33,
  "resources": {"Camera": {"position": [0, 0, 10]}},
  "entities": [
    {"id": 1, "components": {"Name": {"value": "ball"}, "Transform": {}}},
    {"id": 2, "components": {"Name": {"value": "box"}, "Transform": {"position": [-3, 0, 0]}}}
  ],
  "groups": [{"id": 1, "name": "Props", "members": [2]}],
  "prefabs": [{"id": 1, "prefab": "11111111-2222-4333-8444-555555555555", "position": [2, 0, 0]}]
})";

struct Fixture {
    ed::SceneDocument document =
        ed::SceneDocument::open(std::string(kScene), [](const kagami::Guid&) {
            return kagami::Result<std::string>(std::string(kLamp));
        }).value();
    rt::World world = rt::World::create(document.scene()).value();
    ed::Shell shell{world.registry(), "test", kagami::test::editorFont().fonts,
                    kagami::test::editorFont().chain, kagami::test::editorFont().numbers};

    Fixture() {
        shell.setScene(world.registry(), &document, "test");
        settle();
        settle();
    }
    void settle() {
        const auto& camera = world.registry().resource<rt::Camera>();
        for (int i = 0; shell.layout(kagami::test::kViewport, 1.0F); ++i) {
            REQUIRE(i < 10);
        }
        shell.viewport().setFrame(
            {.rect = shell.sceneRect(),
             .scale = kagami::test::kViewport.scale,
             .camera = {.position = camera.position, .rotation = camera.rotation}});
    }
    [[nodiscard]] rt::Entity entity(std::uint64_t id) const {
        return document.ids().entities.at(id);
    }
    [[nodiscard]] rt::Entity member(std::size_t index) const {
        return document.entitiesOf(1)[index];
    }
    [[nodiscard]] p::MouseMoveEvent at(const kagami::Vec3d& place, float right = 0) const {
        const auto rect = shell.sceneRect();
        const auto scale = kagami::test::kViewport.scale;
        const ed::ViewProjection view{.cameraPos = {0, 0, 10},
                                      .width = static_cast<float>(rect.extent.width / scale),
                                      .height = static_cast<float>(rect.extent.height / scale),
                                      .verticalFov = 1.0F};
        const auto pixel = view.project(place).value_or(kagami::Vec2{});
        return {rect.x + ((pixel.x + right) * scale), rect.y + (pixel.y * scale)};
    }
    void press(const p::MouseMoveEvent& where) {
        shell.route(where);
        CHECK(shell.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    }
    void release() { shell.route(p::MouseButtonEvent{p::MouseButton::Left, false}); }
    /// Does the edits, as the owner of the document.
    void perform() {
        for (const ed::Action& action : shell.takeActions()) {
            if (const auto* edit = std::get_if<ed::SceneEdit>(&action)) {
                REQUIRE(document.apply(world, edit->info, edit->edit).has_value());
            } else if (const auto* text = std::get_if<ed::TextEdit>(&action)) {
                const auto changed = text->change(document.text());
                REQUIRE(changed.has_value());
                REQUIRE(document.applyText(world, text->info, *changed).has_value());
            }
        }
        shell.reload();
        settle();
    }
    [[nodiscard]] kagami::Vec3d placeOf(rt::Entity entity) const {
        return world.registry().get<rt::Transform>(entity)->position;
    }
};

TEST_CASE("Viewport: a click asks what is there, an icon answers at once") {
    Fixture f;
    f.press(f.at({0, 3, 0}));
    f.release();
    const auto actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK_FALSE(std::get<ed::Pick>(actions.front()).extend);
    f.shell.showPicked({}, false);
    CHECK(f.shell.selection().empty());

    f.press(f.at({-3, 0, 0})); // The box has no model, so it shows an icon.
    f.release();
    CHECK(f.shell.takeActions().empty());
    CHECK(f.shell.selection() == std::vector{f.entity(2)});

    f.press(f.at({0, 3, 0}));
    f.shell.route(f.at({1, 3, 0})); // No click any more.
    f.release();
    CHECK(f.shell.takeActions().empty());
}

TEST_CASE("Viewport: the tool moves the selection along an axis, as one edit") {
    Fixture f;
    f.shell.select({f.entity(2), f.entity(1)});
    f.settle();
    f.press(f.at({0, 0, 0}, 60)); // On the X handle, 90 pixels long.
    for (const float right : {80.0F, 100.0F, 120.0F}) {
        f.shell.route(f.at({0, 0, 0}, right));
    }
    CHECK(f.shell.viewport().dragging());
    f.perform();
    const kagami::Vec3d moved = f.placeOf(f.entity(1));
    CHECK(moved.x > 0.5);
    CHECK(moved.y == 0.0);
    CHECK(f.placeOf(f.entity(2)).x == doctest::Approx(moved.x - 3.0));
    f.shell.route(f.at({0, 0, 0}, 140));
    f.perform();
    f.release();
    CHECK_FALSE(f.shell.viewport().dragging());
    REQUIRE(f.document.undo(f.world).has_value());
    CHECK(f.document.text() == kScene);

    // The release goes to another window.
    f.press(f.at({0, 0, 0}, 60));
    f.shell.route(f.at({0, 0, 0}, 80));
    f.perform();
    f.shell.route(p::FocusEvent{false});
    CHECK_FALSE(f.shell.viewport().dragging());
    f.shell.route(p::FocusEvent{true});
    f.shell.route(f.at({0, 0, 0}, 140));
    CHECK(f.shell.takeActions().empty());
    REQUIRE(f.document.undo(f.world).has_value());
    f.shell.reload();
    f.settle();

    f.press(f.at({0, 0, 0}, 60));
    f.shell.route(f.at({0, 0, 0}, 80));
    CHECK(f.shell.route(p::KeyEvent{.key = p::KeyCode::Escape, .pressed = true}));
    const auto actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK(std::holds_alternative<ed::CancelDrag>(actions.front()));
}

TEST_CASE("Viewport: an instance is picked as a whole first, and its place moves") {
    Fixture f;
    f.shell.showPicked(f.member(1), false);
    CHECK(f.shell.selection().size() == 2);
    f.settle();
    f.press(f.at({2, 0, 0}, 60));
    f.shell.route(f.at({2, 0, 0}, 100));
    f.perform();
    f.release();
    CHECK(f.document.metadata().prefabs.front().position.x > 2.2);
    CHECK(f.document.metadata().prefabs.front().overridesJson.empty());
    CHECK(f.placeOf(f.member(1)).y == doctest::Approx(1.0));

    f.shell.showPicked(f.member(1), false); // Now the part.
    CHECK(f.shell.selection() == std::vector{f.member(1)});
    f.shell.showPicked(f.entity(1), true);
    CHECK(f.shell.selection().size() == 2);
    f.shell.showPicked(f.entity(1), true);
    CHECK(f.shell.selection().size() == 1);
}

TEST_CASE("Outliner: groups and instances hold their entities") {
    Fixture f;
    const auto shown = [&](const std::string& id) {
        return f.shell.tree().visible(f.shell.tree().find(id));
    };
    const std::string group = std::format("row-{}", 0x4000'0001U);
    const std::string instance = std::format("row-{}", 0x8000'0001U);
    REQUIRE(shown(group));
    REQUIRE(shown(instance));
    f.shell.route(p::KeyEvent{.key = p::KeyCode::Escape, .pressed = true});
    const auto click = [&](const std::string& id) {
        const auto rect = f.shell.tree().rect(f.shell.tree().find(id)).value();
        f.press({rect.x + 60.0, rect.y + 4.0});
        f.release();
        f.settle();
    };
    click(instance);
    CHECK(f.shell.selection().size() == 2);
    click(group);
    CHECK(f.shell.selection() == std::vector{f.entity(2)});
    // Ungroup, then group all.
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftShift, .pressed = true});
    f.shell.route(p::KeyEvent{.key = p::KeyCode::G, .pressed = true, .label = p::KeyCode::G});
    f.shell.route(p::KeyEvent{.key = p::KeyCode::LeftShift, .pressed = false});
    f.perform();
    CHECK(f.document.metadata().groups.empty());
    f.shell.select({f.entity(1), f.member(0), f.member(1)});
    f.shell.route(p::KeyEvent{.key = p::KeyCode::G, .pressed = true, .label = p::KeyCode::G});
    f.perform();
    REQUIRE(f.document.metadata().groups.size() == 1);
    CHECK(f.document.metadata().groups.front().members == std::vector<std::uint64_t>{1});
    CHECK(f.document.metadata().prefabs.front().group == f.document.metadata().groups.front().id);
}

} // namespace
