// SPDX-License-Identifier: Apache-2.0
#include "trial.hpp"

#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <format>

namespace {
namespace p = kagami::platform;
namespace rt = kagami::runtime;

TEST_CASE("ED0a: filter, inspect and adjust a paused preview without editing the scene") {
    rt::Registry scene;
    const auto first = scene.create();
    scene.set(first, rt::Name{"Box"});
    const auto lamp = scene.create();
    scene.set(lamp, rt::Name{"灯"});
    scene.set(lamp, rt::Transform{.position = {3.5, 0, 0}});
    const auto bytes = p::readFile(KAGAMI_EDITOR_FONT);
    REQUIRE(bytes);
    kagami::render_2d::FontLibrary fonts;
    const auto font = fonts.addFont(*bytes);
    REQUIRE(font);
    kagami::editor::Trial trial(scene, fonts, std::array{*font});
    auto& tree = trial.tree();
    constexpr p::ResizeEvent viewport{1280, 720, 1.25};
    REQUIRE(trial.layout(viewport));
    CHECK_FALSE(trial.layout(viewport));
    const auto click = [&](std::string_view name, double ratio = 0.5) {
        const auto rect = tree.rect(tree.find(name));
        REQUIRE(rect.has_value());
        trial.route(p::MouseMoveEvent{rect->x + rect->width * ratio, rect->y + rect->height * 0.5});
        REQUIRE(trial.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
        REQUIRE(trial.route(p::MouseButtonEvent{p::MouseButton::Left, false}));
        REQUIRE(trial.layout(viewport));
    };
    click("filter");
    REQUIRE(tree.takeTextInputState().value_or(p::TextInputState{}).enabled);
    REQUIRE(trial.route(p::TextInputEvent{p::Preedit{"灯", 3, 3}}));
    REQUIRE(trial.layout(viewport));
    CHECK(tree.describe(tree.find("filter"))->text.empty());
    REQUIRE(trial.route(p::TextInputEvent{p::Commit{"灯"}}));
    REQUIRE(trial.layout(viewport));
    const auto box = tree.find(std::format("row-{}", first.packed()));
    CHECK_FALSE(tree.describe(box)->shown);
    click(std::format("row-{}", lamp.packed()));
    CHECK(tree.describe(tree.find("selection"))->text == "灯");
    CHECK(tree.describe(tree.find("x"))->text.contains("3.500"));
    click("view");
    click("clear");
    CHECK(tree.describe(box)->shown);
    click("exposure", 0.75);
    CHECK(trial.exposureOffset() == doctest::Approx(2.0));
    click("reset");
    CHECK(trial.exposureOffset() == 0);
    click("view");
    click("toggle");
    CHECK_FALSE(tree.visible(tree.find("inspector")));
    CHECK_FALSE(trial.layout(viewport));
}
} // namespace
