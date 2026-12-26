// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/ui_text_field.hpp>

#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <vector>

namespace p = kagami::platform;
namespace ui = kagami::render_2d;

namespace {

ui::FontId readFont(ui::FontLibrary& library, const char* name) {
    std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / name, std::ios::binary);
    REQUIRE(file.good());
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    return library.addFont(std::as_bytes(std::span(bytes))).value();
}

ui::TextLayout layout(std::string_view text, float pixelSize = 16.0F) {
    struct Fonts {
        ui::FontLibrary library;
        std::array<ui::FontId, 3> chain{readFont(library, "NotoSans-Regular.ttf"),
                                        readFont(library, "NotoSansHebrew-Regular.ttf"),
                                        readFont(library, "NotoSansSC-Regular.otf")};
    };
    static const Fonts fonts;
    const std::array runs{ui::TextStyleRun{.endByte = static_cast<std::uint32_t>(text.size()),
                                           .style = {.pixelSize = pixelSize}}};
    return ui::layoutParagraph(fonts.library, fonts.chain, runs, text, 500.0F, ui::TextAlign::Start)
        .value();
}

} // namespace

TEST_CASE("UI text field applies composition without mutating committed text on preedit") {
    ui::UiTextField field("你a");
    auto shaped = layout(field.text());
    CHECK(field.key(p::KeyCode::Left, shaped));
    CHECK(field.state(shaped, 0, 0).caret == 3);
    CHECK(field.apply(p::TextInputEvent{p::Preedit{"候", 0, 3}}, shaped));
    CHECK(field.preedit().utf8 == "候");
    CHECK(field.preedit().cursorEnd == 3);
    CHECK(field.apply(p::TextEvent{{'x'}}, shaped));
    CHECK(field.text() == "你a");

    // The preedit shows at the caret, and the caret stands where the input method put it.
    CHECK(field.display().text == "你候a");
    CHECK(field.display().preeditBegin == 3);
    CHECK(field.display().preeditEnd == 6);
    shaped = layout(field.display().text);
    CHECK(field.caretVisible());
    CHECK(field.caretRect(shaped, 0, 0).x == 32);
    CHECK(field.apply(p::TextInputEvent{p::Preedit{"候", -1, -1}}, shaped));
    CHECK_FALSE(field.caretVisible());
    CHECK(field.caretRect(shaped, 0, 0).x == 16);
    field.placeCaret(shaped, 0.0F, 0.0F); // Ignored while composing.
    CHECK(field.display().preeditBegin == 3);

    CHECK(field.apply(p::TextInputEvent{p::DeleteSurrounding{3, 1}}, shaped));
    CHECK(field.text().empty());
    CHECK(field.apply(p::TextInputEvent{p::Commit{"a"}}, shaped));
    CHECK(field.key(p::KeyCode::Left, layout(field.text())));
    CHECK(field.apply(p::TextInputEvent{p::Commit{"中文"}}, shaped));
    shaped = layout(field.text());
    const auto state = field.state(shaped, 0, 0);
    CHECK(state.caret == 6);
    CHECK(state.surroundingText == "中文a");
    CHECK(field.preedit().utf8.empty());
}

TEST_CASE("UI text backspace leaves no fragment of a multi-codepoint grapheme") {
    ui::UiTextField field("xe\u0301");
    const auto shaped = layout(field.text());
    CHECK(field.key(p::KeyCode::Backspace, shaped));
    CHECK(field.text() == "x");
}

TEST_CASE("UI text deletes one character at a time before its first layout") {
    ui::UiTextField field("a你好");
    CHECK(field.key(p::KeyCode::Backspace, {}));
    CHECK(field.text() == "a你");
    CHECK(field.key(p::KeyCode::Delete, {}));
    CHECK(field.text() == "a你");
    CHECK(field.key(p::KeyCode::Backspace, {}));
    CHECK(field.key(p::KeyCode::Backspace, {}));
    CHECK(field.key(p::KeyCode::Backspace, {}));
    CHECK(field.text().empty());
}

TEST_CASE("UI text follows visual caret order in a mixed direction line") {
    ui::UiTextField field("ABC אבג");
    const auto shaped = layout(field.text());
    const auto& line = shaped.lines.front();
    field.placeCaret(shaped, line.carets.front().x, line.baselineY);
    auto previous = field.state(shaped, 0, 0).cursorRect.x;
    bool movedBackwards = false;
    auto byte = field.state(shaped, 0, 0).caret;
    for (std::size_t i = 1; i < line.carets.size(); ++i) {
        CHECK(field.key(p::KeyCode::Right, shaped));
        const auto state = field.state(shaped, 0, 0);
        CHECK(state.cursorRect.x >= previous);
        movedBackwards |= state.caret < byte;
        previous = state.cursorRect.x;
        byte = state.caret;
    }
    CHECK(movedBackwards);
}

TEST_CASE("UI text input rectangle uses pixel metrics and hides password context") {
    const ui::UiTextField number("12", p::TextInputPurpose::Number);
    const auto normal = number.state(layout(number.text()), 0, 0);
    const auto scaled = number.state(layout(number.text(), 24.0F), 30.0F, 45.0F);
    CHECK(scaled.enabled);
    CHECK(scaled.purpose == p::TextInputPurpose::Number);
    CHECK(scaled.cursorRect.y == 45);
    CHECK(scaled.cursorRect.x > 30 + normal.cursorRect.x);
    CHECK(scaled.cursorRect.height > normal.cursorRect.height);
    CHECK(scaled.surroundingText == "12");

    const ui::UiTextField password("secret", p::TextInputPurpose::Password);
    const auto hidden = password.state(layout(password.display().text), 0, 0);
    CHECK(hidden.purpose == p::TextInputPurpose::Password);
    CHECK(hidden.surroundingText.empty());
    CHECK(hidden.caret == 0);
}

TEST_CASE("UI password fields show one bullet per character and edit the text behind them") {
    ui::UiTextField field("a你b", p::TextInputPurpose::Password);
    CHECK(field.display().text == "•••");
    const auto bullets = [&] { return layout(field.display().text); };
    CHECK(field.key(p::KeyCode::Left, bullets()));
    CHECK(field.key(p::KeyCode::Backspace, bullets()));
    CHECK(field.text() == "ab");
    CHECK(field.display().text == "••");
    CHECK(field.key(p::KeyCode::Delete, bullets()));
    CHECK(field.text() == "a");
    CHECK(field.apply(p::TextEvent{{'c'}}, bullets()));
    field.placeCaret(bullets(), 0.0F, 0.0F);
    CHECK(field.apply(p::TextInputEvent{p::Commit{"界"}}, bullets()));
    CHECK(field.text() == "界ac");
    CHECK(field.apply(p::TextInputEvent{p::Preedit{"xy", 2, 2}}, bullets()));
    CHECK(field.display().text == "•••••");
    CHECK(field.display().preeditBegin == 3);
    CHECK(field.display().preeditEnd == 9);
}

TEST_CASE("UI text field undoes typing, replacing and erasing in steps") {
    ui::UiTextField field("ab");
    const auto shaped = layout(field.text());
    CHECK_FALSE(field.undo());
    CHECK(field.apply(p::TextEvent{{'c'}}, shaped));
    CHECK(field.apply(p::TextInputEvent{p::Commit{"你"}}, shaped));
    CHECK(field.key(p::KeyCode::Backspace, layout(field.text())));
    CHECK(field.key(p::KeyCode::Backspace, layout(field.text())));
    CHECK(field.text() == "ab");
    CHECK(field.undo());
    CHECK(field.text() == "abc你");
    CHECK(field.undo());
    CHECK(field.text() == "ab");
    CHECK_FALSE(field.undo());
    CHECK(field.redo());
    CHECK(field.redo());
    CHECK_FALSE(field.redo());
    CHECK(field.undo());
    CHECK(field.text() == "abc你");

    // A composition over the selection is one step with its commit, and cannot be undone midway.
    field.selectAll();
    CHECK(field.apply(p::TextInputEvent{p::Preedit{"候", 0, 3}}, shaped));
    CHECK_FALSE(field.undo());
    CHECK(field.apply(p::TextInputEvent{p::Commit{"好"}}, shaped));
    CHECK(field.text() == "好");
    CHECK_FALSE(field.redo()); // A change ends it.
    CHECK(field.undo());
    CHECK(field.text() == "abc你");
    CHECK(field.selectedText() == "abc你");

    // Typing after a move of the caret is another step.
    CHECK(field.key(p::KeyCode::End, layout(field.text())));
    CHECK(field.apply(p::TextEvent{{'1'}}, shaped));
    CHECK(field.key(p::KeyCode::Home, layout(field.text())));
    CHECK(field.apply(p::TextEvent{{'2'}}, shaped));
    CHECK(field.undo());
    CHECK(field.text() == "abc你1");

    field.setText("other");
    CHECK_FALSE(field.undo());
}

TEST_CASE("UI text field pastes one line and never copies a password") {
    ui::UiTextField field("x");
    field.selectAll();
    field.paste("a\nb\tc\x01\x7F");
    CHECK(field.text() == "a b c");
    field.paste("");
    CHECK(field.undo());
    CHECK(field.selectedText() == "x");

    ui::UiTextField password("secret", p::TextInputPurpose::Password);
    password.selectAll();
    CHECK(password.selectedText().empty());
    password.paste("new");
    CHECK(password.text() == "new");
}
