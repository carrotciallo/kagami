// SPDX-License-Identifier: Apache-2.0
// The menus of the diorama (docs/shipping.md §10), without a window: pages, settings, rebinding and
// saved games.
#include "input_track.hpp"
#include "menu.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::diorama {
namespace {

using platform::GamepadButton;
using platform::KeyCode;

template <typename T>
[[nodiscard]] T must(Result<T> result) {
    INFO((result ? std::string{} : result.error().message));
    REQUIRE(result.has_value());
    return std::move(*result);
}

std::string menuJson() {
    const auto bytes =
        must(platform::readFile(std::filesystem::path(KAGAMI_DIORAMA_SOURCE_DIR) / "menu.ui.json"));
    std::string text;
    std::ranges::transform(bytes, std::back_inserter(text),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

runtime::UiFonts cookedFonts() {
    const auto assets = must(runtime::AssetLibrary::open(KAGAMI_DIORAMA_ASSET_DIR));
    const auto* entry = assets.manifest().findByName("ui_fonts");
    REQUIRE(entry != nullptr);
    return must(runtime::UiFonts::load(assets, entry->guid));
}

struct Fixture {
    explicit Fixture(runtime::Settings settings = {}, bool offersFrameGeneration = false)
        : slots(scratch.path(), "dev.kagami.diorama"),
          menu(must(Menu::create({.document = menuJson(),
                                  .settings = std::move(settings),
                                  .slots = slots,
                                  .systemLocale = "en-US",
                                  .offersFrameGeneration = offersFrameGeneration},
                                 fonts, mapper))) {}

    /// Shows the page as it is now.
    void sync() const {
        const auto synced = menu->sync(world);
        INFO((synced ? std::string{} : synced.error().message));
        REQUIRE(synced.has_value());
        menu->ui().layout({1280, 720, 1.0});
    }
    void press(std::string_view node) const {
        sync();
        CAPTURE(node);
        const auto activated = menu->ui().activate(node);
        INFO((activated ? std::string{} : activated.error().message));
        REQUIRE(activated.has_value());
        sync();
    }
    [[nodiscard]] bool key(KeyCode key) const {
        return menu->push(
            platform::WindowEvent{1, platform::KeyEvent{.key = key, .pressed = true}});
    }
    [[nodiscard]] bool pad(GamepadButton button) const {
        return menu->push(platform::GamepadEvent{
            1, platform::GamepadButtonEvent{.id = 1, .button = button, .pressed = true}});
    }
    [[nodiscard]] const render_2d::UiNodeDesc& node(std::string_view id) const {
        const auto* desc = menu->ui().tree().describe(menu->ui().tree().find(id));
        REQUIRE(desc != nullptr);
        return *desc;
    }
    [[nodiscard]] std::string focused() const {
        const auto* desc = menu->ui().tree().describe(menu->ui().tree().focused());
        return desc == nullptr ? std::string{} : desc->id;
    }

    test::ScratchDir scratch{"diorama-menu"};
    runtime::SaveSlots slots;
    runtime::UiFonts fonts = cookedFonts();
    runtime::ActionMapper mapper{must(actionMap())};
    runtime::World world = must(runtime::World::create(runtime::Registry{}));
    std::unique_ptr<Menu> menu;
};

runtime::SaveFile saveOf(std::string level, std::string savedAt) {
    return {.about = {.level = std::move(level), .seconds = 312, .savedAt = std::move(savedAt)},
            .state = {.level = deriveGuid(Guid{}, "level"), .entities = {}, .removed = {}}};
}

} // namespace

TEST_CASE("the menu opens over the game and finds its way back") {
    Fixture f;
    CHECK_FALSE(f.menu->open());
    CHECK_FALSE(f.key(KeyCode::W)); // Of the game.
    CHECK(f.key(KeyCode::Escape));
    CHECK(f.menu->page() == MenuPage::Pause);
    CHECK(f.key(KeyCode::W));
    f.sync();
    CHECK(f.focused() == "pause.resume");
    CHECK(f.node("pause").shown);
    CHECK_FALSE(f.node("title").shown);
    f.press("pause.settings");
    CHECK(f.menu->page() == MenuPage::Settings);
    f.press("settings.controls");
    CHECK(f.menu->page() == MenuPage::Controls);
    CHECK(f.key(KeyCode::Escape));
    CHECK(f.menu->page() == MenuPage::Settings);
    CHECK(f.pad(GamepadButton::East));
    CHECK(f.menu->page() == MenuPage::Pause);
    CHECK(f.pad(GamepadButton::Start));
    CHECK_FALSE(f.menu->open());

    f.menu->show(MenuPage::Title);
    CHECK(f.key(KeyCode::Escape));
    CHECK(f.menu->page() == MenuPage::Title); // There is no game behind it.
    f.press("title.credits");
    f.press("credits.back");
    CHECK(f.menu->page() == MenuPage::Title);
    f.press("title.new");
    CHECK(std::holds_alternative<NewGame>(f.menu->takeRequest().value_or(QuitGame{})));
    CHECK_FALSE(f.menu->takeRequest().has_value());
}

TEST_CASE("every button of the menu does something, in both languages") {
    for (const std::string_view locale : {"en", "zh"}) {
        CAPTURE(locale);
        Fixture f({.locale = std::string(locale)});
        const std::uint64_t errors = loggedErrors();
        const auto document = must(runtime::parseUiDocument(menuJson()));
        CHECK(document.locales.at("en").size() == document.locales.at("zh").size());
        for (const runtime::UiDispatch& dispatch : document.dispatch) {
            for (const MenuPage page : {MenuPage::Title, MenuPage::Pause, MenuPage::Settings,
                                        MenuPage::Controls, MenuPage::Saves, MenuPage::Credits}) {
                f.menu->show(page);
                f.sync();
                if (f.menu->ui().tree().visible(f.menu->ui().tree().find(dispatch.node))) {
                    f.press(dispatch.node);
                    CHECK(f.key(KeyCode::Escape)); // Ends a capture.
                }
            }
        }
        CHECK(loggedErrors() == errors);
    }
}

TEST_CASE("frame generation has a switch where the device offers it") {
    Fixture f({}, true);
    f.menu->show(MenuPage::Settings);
    f.sync();
    CHECK(f.node("settings.frame_generation.row").shown);
    f.press("settings.frame_generation");
    CHECK(f.menu->settings().frameGeneration);
}

TEST_CASE("the settings follow the menu") {
    Fixture f({.renderScale = 1.0F});
    f.menu->show(MenuPage::Settings);
    f.press("settings.quality");
    CHECK(f.menu->settings().quality == renderer::QualityTier::Ultra);
    CHECK(f.node("settings.quality").text == "Ultra");
    f.press("settings.quality");
    CHECK(f.menu->settings().quality == renderer::QualityTier::Low);
    f.press("settings.render_scale");
    CHECK(f.menu->settings().renderScale == 0.0F);
    f.press("settings.upscaler");
    CHECK(f.menu->settings().upscaler == renderer::Upscaler::Fsr3);
    CHECK(f.node("settings.upscaler").text == "AMD FSR 3.1");
    f.press("settings.upscaler");
    CHECK(f.menu->settings().upscaler == renderer::Upscaler::Taau); // DLSS is not offered.
    f.press("settings.frame_rate");
    CHECK(f.menu->settings().frameRate == 90.0F);
    f.press("settings.fullscreen");
    CHECK_FALSE(f.menu->settings().fullscreen);
    CHECK(f.node("settings.fullscreen").value == 0.0F);
    CHECK_FALSE(f.node("settings.frame_generation.row").shown);

    // The first control has the focus of a new page.
    f.menu->show(MenuPage::Settings);
    f.sync();
    REQUIRE(f.focused() == "settings.master");
    CHECK(f.key(KeyCode::Left));
    CHECK(f.menu->settings().volumes.master == doctest::Approx(0.95F));
    f.sync();
    CHECK(f.node("settings.master.value").text == "95%");
    CHECK(f.pad(GamepadButton::DpadDown));
    CHECK(f.focused() == "settings.music");

    CHECK(f.menu->locale() == "en");
    f.press("settings.locale");
    f.press("settings.locale");
    CHECK(f.menu->settings().locale == "zh");
    CHECK(f.menu->locale() == "zh");
    CHECK(f.node("settings.back").text == "返回");
}

TEST_CASE("a rebinding is kept in the settings, and the hint names it") {
    Fixture f;
    const auto keyOf = [&](std::string_view control) {
        f.sync();
        return f.node(std::string("key.").append(control)).text;
    };
    f.menu->show(MenuPage::Controls);
    CHECK(keyOf("forward") == "W");
    CHECK(keyOf("run") == "Left Shift");
    f.press("key.jump");
    CHECK(keyOf("jump") == "...");
    CHECK(f.key(KeyCode::E));
    CHECK(keyOf("jump") == "E");
    CHECK(keyOf("use") == "-"); // It lost the key.
    CHECK(f.node("message").text.ends_with("Use"));
    f.press("key.turn_left");
    CHECK(f.key(KeyCode::Z));
    CHECK(keyOf("turn_left") == "Z");
    CHECK(keyOf("turn_right") == "R");
    CHECK(f.menu->settings().bindings.size() == 3);
    const std::string hint = controlsHint(f.menu->ui(), f.mapper);
    CAPTURE(hint);
    CHECK(hint.starts_with("WASD hint.move   Z/R hint.turn   E hint.jump"));
    CHECK_FALSE(hint.contains("hint.use"));

    f.press("key.use");
    CHECK(f.pad(GamepadButton::East)); // Cancels.
    CHECK_FALSE(f.mapper.capturing());
    CHECK(f.menu->page() == MenuPage::Controls);
    f.press("pad.jump");
    CHECK(f.pad(GamepadButton::East)); // Binds.
    f.sync();
    CHECK(f.node("pad.jump").text == "B");

    // A new start has the bindings, and the defaults come back.
    Fixture again(f.menu->settings());
    CHECK((again.mapper.map().actions()[2].bindings == f.mapper.map().actions()[2].bindings));
    again.menu->show(MenuPage::Controls);
    again.press("controls.defaults");
    CHECK(again.menu->settings().bindings.empty());
    CHECK((changedBindings(again.mapper.map(), must(actionMap())).empty()));
}

TEST_CASE("saved games go to their slots, and the last one continues") {
    Fixture f;
    f.menu->show(MenuPage::Title);
    f.sync();
    CHECK_FALSE(f.node("title.continue").shown);
    CHECK(f.focused() == "title.new");

    f.menu->show(MenuPage::Pause);
    f.press("pause.save");
    CHECK_FALSE(f.node("slot.auto").shown); // That one is the game's.
    f.press("slot.2");
    const auto request = f.menu->takeRequest().value_or(QuitGame{});
    REQUIRE(std::holds_alternative<SaveGame>(request));
    CHECK(std::get<SaveGame>(request).slot == "2");
    f.menu->save("2", saveOf("The Study", "2026-12-24T14:00:00Z"));
    f.menu->save(kAutoSlot, saveOf("The Garden", "2026-12-24T13:00:00Z"));
    f.sync();
    CHECK(f.node("slot.2").text == "Slot 2: The Study, 5 min, 2026-12-24 14:00 UTC");
    CHECK(f.node("slot.1").text == "Slot 1: empty");
    CHECK(f.node("message").text == "Saved.");

    f.menu->show(MenuPage::Title);
    f.sync();
    CHECK(f.focused() == "title.continue");
    const auto loaded = [&] {
        const auto load = f.menu->takeRequest();
        REQUIRE(load.has_value());
        REQUIRE(std::holds_alternative<LoadGame>(*load));
        return std::get<LoadGame>(*load).save.about.level;
    };
    f.press("title.continue");
    CHECK(loaded() == "The Study");
    f.press("title.load");
    f.press("slot.1");
    CHECK_FALSE(f.menu->takeRequest().has_value());
    f.press("slot.auto");
    CHECK(loaded() == "The Garden");
}

} // namespace kagami::diorama
