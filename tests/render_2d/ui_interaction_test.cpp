// SPDX-License-Identifier: Apache-2.0
// Selection, dragging and transitions of the retained UI (docs/ui.md §6.3, §6.5).
#include <kagami/render_2d/ui.hpp>

#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;

namespace {

constexpr p::ResizeEvent kViewport{200, 120, 2.0};

struct Fixture {
    ui::FontLibrary fonts;
    ui::UiTree tree{fonts, std::array{font()}, 12};
    ui::UiNodeId root = tree.add({}, {.id = "root"}).value();

    ui::FontId font() {
        std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / "NotoSansSC-Regular.otf",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
        return fonts.addFont(std::as_bytes(std::span(bytes))).value();
    }
    ui::UiNodeId add(ui::UiNodeDesc desc) { return tree.add(root, std::move(desc)).value(); }
    bool press(p::KeyCode key) { return tree.route(p::KeyEvent{.key = key, .pressed = true}); }
    void release(p::KeyCode key) { tree.route(p::KeyEvent{.key = key, .pressed = false}); }
    void move(double x, double y) { tree.route(p::MouseMoveEvent{x, y}); }
    void button(bool down) { tree.route(p::MouseButtonEvent{p::MouseButton::Left, down}); }
    void type(const char* text) { tree.route(p::TextInputEvent{p::Commit{text}}); }
    [[nodiscard]] std::string text(ui::UiNodeId id) const { return tree.describe(id)->text; }
};

} // namespace

TEST_CASE("UI text fields select with Shift, Ctrl+A and the pointer, and typing replaces it") {
    Fixture f;
    const auto field = f.add({.kind = ui::UiKind::TextField, .id = "field", .height = 30});
    f.tree.layout(kViewport);
    REQUIRE(f.tree.focus(field));
    f.type("你好ab");
    f.press(p::KeyCode::LeftShift);
    CHECK(f.press(p::KeyCode::Left));
    CHECK(f.press(p::KeyCode::Left));
    f.release(p::KeyCode::LeftShift);
    f.type("界");
    CHECK(f.text(field) == "你好界");

    f.press(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::A));
    f.release(p::KeyCode::LeftControl);
    CHECK(f.press(p::KeyCode::Backspace));
    CHECK(f.text(field).empty());

    f.type("one");
    f.tree.layout(kViewport);
    f.move(1, 20);
    f.button(true);
    f.move(190, 20);
    f.button(false);
    f.type("two");
    CHECK(f.text(field) == "two");

    REQUIRE(f.tree.selectAll(field));
    CHECK(f.press(p::KeyCode::Left)); // Only drops the selection, to its start.
    f.type("0");
    CHECK(f.text(field) == "0two");
}

TEST_CASE("UI drags start after a few pixels, report logical ones and press no button") {
    Fixture f;
    f.add({.kind = ui::UiKind::Button, .id = "number", .height = 30, .draggable = true});
    f.tree.layout(kViewport);
    f.move(20, 20);
    f.button(true);
    (void)f.tree.takeEvents(); // The focus.
    f.move(24, 20);
    CHECK(f.tree.takeEvents().empty());
    f.move(40, 100); // The capture holds beside the node.
    f.move(30, 100);
    f.button(false);
    const auto events = f.tree.takeEvents();
    REQUIRE(events.size() == 3);
    CHECK(events[0].kind == ui::UiEventKind::Drag);
    CHECK(std::get<float>(events[0].value) == 10.0F);
    CHECK(std::get<float>(events[1].value) == -5.0F);
    CHECK(events[2].kind == ui::UiEventKind::DragEnd);

    f.move(20, 20);
    f.button(true);
    f.move(22, 20);
    f.button(false);
    const auto click = f.tree.takeEvents();
    REQUIRE(click.size() == 1);
    CHECK(click[0].kind == ui::UiEventKind::Activate);
}

TEST_CASE("UI transitions end, and an idle tree asks for no new picture") {
    Fixture f;
    f.add({.kind = ui::UiKind::Button, .id = "button", .height = 30, .transition = 0.1F});
    const auto popup = f.add({.id = "popup", .height = 10, .transition = 0.1F, .shown = false});
    f.tree.layout(kViewport);
    const auto frames = [&] {
        int count = 0;
        while (f.tree.advance(0.04F)) {
            REQUIRE(++count < 10);
        }
        return count;
    };
    (void)frames();
    CHECK_FALSE(f.tree.advance(0.04F));
    f.move(20, 20);
    CHECK(frames() == 3);
    f.move(24, 20); // Still the same node.
    CHECK_FALSE(f.tree.advance(0.04F));
    CHECK(f.tree.setShown(popup, true));
    CHECK(frames() == 3);
    f.move(20, 110);
    CHECK(frames() == 3);
}
