// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "gallery.hpp"
#include "kit.hpp"

#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace p = platform;
namespace ui = render_2d;
namespace w = widgets;

/// The gallery page in a window of its own, driven as an application does.
struct GalleryFixture {
    p::ResizeEvent viewport{800, 700, 1.0};
    ui::UiTree tree;
    ui::UiNodeId root = w::Kit(tree).add({}, {.id = "root", .paint = {.fill = w::theme::kPanel}});
    w::Hints hints{tree};
    w::Toasts toasts{tree};
    w::Gallery gallery{tree, root, hints, toasts};
    std::vector<ui::UiEvent> events; ///< Of the last frame.

    GalleryFixture(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain)
        : tree(fonts, chain, w::Gallery::kNodes) {
        tree.setPointerFocusRing(false); // As in the editor.
        frame();
    }
    /// True if the components changed by themselves.
    bool frame(float seconds = 0.0F) {
        events = tree.takeEvents();
        for (const auto& event : events) {
            gallery.handle(event);
        }
        const bool toast = toasts.update(seconds);
        const bool hint = hints.update(seconds);
        const bool menu = gallery.update(seconds);
        tree.layout(viewport);
        return toast || hint || menu;
    }
    [[nodiscard]] ui::UiRect rect(std::string_view id) const {
        const auto found = tree.rect(tree.find(id));
        REQUIRE_MESSAGE(found.has_value(), std::string(id));
        return found.value_or(ui::UiRect{});
    }
    void over(std::string_view id) {
        const ui::UiRect at = rect(id);
        tree.route(p::MouseMoveEvent{at.x + (at.width / 2.0), at.y + (at.height / 2.0)});
    }
    void button(bool down, p::MouseButton which = p::MouseButton::Left) {
        tree.route(p::MouseButtonEvent{which, down});
        frame();
    }
    void click(std::string_view id, p::MouseButton which = p::MouseButton::Left) {
        over(id);
        button(true, which);
        button(false, which);
    }
    void press(p::KeyCode key) {
        tree.route(p::KeyEvent{.key = key, .pressed = true});
        frame();
    }
    void type(const char* text) {
        tree.route(p::TextInputEvent{p::Commit{text}});
        frame();
    }
    [[nodiscard]] bool shown(std::string_view id) const { return tree.visible(tree.find(id)); }
    [[nodiscard]] const ui::UiNodeDesc& node(std::string_view id) const {
        const auto* desc = tree.describe(tree.find(id));
        REQUIRE_MESSAGE(desc != nullptr, std::string(id));
        return *desc;
    }
    [[nodiscard]] bool checked(std::string_view id) const { return !node(id).icon.empty(); }
};

} // namespace kagami::test
