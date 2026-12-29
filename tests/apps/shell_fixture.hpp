// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "editor_font.hpp"
#include "shell.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/ecs.hpp>

#include <doctest/doctest.h>

#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <variant>

namespace kagami::test {
namespace p = platform;
namespace rt = runtime;

inline constexpr p::ResizeEvent kViewport{1280, 720, 1.25};

/// The interface of the editor over a scene of a box and a lamp, driven by events.
struct ShellFixture {
    rt::Registry scene;
    rt::Entity box = scene.create();
    rt::Entity lamp = scene.create();
    editor::Shell shell{filled(), "garden", editorFont().fonts, editorFont().chain,
                        editorFont().numbers};

    const rt::Registry& filled() {
        scene.set(box, rt::Name{"Box"});
        scene.set(box, rt::Transform{.position = {1.23456, 0, 0}});
        scene.set(lamp, rt::Name{"灯"});
        scene.set(lamp, rt::Transform{.position = {3.5, 0, 0}});
        scene.set(lamp, rt::Light{.kind = rt::LightKind::Spot, .intensity = 100.0F});
        return scene;
    }
    p::ResizeEvent viewport = kViewport;
    [[nodiscard]] bool layout() { return shell.layout(viewport, 1.0F); }
    void settle() {
        for (int i = 0; layout(); ++i) {
            REQUIRE(i < 10);
        }
    }
    /// The place of a node that must be there.
    render_2d::UiRect rect(std::string_view name) {
        const auto placed = shell.tree().rect(shell.tree().find(name));
        REQUIRE_MESSAGE(placed.has_value(), std::string(name));
        return placed.value_or(render_2d::UiRect{});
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
        CAPTURE(name);
        press(name);
        release();
    }
    bool key(p::KeyCode code) { return shell.route(p::KeyEvent{.key = code, .pressed = true}); }
    void type(const char* text) { REQUIRE(shell.route(p::TextInputEvent{p::Commit{text}})); }
    [[nodiscard]] std::string text(std::string_view name) {
        const auto* node = shell.tree().describe(shell.tree().find(name));
        REQUIRE_MESSAGE(node != nullptr, std::string(name));
        return node->text;
    }
    [[nodiscard]] bool shown(std::string_view name) {
        return shell.tree().visible(shell.tree().find(name));
    }
    /// The transform that the only edit since the last call gives the box, which has it then.
    rt::Transform edited() {
        const auto actions = shell.takeActions();
        REQUIRE(actions.size() == 1);
        const auto& components = std::get<editor::SceneEdit>(actions[0]).edit.components;
        REQUIRE(components.size() == 1);
        CHECK(components[0].entity == box);
        REQUIRE(components[0].component == rt::kComponentId<rt::Transform>);
        rt::Transform transform;
        std::memcpy(&transform, components[0].value.data(), sizeof(transform));
        scene.set(box, transform); // As the world does it.
        return transform;
    }
    [[nodiscard]] static std::string row(rt::Entity entity) {
        return std::format("row-{}", entity.packed());
    }
};

} // namespace kagami::test
