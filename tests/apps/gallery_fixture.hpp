// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "gallery.hpp"
#include "gallery_data.hpp"
#include "gallery_dock.hpp"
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

/// A page of components in a window of its own, driven as an application does.
struct PageFixture {
    p::ResizeEvent viewport{800, 700, 1.0};
    ui::UiTree tree;
    ui::UiNodeId root = w::Kit(tree).add({}, {.id = "root", .paint = {.fill = w::theme::kPanel}});
    w::Hints hints{tree};
    w::Toasts toasts{tree};
    std::vector<ui::UiEvent> events; ///< Of the last frame.

    PageFixture(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain, ui::FontId numbers,
                std::uint32_t nodes)
        : tree(fonts, chain, nodes, numbers) {
        tree.setPointerFocusRing(false); // As in the editor.
    }
    virtual ~PageFixture() = default;
    PageFixture(const PageFixture&) = delete;
    PageFixture& operator=(const PageFixture&) = delete;
    PageFixture(PageFixture&&) = delete;
    PageFixture& operator=(PageFixture&&) = delete;
    virtual void handle(const ui::UiEvent& event) = 0;
    /// True if the page changed by itself.
    virtual bool update(float seconds) = 0;

    [[nodiscard]] ui::UiTree& shownTree() { return tree; }
    /// True if the components changed by themselves.
    bool frame(float seconds = 0.0F) {
        events = tree.takeEvents();
        for (const auto& event : events) {
            handle(event);
        }
        const bool toast = toasts.update(seconds);
        const bool hint = hints.update(seconds);
        const bool page = update(seconds);
        tree.layout(viewport);
        return toast || hint || page;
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
    /// Presses at `id` and lets go `x` and `y` logical pixels further.
    void drag(std::string_view id, double x, double y) {
        const ui::UiRect at = rect(id);
        const double fromX = at.x + (at.width / 2.0);
        const double fromY = at.y + (at.height / 2.0);
        tree.route(p::MouseMoveEvent{fromX, fromY});
        button(true);
        tree.route(p::MouseMoveEvent{fromX + (x * viewport.scale), fromY + (y * viewport.scale)});
        frame();
        button(false);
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
    void hold(p::KeyCode key, bool down) { tree.route(p::KeyEvent{.key = key, .pressed = down}); }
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

struct GalleryFixture : PageFixture {
    w::Gallery gallery{tree, root, hints, toasts};

    GalleryFixture(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain,
                   ui::FontId numbers)
        : PageFixture(fonts, chain, numbers, w::Gallery::kNodes) {
        frame();
    }
    void handle(const ui::UiEvent& event) override { gallery.handle(event); }
    bool update(float seconds) override { return gallery.update(seconds); }
};

struct DataFixture : PageFixture {
    w::DataGallery gallery{tree, root, toasts};

    DataFixture(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain, ui::FontId numbers)
        : PageFixture(fonts, chain, numbers, w::DataGallery::kNodes) {
        frame();
        frame(); // The lists know their size now.
    }
    void handle(const ui::UiEvent& event) override { gallery.handle(event); }
    bool update(float /*seconds*/) override { return gallery.update(); }
};

struct DockFixture : PageFixture {
    w::DockGallery gallery{tree, root, toasts};

    DockFixture(const ui::FontLibrary& fonts, std::span<const ui::FontId> chain, ui::FontId numbers)
        : PageFixture(fonts, chain, numbers, w::DockGallery::kNodes) {
        frame();
        frame(); // The page knows its size now.
    }
    void handle(const ui::UiEvent& event) override { gallery.handle(event); }
    bool update(float /*seconds*/) override { return gallery.update(viewport.scale); }
};

} // namespace kagami::test
