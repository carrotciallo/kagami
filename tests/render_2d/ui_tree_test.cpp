// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/ui.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

namespace ui = kagami::render_2d;
namespace p = kagami::platform;

namespace {

ui::UiNodeDesc box(std::string name, float width, float height, ui::UiKind kind) {
    return {.kind = kind, .id = std::move(name), .width = width, .height = height};
}

ui::UiNodeDesc overlay(std::string name, ui::UiRect rect, ui::UiKind kind) {
    return {.kind = kind, .id = std::move(name), .style = {.absolute = rect}};
}

ui::FontId font(ui::FontLibrary& fonts) {
    std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / "NotoSansSC-Regular.otf",
                       std::ios::binary);
    REQUIRE(file.good());
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    return fonts.addFont(std::as_bytes(std::span(bytes))).value();
}

} // namespace

TEST_CASE("UI tree keeps stable ids, clears input on removal and skips clean subtrees") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 12);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto first = tree.add(root, box("first", 40, 20, ui::UiKind::Button)).value();
    const auto second = tree.add(root, box("second", 40, 20, ui::UiKind::Button)).value();
    CHECK_FALSE(tree.add(root, box("first", 40, 20, ui::UiKind::Button)));
    const p::ResizeEvent viewport{120, 120, 1.5};
    tree.layout(viewport);
    CHECK(tree.lastLayoutVisits() == 3);
    tree.layout(viewport);
    CHECK(tree.lastLayoutVisits() == 0);
    CHECK(tree.setStyle(first, {.minWidth = 24}));
    tree.layout(viewport);
    CHECK(tree.lastLayoutVisits() == 2);

    tree.route(p::MouseMoveEvent{10, 10});
    CHECK(tree.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    CHECK(tree.focused() == first);
    CHECK(tree.captured() == first);
    CHECK(tree.remove(first));
    CHECK_FALSE(tree.focused().isValid());
    CHECK_FALSE(tree.captured().isValid());
    CHECK_FALSE(tree.hovered().isValid());
    CHECK(tree.describe(first) == nullptr);
    CHECK(tree.find("second") == second);
    const auto replacement = tree.add(root, box("first", 40, 20, ui::UiKind::Button)).value();
    CHECK(replacement != first);
    CHECK(replacement.index() == first.index());
}

TEST_CASE("UI hidden nodes take no space and no input until they show again") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 12);
    CHECK_FALSE(tree.add({}, {.id = "root", .shown = false}).has_value());
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto card = tree.add(root, {.id = "card"}).value();
    const auto first = tree.add(card, box("first", 40, 20, ui::UiKind::Button)).value();
    const auto second = tree.add(root, box("second", 40, 20, ui::UiKind::Button)).value();
    const p::ResizeEvent viewport{120, 120, 1.0};
    tree.layout(viewport);
    const auto top = [&] { return tree.rect(second).value_or(ui::UiRect{.y = -1.0F}).y; };
    CHECK(top() == 20.0F);
    REQUIRE(tree.activate(first).has_value());
    CHECK(tree.focused() == first);

    CHECK_FALSE(tree.setShown(root, false));
    CHECK(tree.setShown(card, false));
    CHECK_FALSE(tree.focused().isValid());
    CHECK_FALSE(tree.visible(first)); // At once, not from the next layout on.
    CHECK(tree.hitTest(10, 10) != first);
    tree.layout(viewport);
    CHECK_FALSE(tree.visible(first));
    CHECK_FALSE(tree.activate(first).has_value());
    CHECK(top() == 0.0F);
    CHECK(tree.hitTest(10, 10) == second);
    CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}));
    CHECK(tree.focused() == second);

    CHECK(tree.setShown(card, true));
    tree.layout(viewport);
    CHECK(tree.hitTest(10, 10) == first);
    CHECK(top() == 20.0F);
}

TEST_CASE("UI router consumes pointer capture, Tab and directional focus in stable order") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 12);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto a = tree.add(root, overlay("a", {0, 0, 30, 30}, ui::UiKind::Toggle)).value();
    const auto b = tree.add(root, overlay("b", {12, 8, 25, 25}, ui::UiKind::Button)).value();
    const auto c = tree.add(root, overlay("c", {80, 5, 20, 20}, ui::UiKind::Slider)).value();
    const auto d = tree.add(root, overlay("d", {10, 48, 22, 24}, ui::UiKind::Button)).value();
    tree.layout({120, 100, 1});
    CHECK(tree.hitTest(20, 16) == b);
    CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}));
    CHECK(tree.focused() == a);
    CHECK(tree.gamepad(p::GamepadButton::DpadDown));
    CHECK(tree.focused() == b);
    CHECK(tree.gamepad(p::GamepadButton::DpadDown));
    CHECK(tree.focused() == d);
    CHECK(tree.setNeighbor(d, ui::UiNav::Right, c));
    CHECK(tree.gamepad(p::GamepadButton::DpadRight));
    CHECK(tree.focused() == c);
    CHECK(tree.gamepad(p::GamepadButton::DpadRight)); // Moves the slider, not the focus.
    CHECK(tree.focused() == c);
    CHECK(tree.describe(c)->value == doctest::Approx(0.05F));
    tree.route(p::KeyEvent{.key = p::KeyCode::LeftShift, .pressed = true});
    CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}));
    CHECK(tree.focused() == b);
    CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Down, .pressed = true}));
    CHECK(tree.focused() == d);
    CHECK_FALSE(tree.focus(root));
    CHECK(tree.focus(b));
    CHECK(tree.focused() == b);

    tree.takeEvents().clear();
    tree.route(p::MouseMoveEvent{85, 12});
    CHECK(tree.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    CHECK(tree.captured() == c);
    CHECK(tree.route(p::MouseMoveEvent{119, 60}));
    CHECK(tree.route(p::MouseButtonEvent{p::MouseButton::Left, false}));
    CHECK_FALSE(tree.captured().isValid());
    REQUIRE(tree.describe(c));
    CHECK(tree.describe(c)->value == 1.0F);
    const auto events = tree.takeEvents();
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().kind == ui::UiEventKind::ValueChanged);
    CHECK(events.back().id == "c");
}

TEST_CASE("UI tree virtualizes list rows and clips hit testing at the viewport") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 110);
    const auto root =
        tree.add({}, {.kind = ui::UiKind::List, .id = "list", .rowHeight = 12}).value();
    std::vector<ui::UiNodeId> rows;
    rows.reserve(100);
    for (int i = 0; i < 100; ++i) {
        rows.push_back(tree.add(root, box(std::to_string(i), 50, 12, ui::UiKind::Button)).value());
    }
    tree.layout({100, 48, 1});
    CHECK(tree.lastLayoutVisits() < 12);
    CHECK(tree.hitTest(5, 6) == rows.front());
    CHECK_FALSE(tree.hitTest(5, 50).isValid());
    CHECK_FALSE(tree.rect(rows[80]));
    CHECK(tree.setScroll(root, 80 * 12));
    tree.layout({100, 48, 1});
    CHECK(tree.lastLayoutVisits() < 12);
    CHECK(tree.hitTest(5, 6) == rows[80]);
    CHECK_FALSE(tree.rect(rows.front()));
}

TEST_CASE("UI list rows out of view follow a scale change when they return") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 110);
    const auto root = tree.add({}, {.id = "root"}).value();
    // Larger than the window at both scales, so neither the clip nor the logical rows change.
    const auto list = tree.add(root, {.kind = ui::UiKind::List,
                                      .id = "list",
                                      .style = {.absolute = ui::UiRect{0, 0, 200, 200}},
                                      .rowHeight = 12})
                          .value();
    const auto row = tree.add(list, box("0", 50, 12, ui::UiKind::Button)).value();
    for (int i = 1; i < 100; ++i) {
        REQUIRE(tree.add(list, box(std::to_string(i), 50, 12, ui::UiKind::Button)));
    }
    const auto height = [&] { return tree.rect(row).value_or(ui::UiRect{}).height; };
    tree.layout({100, 100, 1});
    CHECK(height() == 12);
    CHECK(tree.setScroll(list, 80 * 12));
    tree.layout({100, 100, 1});
    tree.layout({100, 100, 2});
    CHECK(tree.setScroll(list, 0));
    tree.layout({100, 100, 2});
    CHECK(height() == 24);
}

TEST_CASE("UI tree hands framebuffer caret state to its caller and commits CJK once") {
    ui::FontLibrary fonts;
    const std::array chain{font(fonts)};
    ui::UiTree tree(fonts, chain, 6);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto field =
        tree.add(root, overlay("field", {12, 8, 90, 35}, ui::UiKind::TextField)).value();
    tree.layout({180, 150, 1.5});
    REQUIRE(tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}));
    CHECK(tree.focused() == field);
    const auto initialResult = tree.takeTextInputState();
    REQUIRE(initialResult.has_value());
    const auto initial = initialResult.value_or(p::TextInputState{});
    CHECK(initial.enabled);
    CHECK(initial.cursorRect.x == 18);
    CHECK(initial.cursorRect.y == 12);
    CHECK(initial.cursorRect.height > 16);
    CHECK(tree.route(p::TextInputEvent{p::Preedit{"你", 3, 3}}));
    CHECK(tree.describe(field)->text.empty());
    // The preedit is laid out, and the IME rectangle follows it.
    REQUIRE(tree.textLayout(field) != nullptr);
    REQUIRE(tree.textLayout(field)->lines.front().glyphs.size() == 1);
    CHECK(tree.textLayout(field)->lines.front().glyphs.front().style.underline);
    CHECK(tree.takeTextInputState().value_or(p::TextInputState{}).cursorRect.x == 18 + 24);
    CHECK(tree.route(p::TextEvent{{'x', '\0'}}));
    CHECK(tree.route(p::TextInputEvent{p::Commit{"你"}}));
    CHECK(tree.describe(field)->text == "你");
    const auto stateResult = tree.takeTextInputState();
    REQUIRE(stateResult.has_value());
    const auto state = stateResult.value_or(p::TextInputState{});
    CHECK(state.surroundingText == "你");
    CHECK(state.caret == 3);
    CHECK(tree.route(p::TextInputEvent{p::DeleteSurrounding{3, 0}}));
    CHECK(tree.describe(field)->text.empty());
    tree.route(p::FocusEvent{false});
    const auto disabledResult = tree.takeTextInputState();
    REQUIRE(disabledResult.has_value());
    const auto disabled = disabledResult.value_or(p::TextInputState{});
    CHECK_FALSE(disabled.enabled);
}

TEST_CASE("UI text sizes to one line at any scale, and buttons center their label") {
    ui::FontLibrary fonts;
    const std::array chain{font(fonts)};
    ui::UiTree tree(fonts, chain, 8);
    const auto root =
        tree.add({}, {.id = "root", .style = {.gap = 3.3F, .direction = ui::UiDirection::Row}})
            .value();
    const std::array<const char*, 3> texts{"Start game", "\u5F00\u59CB\u6E38\u620F", "if"};
    std::vector<ui::UiNodeId> nodes;
    nodes.reserve(texts.size());
    for (const char* text : texts) {
        nodes.push_back(
            tree.add(root, {.kind = nodes.empty() ? ui::UiKind::Button : ui::UiKind::Text,
                            .id = text,
                            .style = {.padding = 5.0F},
                            .text = text})
                .value());
    }
    for (const double scale : {1.0, 1.1, 1.25, 1.5, 1.75, 2.0, 2.4}) {
        CAPTURE(scale);
        tree.layout({900, 300, scale});
        for (const auto id : nodes) {
            REQUIRE(tree.textLayout(id) != nullptr);
            CHECK(tree.textLayout(id)->lines.size() == 1);
        }
    }
}

TEST_CASE("UI boxes without a size take the size of their content") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 12);
    const auto root =
        tree.add({}, {.id = "root", .style = {.gap = 5, .crossAlign = ui::UiAlign::Start}}).value();
    const auto row =
        tree.add(root, {.id = "row",
                        .style = {.padding = 4, .gap = 10, .direction = ui::UiDirection::Row}})
            .value();
    const auto column = tree.add(row, {.id = "column", .style = {.gap = 2}}).value();
    const auto top = tree.add(column, box("top", 30, 20, ui::UiKind::Button)).value();
    REQUIRE(tree.add(column, box("bottom", 40, 6, ui::UiKind::Button)));
    REQUIRE(tree.add(row, box("knob", 50, 10, ui::UiKind::Toggle)));
    REQUIRE(tree.add(row, overlay("badge", {0, 0, 500, 500}, ui::UiKind::Box)));
    const auto below = tree.add(root, box("below", 10, 10, ui::UiKind::Button)).value();

    const p::ResizeEvent viewport{400, 300, 1.0};
    tree.layout(viewport);
    CHECK(tree.rect(row) == ui::UiRect{0, 0, 108, 36}); // 40 + 10 + 50 by 20 + 2 + 6, padded.
    CHECK(tree.rect(column) == ui::UiRect{4, 4, 40, 28});
    CHECK(tree.rect(below) == ui::UiRect{0, 41, 10, 10});

    // A change deep inside moves what follows its ancestors.
    CHECK(tree.setStyle(top, {.minHeight = 32}));
    tree.layout(viewport);
    CHECK(tree.rect(row) == ui::UiRect{0, 0, 108, 48});
    CHECK(tree.rect(below) == ui::UiRect{0, 53, 10, 10});
}

TEST_CASE("UI text fields scroll to keep the caret inside their box") {
    ui::FontLibrary fonts;
    const std::array chain{font(fonts)};
    ui::UiTree tree(fonts, chain, 4);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto field =
        tree.add(root, overlay("field", {10, 10, 60, 30}, ui::UiKind::TextField)).value();
    tree.layout({200, 200, 1});
    CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}));
    const auto caret = [&] {
        return tree.takeTextInputState().value_or(p::TextInputState{}).cursorRect;
    };
    CHECK(caret().y == 10);
    CHECK(tree.route(p::TextInputEvent{p::Commit{"one two three four five six seven"}}));
    REQUIRE(tree.textLayout(field)->lines.size() > 3);
    const auto end = caret();
    CHECK(end.y >= 10);
    CHECK(end.y + end.height <= 40);
    // A click hits the line on screen, not the one the box would show unscrolled.
    tree.route(p::MouseMoveEvent{10, 10.0 + 20});
    CHECK(tree.route(p::MouseButtonEvent{p::MouseButton::Left, true}));
    CHECK(tree.takeTextInputState().value_or(p::TextInputState{}).caret > 10);
    for (int i = 0; i < 40; ++i) {
        CHECK(tree.route(p::KeyEvent{.key = p::KeyCode::Left, .pressed = true}));
    }
    CHECK(caret().y == 10);
}

TEST_CASE("UI key repeats edit text and move sliders but press no button again") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 4);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto toggle = tree.add(root, box("toggle", 40, 12, ui::UiKind::Toggle)).value();
    const auto slider = tree.add(root, box("slider", 40, 12, ui::UiKind::Slider)).value();
    const auto field = tree.add(root, box("field", 40, 12, ui::UiKind::TextField)).value();
    tree.layout({200, 200, 1});
    const auto tab = [&] { tree.route(p::KeyEvent{.key = p::KeyCode::Tab, .pressed = true}); };
    CHECK_FALSE(tree.route(p::KeyRepeatEvent{p::KeyCode::Space}));
    tab();
    CHECK_FALSE(tree.route(p::KeyRepeatEvent{p::KeyCode::Space}));
    CHECK(tree.describe(toggle)->value == 0.0F);
    tab();
    CHECK(tree.route(p::KeyRepeatEvent{p::KeyCode::Right}));
    CHECK(tree.route(p::KeyRepeatEvent{p::KeyCode::Right}));
    CHECK(tree.describe(slider)->value == doctest::Approx(0.1F));
    tab();
    CHECK(tree.route(p::TextInputEvent{p::Commit{"abc"}}));
    CHECK(tree.route(p::KeyRepeatEvent{p::KeyCode::Backspace}));
    CHECK(tree.route(p::KeyRepeatEvent{p::KeyCode::Backspace}));
    CHECK(tree.describe(field)->text == "a");
    CHECK_FALSE(tree.route(p::KeyRepeatEvent{p::KeyCode::Enter}));
}

TEST_CASE("UI activation presses only visible nodes and walks in document order") {
    const ui::FontLibrary fonts;
    ui::UiTree tree(fonts, {}, 12);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto list =
        tree.add(root, {.kind = ui::UiKind::List, .id = "list", .height = 24, .rowHeight = 12})
            .value();
    const auto toggle = tree.add(list, box("toggle", 40, 12, ui::UiKind::Toggle)).value();
    const auto button = tree.add(list, box("button", 40, 12, ui::UiKind::Button)).value();
    for (int i = 0; i < 6; ++i) {
        REQUIRE(tree.add(list, box(std::to_string(i), 40, 12, ui::UiKind::Button)));
    }
    const auto slider = tree.add(root, box("slider", 40, 12, ui::UiKind::Slider)).value();
    const auto order = tree.nodes();
    REQUIRE(order.size() == 11);
    CHECK(order[1] == list);
    CHECK(order[2] == toggle);
    CHECK(order.back() == slider);
    CHECK(tree.parent(toggle) == list);
    CHECK_FALSE(tree.parent(root).isValid());

    CHECK_FALSE(tree.activate(toggle)); // No layout yet, so nothing shows.
    tree.layout({100, 100, 1});
    CHECK_FALSE(tree.activate({}));
    CHECK_FALSE(tree.activate(slider));
    CHECK_FALSE(tree.visible(tree.find("5")));
    CHECK_FALSE(tree.activate(tree.find("5")));
    CHECK_FALSE(tree.focused().isValid());
    CHECK(tree.takeEvents().empty());

    CHECK(tree.activate(toggle));
    CHECK(tree.describe(toggle)->value == 1.0F);
    CHECK(tree.activate(button));
    CHECK(tree.focused() == button);
    const auto events = tree.takeEvents();
    REQUIRE(events.size() == 5); // focus, change, blur, focus, activate
    CHECK(events[1].kind == ui::UiEventKind::ValueChanged);
    CHECK(events[1].id == "toggle");
    CHECK(events[4].kind == ui::UiEventKind::Activate);
    CHECK(events[4].id == "button");
}

TEST_CASE("UI reuses shaped text when moving, scrolling or keeping the measured width") {
    ui::FontLibrary fonts;
    const ui::FontId noto = font(fonts);
    const std::array fallback{noto};
    ui::UiTree tree(fonts, fallback, 16);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto scroll =
        tree.add(root, {.kind = ui::UiKind::Scroll, .id = "scroll", .width = 160, .height = 60})
            .value();
    const auto para = tree.add(scroll, {.kind = ui::UiKind::Text,
                                        .id = "para",
                                        .text = "A wrapped paragraph that fills a fixed width."})
                          .value();
    const auto panel = tree.add(root, {.id = "panel",
                                       .style = {.crossAlign = ui::UiAlign::Start,
                                                 .absolute = ui::UiRect{10, 80, 120, 40}}})
                           .value();
    const auto label =
        tree.add(panel,
                 {.kind = ui::UiKind::Text, .id = "label", .width = 100, .text = "Sliding label"})
            .value();

    // First layout: each text node is measured and arranged with a single shape.
    tree.layout({320, 200, 1.0});
    CHECK(tree.lastLayoutShapes() == 2);
    REQUIRE(tree.textLayout(para) != nullptr);
    REQUIRE(tree.textLayout(label) != nullptr);

    // Scrolling the container moves `para` without shaping again.
    CHECK(tree.setScroll(scroll, 12.0F));
    tree.layout({320, 200, 1.0});
    CHECK(tree.lastLayoutVisits() >= 2);
    CHECK(tree.lastLayoutShapes() == 0);

    // Sliding the absolute panel moves `label` without shaping again.
    CHECK(tree.setStyle(
        panel, {.crossAlign = ui::UiAlign::Start, .absolute = ui::UiRect{35, 95, 120, 40}}));
    tree.layout({320, 200, 1.0});
    CHECK(tree.lastLayoutVisits() >= 2);
    CHECK(tree.lastLayoutShapes() == 0);

    // Changing text, padding/width, scale or font fallback shapes again.
    CHECK(tree.setText(label, "Updated label"));
    tree.layout({320, 200, 1.0});
    CHECK(tree.lastLayoutShapes() == 1);

    CHECK(tree.setStyle(para, {.padding = 8.0F}));
    tree.layout({320, 200, 1.0});
    CHECK(tree.lastLayoutShapes() == 1);

    tree.layout({320, 200, 2.0});
    CHECK(tree.lastLayoutShapes() == 2);

    tree.setFallback(fallback);
    tree.layout({320, 200, 2.0});
    CHECK(tree.lastLayoutShapes() == 2);
}
