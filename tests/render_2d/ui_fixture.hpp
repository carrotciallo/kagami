// SPDX-License-Identifier: Apache-2.0
#pragma once

// A UI tree with a font and without a window, for the tests of its input.
#include <kagami/render_2d/ui.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::test {

struct Fixture {
    render_2d::FontLibrary fonts;
    render_2d::UiTree tree{fonts, std::array{font()}, 16};
    render_2d::UiNodeId root = tree.add({}, {.id = "root"}).value();

    render_2d::FontId font() {
        std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / "NotoSansSC-Regular.otf",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
        return fonts.addFont(std::as_bytes(std::span(bytes))).value();
    }
    render_2d::UiNodeId add(render_2d::UiNodeDesc desc) {
        return tree.add(root, std::move(desc)).value();
    }
    [[nodiscard]] float top(render_2d::UiNodeId id) const {
        return tree.rect(id).value_or(render_2d::UiRect{.y = -1.0F}).y;
    }
    bool press(platform::KeyCode key) {
        return tree.route(platform::KeyEvent{.key = key, .pressed = true});
    }
    void release(platform::KeyCode key) {
        tree.route(platform::KeyEvent{.key = key, .pressed = false});
    }
    void move(double x, double y) { tree.route(platform::MouseMoveEvent{x, y}); }
    bool button(bool down, std::uint8_t clicks = 1,
                platform::MouseButton which = platform::MouseButton::Left) {
        return tree.route(platform::MouseButtonEvent{which, down, clicks});
    }
    /// True if the press is not for gameplay.
    bool click(double x, double y, std::uint8_t clicks = 1) {
        move(x, y);
        const bool used = button(true, clicks);
        button(false);
        return used;
    }
    void type(const char* text) { tree.route(platform::TextInputEvent{platform::Commit{text}}); }
    [[nodiscard]] std::string text(render_2d::UiNodeId id) const { return tree.describe(id)->text; }
};

/// Records what UiTree::sync() asks of it.
class RecordingWindow final : public platform::Window {
public:
    Result<void> pollEvents(std::vector<platform::WindowEvent>& /*out*/) override { return {}; }
    [[nodiscard]] platform::Extent framebufferExtent() const override { return {}; }
    [[nodiscard]] double contentScale() const override { return 1.0; }
    [[nodiscard]] platform::NativeWindowHandle nativeHandle() const override { return {}; }
    [[nodiscard]] platform::WindowBackend backend() const override {
        return platform::WindowBackend::Auto;
    }
    void setFullscreen(bool /*fullscreen*/) override {}
    [[nodiscard]] bool fullscreen() const override { return false; }
    void setTextInput(const platform::TextInputState& state) override { textInput = state.enabled; }
    void setClipboard(std::string text) override { clipboard = std::move(text); }
    void requestPaste() override { ++pastes; }
    void setCursor(platform::CursorShape shape) override { cursor = shape; }
    Result<void> setPointerLocked(bool /*locked*/) override { return {}; }
    [[nodiscard]] bool pointerLocked() const override { return false; }

    bool textInput = false;
    std::string clipboard;
    int pastes = 0;
    platform::CursorShape cursor = platform::CursorShape::Arrow;
};

} // namespace kagami::test
