// SPDX-License-Identifier: Apache-2.0
#pragma once

// Generic game menu controller (RFC 0006 §3.6, F9): title, pause, settings, controls, saves and
// credits pages of one UI document over the paused world, driven dynamically by deriveControls()
// and UiDocument::locales.

#include "config.hpp"

#include <kagami/core/error.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/save_files.hpp>
#include <kagami/runtime/settings.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/ui_values.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::player {

/// The automatic save slot written by the host.
inline constexpr std::string_view kAutoSlot = "auto";

enum class MenuPage : std::uint8_t { None, Title, Pause, Settings, Controls, Saves, Credits };
/// By its name in the document, such as "title".
[[nodiscard]] std::optional<MenuPage> menuPageNamed(std::string_view name);

struct NewGame {
    std::optional<std::string> scene; ///< Absent starts the game at its default scene.
};
struct LoadGame {
    runtime::SaveFile save;
};
struct SaveGame {
    std::string slot;
};
struct LeaveToTitle {};
struct QuitGame {};
using MenuRequest = std::variant<NewGame, LoadGame, SaveGame, LeaveToTitle, QuitGame>;

/// Best matching locale from `available` for `settings.locale` (or `systemLocale` when empty),
/// falling back to `defaultLocale`.
[[nodiscard]] std::string_view uiLocale(const runtime::Settings& settings,
                                        std::string_view systemLocale,
                                        std::span<const std::string> available,
                                        std::string_view defaultLocale);

/// The controls in one line, with the names of the inputs that the player uses. `strings` has a
/// `hint.<action>` for each.
[[nodiscard]] std::string controlsHint(const runtime::UiRuntime& strings,
                                       const runtime::ActionMapper& mapper);

class Menu {
public:
    struct Desc {
        std::string document; ///< Menu UI document JSON.
        runtime::Settings settings;
        std::optional<runtime::SaveSlots> slots; ///< Without them, nothing is saved.
        std::string systemLocale;
        /// What the settings offer, in this order.
        std::vector<renderer::Upscaler> upscalers{renderer::Upscaler::Taau,
                                                  renderer::Upscaler::Fsr3};
        bool offersFrameGeneration = false;
    };

    /// `fonts` and `mapper` outlive the menu. The mapper has the default bindings, and gets those
    /// of the settings.
    [[nodiscard]] static Result<std::unique_ptr<Menu>>
    create(Desc desc, const runtime::UiFonts& fonts, runtime::ActionMapper& mapper);

    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;
    Menu(Menu&&) = delete;
    Menu& operator=(Menu&&) = delete;
    ~Menu() = default;

    [[nodiscard]] MenuPage page() const noexcept { return page_; }
    [[nodiscard]] bool open() const noexcept { return page_ != MenuPage::None; }
    /// Title and Pause are where the way back from the others ends. None closes the menu.
    void show(MenuPage page);

    /// While the menu is open it gets every event. Closed, it takes only what opens it.
    bool push(const platform::WindowEvent& event);
    bool push(const platform::GamepadEvent& event);
    /// Before each draw: refreshes what the page shows.
    [[nodiscard]] Result<void> sync(const runtime::World& world);

    [[nodiscard]] std::optional<MenuRequest> takeRequest();
    /// Writes a saved game and shows how it went.
    void save(std::string_view slot, const runtime::SaveFile& save);
    /// A line below the page until the player does something: a key of the strings.
    void report(std::string_view message) { message_ = ui_.text(message); }

    [[nodiscard]] const runtime::Settings& settings() const noexcept { return settings_; }
    [[nodiscard]] std::string_view locale() const;
    [[nodiscard]] std::span<const std::string> availableLocales() const noexcept {
        return availableLocales_;
    }
    [[nodiscard]] std::span<const ControlSlot> controls() const noexcept { return controls_; }
    /// Of the window without fullscreen, in logical pixels.
    void setWindowSize(std::array<std::uint32_t, 2> size) { settings_.windowSize = size; }
    [[nodiscard]] runtime::UiRuntime& ui() noexcept { return ui_; }

private:
    Menu(Desc desc, runtime::UiRuntime ui, runtime::ActionMapper& mapper,
         std::vector<std::string> availableLocales, std::string defaultLocale);

    [[nodiscard]] runtime::UiValue read(std::string_view key) const;
    void write(std::string_view key, const runtime::UiValue& value);
    void call(std::string_view name);

    void back();
    void cycle(std::string_view setting);
    void openSaves(bool saving);
    void chooseSlot(std::string_view slot);
    void rebind(std::string_view place);
    void finishCapture();
    [[nodiscard]] std::optional<runtime::BindingPlace> placeNamed(std::string_view name) const;
    [[nodiscard]] std::string firstFocusId(MenuPage page) const;
    [[nodiscard]] std::string settingText(std::string_view setting) const;
    [[nodiscard]] std::string bindingLabel(std::string_view place) const;
    [[nodiscard]] std::string slotLabel(std::string_view slot) const;
    [[nodiscard]] const runtime::SaveSlot* slotNamed(std::string_view name) const;
    [[nodiscard]] const runtime::SaveFile* newestSave() const;
    void refreshSaves();

    runtime::Settings settings_;
    std::optional<runtime::SaveSlots> slots_;
    std::string systemLocale_;
    std::vector<std::string> availableLocales_;
    std::vector<std::string> localeOptions_; ///< "" (system), then availableLocales_.
    std::string defaultLocale_;
    std::vector<renderer::Upscaler> upscalers_;
    bool offersFrameGeneration_;
    runtime::UiRuntime ui_;
    runtime::ActionMapper* mapper_;
    runtime::ActionMap defaults_;
    std::vector<ControlSlot> controls_;

    MenuPage page_ = MenuPage::None;
    MenuPage home_ = MenuPage::Title; ///< Title or Pause.
    bool focusPage_ = false;
    bool saving_ = false;
    std::vector<runtime::SaveSlot> saves_;
    std::string capturing_;
    std::string message_;
    std::optional<MenuRequest> request_;
};

} // namespace kagami::player
