// SPDX-License-Identifier: Apache-2.0
// Drawing of the retained UI tree (docs/ui.md §6.5): node looks, input states, clipping and text
// fields on menu-only SDR frames, where an opaque sRGB color reads back as its own code values.

#include "text_fixture.hpp"

#include <kagami/render_2d/ui.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

namespace kagami::test {
namespace {

using namespace render_2d; // NOLINT(google-build-using-namespace): this file tests that module.

constexpr platform::Extent kExtent{.width = 200, .height = 120};

struct UiFixture {
    TextFixture t;
    UiTree tree{t.fonts, t.chain, 64};
    UiNodeId root = value(tree.add({}, {.id = "root"}), "root");

    UiNodeId add(UiKind kind, std::string id, UiRect rect, UiNodeDesc desc = {}) {
        desc.kind = kind;
        desc.id = std::move(id);
        desc.style.absolute = rect;
        return value(tree.add(root, std::move(desc)), "UiTree::add");
    }
    [[nodiscard]] renderer::FrameReadback render(double scale = 1.0) {
        tree.layout({kExtent.width, kExtent.height, scale});
        for (int i = 0; i < 2; ++i) { // The second pass has the glyphs the first one asked for.
            t.batcher->clear();
            tree.draw(*t.batcher);
            t.atlas->waitForGlyphs();
        }
        return t.renderOverlay(kExtent, rhi::DisplayEncoding::Sdr);
    }
    void move(double x, double y) { tree.route(platform::MouseMoveEvent{x, y}); }
    void press(bool down) {
        tree.route(platform::MouseButtonEvent{platform::MouseButton::Left, down});
    }
    void key(platform::KeyCode code) {
        tree.route(platform::KeyEvent{.key = code, .pressed = true});
    }
};

using Rgb8 = std::array<int, 3>;

[[nodiscard]] Rgb8 rgb(std::uint32_t color) {
    return {static_cast<int>(color >> 24U), static_cast<int>((color >> 16U) & 0xFFU),
            static_cast<int>((color >> 8U) & 0xFFU)};
}

[[nodiscard]] bool near(const Rgb8& a, const Rgb8& b) {
    return std::abs(a[0] - b[0]) <= 1 && std::abs(a[1] - b[1]) <= 1 && std::abs(a[2] - b[2]) <= 1;
}

/// Pixels of `rect` that are not `color`.
[[nodiscard]] std::uint32_t countOther(const renderer::FrameReadback& r, const UiRect& rect,
                                       std::uint32_t color) {
    std::uint32_t count = 0;
    for (auto y = static_cast<std::uint32_t>(rect.y); static_cast<float>(y) < rect.y + rect.height;
         ++y) {
        for (auto x = static_cast<std::uint32_t>(rect.x);
             static_cast<float>(x) < rect.x + rect.width; ++x) {
            count += near(displayCode(r, x, y), rgb(color)) ? 0U : 1U;
        }
    }
    return count;
}

constexpr std::uint32_t kRed = 0xC02010FFU;
constexpr std::uint32_t kGreen = 0x10A040FFU;
constexpr std::uint32_t kBlue = 0x2040E0FFU;
constexpr std::uint32_t kBlack = 0x000000FFU;

} // namespace

TEST_CASE("UI tree: fill, border and siblings paint in hit-test order at any scale") {
    UiFixture ui;
    ui.add(UiKind::Box, "under", {10, 10, 40, 30},
           {.paint = {.fill = kRed, .border = kGreen, .borderWidth = 2.0F}});
    ui.add(UiKind::Box, "over", {30, 20, 40, 30}, {.paint = {.fill = kBlue}});
    for (const double scale : {1.0, 1.5}) {
        CAPTURE(scale);
        const auto frame = ui.render(scale);
        const auto at = [&](double x, double y) {
            return displayCode(frame, static_cast<std::uint32_t>(x * scale),
                               static_cast<std::uint32_t>(y * scale));
        };
        CHECK(near(at(5, 5), rgb(kBlack)));
        CHECK(near(at(11, 25), rgb(kGreen)));
        CHECK(near(at(20, 25), rgb(kRed)));
        CHECK(near(at(40, 30), rgb(kBlue)));
        CHECK(near(at(60, 45), rgb(kBlue)));
        CHECK(ui.tree.hitTest(static_cast<float>(40 * scale), static_cast<float>(30 * scale)) ==
              ui.tree.find("over"));
        CHECK(countOther(frame, {0, 0, static_cast<float>(10 * scale), 120}, kBlack) == 0);
    }
}

TEST_CASE("UI tree: buttons, toggles and sliders show their state") {
    UiFixture ui;
    ui.add(UiKind::Button, "button", {10, 10, 60, 24}, {.paint = {.fill = 0x808080FF}});
    const auto toggle = ui.add(UiKind::Toggle, "toggle", {10, 50, 36, 20},
                               {.paint = {.fill = kRed, .accent = kGreen}});
    const auto slider = ui.add(UiKind::Slider, "slider", {100, 50, 80, 20},
                               {.paint = {.fill = kRed, .accent = kGreen}, .value = 0.5F});
    const auto button = [&] { return displayCode(ui.render(), 40, 22)[0]; };
    CHECK(button() == 0x80);
    ui.move(40, 22);
    CHECK(button() > 0x80);
    ui.press(true);
    CHECK(button() < 0x80);
    ui.move(150, 100); // Dragged off: releasing here does not activate it.
    CHECK(button() == 0x80);
    // The press gave it the focus: a ring outside the box, which leaves with the focus.
    const Rgb8 ring{0x4C, 0x9B, 0xFF};
    CHECK(near(displayCode(ui.render(), 40, 8), ring));
    ui.press(false);
    ui.press(true);
    ui.press(false);
    CHECK(near(displayCode(ui.render(), 40, 8), rgb(kBlack)));

    // Off: the knob is left of the track color; on: right of the accent.
    CHECK(near(displayCode(ui.render(), 34, 60), rgb(kRed)));
    CHECK(ui.tree.setValue(toggle, 1.0F));
    CHECK(near(displayCode(ui.render(), 22, 60), rgb(kGreen)));
    CHECK(displayCode(ui.render(), 36, 60)[0] > 200);

    const auto half = ui.render();
    CHECK(near(displayCode(half, 110, 60), rgb(kGreen)));
    CHECK(displayCode(half, 140, 60)[0] > 200);
    CHECK(near(displayCode(half, 170, 60), rgb(kRed)));
    CHECK(ui.tree.setValue(slider, 1.0F));
    CHECK(near(displayCode(ui.render(), 150, 60), rgb(kGreen)));
}

TEST_CASE("UI tree: hover fades in, icons take the text color, a field shows its focus") {
    UiFixture ui;
    ui.add(UiKind::Button, "button", {10, 10, 60, 24},
           {.paint = {.fill = kBlack, .radius = 0.0F, .hover = 0xFFFFFFFFU}, .transition = 0.1F});
    static constexpr std::array kBar{
        UiIconPart{.shape = UiIconPart::Shape::Fill, .rect = {4, 4, 8, 8}}};
    ui.add(UiKind::Box, "icon", {100, 10, 16, 16}, {.textStyle = {kGreen}, .icon = kBar});
    ui.add(UiKind::TextField, "field", {10, 60, 100, 30}, {.paint = {.accent = kRed}});
    ui.tree.setPointerFocusRing(false);
    const auto button = [&] { return displayCode(ui.render(), 40, 22)[0]; };
    CHECK(button() == 0);
    ui.move(40, 22);
    (void)ui.render();
    CHECK(ui.tree.advance(0.03F));
    const int part = button();
    CHECK(part > 0);
    CHECK(part < 255);
    CHECK(ui.tree.advance(0.1F));
    CHECK(button() == 255);

    const auto frame = ui.render();
    CHECK(near(displayCode(frame, 108, 18), rgb(kGreen)));
    CHECK(near(displayCode(frame, 102, 12), rgb(kBlack)));

    ui.move(60, 75);
    ui.press(true);
    ui.press(false);
    CHECK(near(displayCode(ui.render(), 60, 60), rgb(kRed)));   // The border.
    CHECK(near(displayCode(ui.render(), 60, 58), rgb(kBlack))); // No ring around it.
    ui.key(platform::KeyCode::Tab);
    ui.key(platform::KeyCode::Tab);
    CHECK(near(displayCode(ui.render(), 60, 58), rgb(kRed)));
}

TEST_CASE("UI tree: lists clip their rows and an unknown image is magenta") {
    UiFixture ui;
    const auto list = ui.add(UiKind::List, "list", {20, 20, 60, 50}, {.rowHeight = 20.0F});
    for (int i = 0; i < 40; ++i) {
        (void)value(ui.tree.add(list, {.id = std::to_string(i),
                                       .paint = {.fill = i % 2 == 0 ? kRed : kGreen}}),
                    "row");
    }
    ui.add(UiKind::Image, "missing", {120, 20, 20, 20}, {.image = "nothing"});
    ui.tree.layout({kExtent.width, kExtent.height, 1.0});
    CHECK(ui.tree.setScroll(list, 10.0F));
    const auto frame = ui.render();
    CHECK(near(displayCode(frame, 50, 25), rgb(kRed)));   // Half of row 0.
    CHECK(near(displayCode(frame, 50, 40), rgb(kGreen))); // Row 1.
    CHECK(near(displayCode(frame, 50, 69), rgb(kRed)));   // Row 2, cut at the box.
    CHECK(countOther(frame, {20, 0, 60, 20}, kBlack) == 0);
    CHECK(countOther(frame, {20, 70, 60, 50}, kBlack) == 0);
    CHECK(near(displayCode(frame, 130, 30), Rgb8{255, 0, 255}));
}

TEST_CASE("UI tree: text fields show the preedit and caret, stay in their box, hide passwords") {
    UiFixture ui;
    constexpr std::uint32_t kFill = 0x202020FFU;
    const UiPaint paint{.fill = kFill, .radius = 0.0F, .borderWidth = 0.0F};
    const auto field = ui.add(UiKind::TextField, "field", {20, 40, 100, 28},
                              {.style = {.padding = 3.0F}, .paint = paint});
    const UiRect inner{23, 43, 94, 22};
    CHECK(countOther(ui.render(), inner, kFill) == 0);
    ui.key(platform::KeyCode::Tab);
    const auto focused = ui.render();
    CHECK(countOther(focused, inner, kFill) == countOther(focused, {23, 43, 1, 22}, kFill));
    CHECK(displayCode(focused, 23, 54)[1] == 255); // The caret.

    // Composing: the text and its underline show, but nothing is committed.
    ui.tree.route(platform::TextInputEvent{platform::Preedit{"nihao", 5, 5}});
    const auto composing = ui.render();
    CHECK(ui.tree.describe(field)->text.empty());
    const auto width = static_cast<std::uint32_t>(ui.tree.textLayout(field)->lines[0].width);
    std::uint32_t underlined = 0;
    for (std::uint32_t y = 43; y < 65; ++y) {
        std::uint32_t row = 0;
        for (std::uint32_t x = 23; x < 23 + width; ++x) {
            row += displayCode(composing, x, y)[1] > 250 ? 1U : 0U;
        }
        underlined += row >= width - 1 ? 1U : 0U;
    }
    CHECK(underlined == 1);

    // Text longer than the box scrolls inside it.
    ui.tree.route(platform::TextInputEvent{
        platform::Commit{"many words that cannot fit in one line of this small field"}});
    REQUIRE(ui.tree.textLayout(field)->lines.size() > 3);
    const auto full = ui.render();
    CHECK(countOther(full, inner, kFill) > 100);
    CHECK(countOther(full, {0, 71, 200, 49}, kBlack) == 0);
    CHECK(countOther(full, {0, 0, 200, 36}, kBlack) == 0);

    // Two passwords of one length look the same.
    CHECK(ui.tree.remove(field));
    const auto secret =
        ui.add(UiKind::TextField, "secret", {20, 40, 100, 28},
               {.text = "WiM1", .paint = paint, .purpose = platform::TextInputPurpose::Password});
    const auto first = ui.render();
    CHECK(countOther(first, inner, kFill) > 20);
    CHECK(ui.tree.setText(secret, "l.;'"));
    CHECK(ui.render().display == first.display);
}

} // namespace kagami::test
