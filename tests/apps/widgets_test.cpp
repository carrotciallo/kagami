// SPDX-License-Identifier: Apache-2.0
// The components of the editor (RFC 0006 §5.1), driven through the gallery page.
#include "gallery_fixture.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <array>

namespace kagami::test {
namespace {

struct EditorFont {
    ui::FontLibrary fonts;
    std::array<ui::FontId, 1> chain{load()};

    ui::FontId load() {
        const auto bytes = p::readFile(KAGAMI_EDITOR_FONT);
        REQUIRE(bytes);
        return fonts.addFont(*bytes).value();
    }
};

const EditorFont& editorFont() {
    static const EditorFont font;
    return font;
}

struct Fixture : GalleryFixture {
    Fixture() : GalleryFixture(editorFont().fonts, editorFont().chain) {}
};

} // namespace

TEST_CASE("widgets: all of the gallery fits its page, and an idle one changes nothing") {
    Fixture f;
    CHECK(f.shown("gallery-lists-row"));
    CHECK_FALSE(f.frame(10.0F));
    f.viewport.scale = 2.0;
    f.viewport.width *= 2;
    f.viewport.height *= 2;
    f.frame();
    CHECK(f.shown("gallery-lists-row"));
}

TEST_CASE("widgets: check boxes, segments and tabs change on a click, but not disabled ones") {
    Fixture f;
    f.click("gallery-check-off");
    CHECK(f.checked("gallery-check-off-box"));
    f.click("gallery-check-off");
    CHECK_FALSE(f.checked("gallery-check-off-box"));
    f.click("gallery-check-dim");
    CHECK(f.checked("gallery-check-dim-box"));

    CHECK(f.node("gallery-tool-0-title").textStyle.color == w::theme::kPrimary);
    f.click("gallery-tool-2");
    CHECK(f.node("gallery-tool-0-title").textStyle.color == w::theme::kSecondary);
    CHECK(f.node("gallery-tool-2-title").textStyle.color == w::theme::kPrimary);
    f.click("gallery-tool-dim-0");
    CHECK(f.node("gallery-tool-dim-0-title").textStyle.color == w::theme::kSecondary);
    f.click("gallery-tab-1");
    CHECK(f.node("gallery-tab-1-line").paint.fill == w::theme::kAccent);
    CHECK(f.node("gallery-tab-0-line").paint.fill == 0U);
}

TEST_CASE("widgets: a select shows its options below it and takes one") {
    Fixture f;
    f.click("gallery-level");
    REQUIRE(f.shown("gallery-level-options"));
    CHECK(f.checked("gallery-level-2-icon"));
    f.press(p::KeyCode::Down); // From the one that is selected.
    f.press(p::KeyCode::Enter);
    CHECK_FALSE(f.shown("gallery-level-options"));
    CHECK(f.node("gallery-level-value").text == "Ultra 极高");
    CHECK(f.checked("gallery-level-3-icon"));
    CHECK_FALSE(f.checked("gallery-level-2-icon"));
    CHECK(f.tree.focused() == f.tree.find("gallery-level"));
    f.click("gallery-level");
    f.click("gallery-level-0");
    CHECK(f.node("gallery-level-value").text == "Low");
    f.click("gallery-level-dim");
    CHECK_FALSE(f.shown("gallery-level-dim-options"));
}

TEST_CASE("widgets: a search field shows a button that empties it") {
    Fixture f;
    CHECK_FALSE(f.shown("gallery-search-clear"));
    f.click("gallery-search");
    CHECK(f.node("gallery-search-frame").paint.border == w::theme::kAccent);
    f.type("灯");
    REQUIRE(f.shown("gallery-search-clear"));
    f.click("gallery-search-clear");
    CHECK(f.node("gallery-search").text.empty());
    CHECK_FALSE(f.shown("gallery-search-clear"));
    CHECK(f.tree.focused() == f.tree.find("gallery-search"));
}

TEST_CASE("widgets: menus of items open under a resting pointer") {
    Fixture f;
    f.click("gallery-item-2", p::MouseButton::Right);
    REQUIRE(f.shown("gallery-menu"));
    f.over("gallery-add");
    CHECK_FALSE(f.frame(0.1F));
    CHECK(f.frame(0.1F));
    REQUIRE(f.shown("gallery-add-menu"));
    f.over("gallery-light");
    f.frame(0.1F);
    f.frame(0.1F);
    REQUIRE(f.shown("gallery-light-menu"));
    CHECK(f.node("gallery-light").paint.fill == w::theme::kRaised);
    f.press(p::KeyCode::Escape); // The pointer still rests on the item.
    CHECK_FALSE(f.frame(1.0F));
    CHECK_FALSE(f.shown("gallery-light-menu"));
    f.click("gallery-light");
    CHECK(f.shown("gallery-light-menu"));

    f.over("gallery-copy"); // Another item closes both.
    f.frame(0.0F);
    CHECK(f.frame(0.2F));
    CHECK_FALSE(f.shown("gallery-add-menu"));
    CHECK_FALSE(f.shown("gallery-light-menu"));
    f.frame(); // Takes the events of the closed menus.
    CHECK(f.node("gallery-add").paint.fill == 0U);
    CHECK(f.node("gallery-light").paint.fill == 0U);
    CHECK(f.shown("gallery-menu"));
    f.click("gallery-paste"); // Disabled.
    CHECK(f.shown("gallery-menu"));
    f.click("gallery-copy");
    CHECK_FALSE(f.shown("gallery-menu"));
    CHECK(f.node("toast-0-text").text == "Chosen: gallery-copy");
}

TEST_CASE("widgets: hints come after a rest and go with a press") {
    Fixture f;
    f.over("gallery-revert");
    CHECK_FALSE(f.frame(0.0F));
    CHECK_FALSE(f.frame(0.3F));
    CHECK(f.frame(0.3F));
    REQUIRE(f.shown("hint"));
    CHECK(f.node("hint-text").text == "Revert the selection");
    CHECK(f.shown("hint-key"));
    f.tree.route(p::MouseButtonEvent{p::MouseButton::Left, true});
    CHECK(f.frame(0.0F));
    CHECK_FALSE(f.shown("hint"));
    f.button(false);
    CHECK_FALSE(f.frame(1.0F));

    f.over("gallery-find"); // Says why, though it is disabled.
    f.frame(0.0F);
    f.frame(0.6F);
    REQUIRE(f.shown("hint"));
    CHECK_FALSE(f.shown("hint-key"));
    f.over("gallery-normal");
    f.frame(0.0F);
    CHECK_FALSE(f.shown("hint"));
}

TEST_CASE("widgets: a dialog answers once, with the first button for Escape") {
    Fixture f;
    f.click("gallery-open-dialog");
    REQUIRE(f.shown("gallery-dialog"));
    CHECK(f.tree.focused() == f.tree.find("gallery-save"));
    f.click("gallery-lose");
    f.frame();
    CHECK_FALSE(f.shown("gallery-dialog"));
    CHECK(f.node("toast-0-text").text == "Answered: gallery-lose");
    f.click("gallery-open-dialog");
    f.press(p::KeyCode::Escape);
    f.frame();
    CHECK(f.node("toast-1-text").text == "Answered: gallery-keep");
    CHECK_FALSE(f.tree.find("toast-2").isValid());
}

TEST_CASE("widgets: toasts let the pointer through and go by themselves") {
    Fixture f;
    f.click("gallery-toast-good");
    REQUIRE(f.shown("toast-0"));
    f.click("gallery-toast-bad");
    CHECK(f.rect("toast-0").y < f.rect("toast-1").y);
    for (int i = 0; i < 4; ++i) {
        f.click("gallery-toast-good");
    }
    CHECK_FALSE(f.tree.find("toast-1").isValid()); // Four at once are enough.
    CHECK(f.shown("toast-5"));
    CHECK(f.frame(5.0F));
    CHECK_FALSE(f.tree.find("toast-5").isValid());
    CHECK_FALSE(f.frame(5.0F));
}

} // namespace kagami::test
