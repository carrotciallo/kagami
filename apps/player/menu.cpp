// SPDX-License-Identifier: Apache-2.0
#include "menu.hpp"

#include <kagami/core/log.hpp>
#include <kagami/runtime/ui_document.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <format>
#include <utility>

namespace kagami::player {
namespace {

using platform::GamepadButton;
using platform::KeyCode;
using renderer::QualityTier;
using runtime::UiValue;

constexpr float kMinPaperWhite = 80.0F;
constexpr float kMaxPaperWhite = 500.0F;

struct PageName {
    MenuPage page = MenuPage::None;
    std::string_view name;
};
constexpr std::array kPageNames{
    PageName{MenuPage::Title, "title"},       PageName{MenuPage::Pause, "pause"},
    PageName{MenuPage::Settings, "settings"}, PageName{MenuPage::Controls, "controls"},
    PageName{MenuPage::Saves, "saves"},       PageName{MenuPage::Credits, "credits"},
};

constexpr std::array<std::string_view, 4> kQualityNames{"quality.low", "quality.medium",
                                                        "quality.high", "quality.ultra"};
constexpr std::array<std::string_view, 6> kUpscalerNames{"upscaler.taau", "upscaler.fsr3",
                                                         "upscaler.dlss", "upscaler.dlss_rr",
                                                         "upscaler.fsr4", "upscaler.xess"};
constexpr std::array kRenderScales{0.0F, 0.5F, 0.67F, 0.75F, 0.85F, 1.0F};
constexpr std::array kFrameRates{30.0F, 60.0F, 90.0F, 120.0F, 144.0F, 165.0F, 240.0F};

[[nodiscard]] std::optional<std::string_view> after(std::string_view text,
                                                    std::string_view prefix) {
    return text.starts_with(prefix) ? std::optional(text.substr(prefix.size())) : std::nullopt;
}

[[nodiscard]] float nextAbove(std::span<const float> values, float now) {
    const auto next = std::ranges::upper_bound(values, now);
    return next == values.end() ? values.front() : *next;
}

[[nodiscard]] float* volumeNamed(runtime::Volumes& volumes, std::string_view name) {
    const std::array<std::pair<std::string_view, float*>, 4> all{{{"master", &volumes.master},
                                                                  {"music", &volumes.music},
                                                                  {"effects", &volumes.effects},
                                                                  {"voice", &volumes.voice}}};
    const auto found =
        std::ranges::find(std::span(all), name, &std::pair<std::string_view, float*>::first);
    return found == std::span(all).end() ? nullptr : found->second;
}

[[nodiscard]] bool* switchNamed(runtime::Settings& settings, std::string_view name) {
    if (name == "fullscreen") {
        return &settings.fullscreen;
    }
    if (name == "hdr") {
        return &settings.hdr;
    }
    if (name == "vsync") {
        return &settings.vsync;
    }
    return name == "frame_generation" ? &settings.frameGeneration : nullptr;
}

[[nodiscard]] bool pressed(const platform::WindowEvent& event, KeyCode key) {
    const auto* data = std::get_if<platform::KeyEvent>(&event.payload);
    return data != nullptr && data->pressed && data->key == key;
}
[[nodiscard]] bool pressed(const platform::GamepadEvent& event, GamepadButton button) {
    const auto* data = std::get_if<platform::GamepadButtonEvent>(&event.payload);
    return data != nullptr && data->pressed && data->button == button;
}

} // namespace

std::optional<MenuPage> menuPageNamed(std::string_view name) {
    const auto found = std::ranges::find(std::span(kPageNames), name, &PageName::name);
    return found == std::span(kPageNames).end() ? std::nullopt : std::optional(found->page);
}

std::string_view uiLocale(const runtime::Settings& settings, std::string_view systemLocale,
                          std::span<const std::string> available, std::string_view defaultLocale) {
    const std::string_view wanted = settings.locale.empty() ? systemLocale : settings.locale;
    if (!wanted.empty()) {
        for (const std::string& candidate : available) {
            if (wanted == candidate) {
                return candidate;
            }
        }
        for (const std::string& candidate : available) {
            if (wanted.starts_with(candidate) && wanted.size() > candidate.size() &&
                (wanted[candidate.size()] == '-' || wanted[candidate.size()] == '_')) {
                return candidate;
            }
        }
    }
    if (!defaultLocale.empty()) {
        return defaultLocale;
    }
    return available.empty() ? std::string_view("en") : std::string_view(available.front());
}

Result<std::unique_ptr<Menu>> Menu::create(Desc desc, const runtime::UiFonts& fonts,
                                           runtime::ActionMapper& mapper) {
    auto parsed = runtime::parseUiDocument(desc.document);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    std::vector<std::string> available;
    available.reserve(parsed->locales.size());
    for (const auto& [code, _] : parsed->locales) {
        available.push_back(code);
    }
    std::string defaultLocale = std::move(parsed->defaultLocale);
    return runtime::UiRuntime::load(desc.document, fonts, mapper.map())
        .transform([&](runtime::UiRuntime&& ui) {
            return std::unique_ptr<Menu>(new Menu(std::move(desc), std::move(ui), mapper,
                                                  std::move(available), std::move(defaultLocale)));
        });
}

Menu::Menu(Desc desc, runtime::UiRuntime ui, runtime::ActionMapper& mapper,
           std::vector<std::string> availableLocales, std::string defaultLocale)
    : settings_(std::move(desc.settings)), slots_(std::move(desc.slots)),
      systemLocale_(std::move(desc.systemLocale)), availableLocales_(std::move(availableLocales)),
      defaultLocale_(std::move(defaultLocale)), upscalers_(std::move(desc.upscalers)),
      offersFrameGeneration_(desc.offersFrameGeneration), ui_(std::move(ui)), mapper_(&mapper),
      defaults_(mapper.map()), controls_(deriveControls(mapper.map())) {
    localeOptions_.emplace_back();
    localeOptions_.insert(localeOptions_.end(), availableLocales_.begin(), availableLocales_.end());
    mapper.setMap(withOverrides(defaults_, settings_.bindings));
    ui_.setLocale(locale());
    ui_.setApp({.read = [this](std::string_view key) { return read(key); },
                .write = [this](std::string_view key, const UiValue& value) { write(key, value); },
                .call = [this](std::string_view name) { call(name); }});
}

std::string_view Menu::locale() const {
    return uiLocale(settings_, systemLocale_, availableLocales_, defaultLocale_);
}

void Menu::show(MenuPage page) {
    page_ = page;
    focusPage_ = true;
    message_.clear();
    if (page == MenuPage::Title || page == MenuPage::Pause) {
        home_ = page;
        refreshSaves();
    }
}

void Menu::back() {
    switch (page_) {
    case MenuPage::None:
    case MenuPage::Title:
        break;
    case MenuPage::Pause:
        show(MenuPage::None);
        break;
    case MenuPage::Controls:
        show(MenuPage::Settings);
        break;
    case MenuPage::Settings:
    case MenuPage::Saves:
    case MenuPage::Credits:
        show(home_);
        break;
    }
}

bool Menu::push(const platform::WindowEvent& event) {
    const bool escape = pressed(event, KeyCode::Escape);
    if (!open()) {
        if (escape) {
            show(MenuPage::Pause);
        }
        return escape;
    }
    if (escape && !mapper_->capturing()) {
        back();
        return true;
    }
    ui_.push(*mapper_, event);
    finishCapture();
    return true;
}

bool Menu::push(const platform::GamepadEvent& event) {
    const bool start = pressed(event, GamepadButton::Start);
    if (!open()) {
        if (start) {
            show(MenuPage::Pause);
        }
        return start;
    }
    if (mapper_->capturing()) {
        if (capturing_.starts_with("key.") && pressed(event, GamepadButton::East)) {
            mapper_->capture(platform::WindowEvent{
                event.timestampNs, platform::KeyEvent{.key = KeyCode::Escape, .pressed = true}});
        }
    } else if (pressed(event, GamepadButton::East) || (start && page_ == MenuPage::Pause)) {
        back();
        return true;
    }
    ui_.push(*mapper_, event);
    finishCapture();
    return true;
}

std::string Menu::firstFocusId(MenuPage page) const {
    switch (page) {
    case MenuPage::None:
        return {};
    case MenuPage::Title:
        return newestSave() != nullptr ? "title.continue" : "title.new";
    case MenuPage::Pause:
        return "pause.resume";
    case MenuPage::Settings:
        return "settings.master";
    case MenuPage::Controls:
        for (const ControlSlot& slot : controls_) {
            if (ui_.tree().describe(ui_.tree().find(slot.keyUiId)) != nullptr) {
                return slot.keyUiId;
            }
        }
        return "controls.back";
    case MenuPage::Saves:
        return "slot.1";
    case MenuPage::Credits:
        return "credits.back";
    }
    return {};
}

Result<void> Menu::sync(const runtime::World& world) {
    if (auto synced = ui_.syncBindings(world); !synced) {
        return synced;
    }
    if (std::exchange(focusPage_, false) && open()) {
        const std::string target = firstFocusId(page_);
        if (!target.empty()) {
            ui_.focus(target);
        }
    }
    return {};
}

std::optional<MenuRequest> Menu::takeRequest() {
    return std::exchange(request_, std::nullopt);
}

// NOLINTNEXTLINE(misc-no-recursion): `percent.` formats another value, one level deep.
UiValue Menu::read(std::string_view key) const {
    if (const auto page = after(key, "page.")) {
        return menuPageNamed(*page) == page_;
    }
    if (const auto percent = after(key, "percent.")) {
        const UiValue value = read(*percent);
        const auto* part = std::get_if<float>(&value);
        return std::format("{:.0f}%", part != nullptr ? *part * 100.0F : 0.0F);
    }
    if (const auto setting = after(key, "text.")) {
        return settingText(*setting);
    }
    if (const auto slot = after(key, "slot.")) {
        return slotLabel(*slot);
    }
    if (key.starts_with("key.") || key.starts_with("pad.")) {
        return bindingLabel(key);
    }
    if (key == "paper_white") {
        return (settings_.paperWhiteNits - kMinPaperWhite) / (kMaxPaperWhite - kMinPaperWhite);
    }
    if (key == "can.continue") {
        return newestSave() != nullptr;
    }
    if (key == "can.generate_frames") {
        return offersFrameGeneration_;
    }
    if (key == "can.save") {
        return slots_.has_value();
    }
    if (key == "loading") {
        return !saving_;
    }
    if (key == "saves.title") {
        return ui_.text(saving_ ? "save" : "load");
    }
    if (key == "message") {
        return message_;
    }
    if (key == "has.message") {
        return !message_.empty();
    }
    runtime::Settings copy = settings_;
    if (const float* volume = volumeNamed(copy.volumes, key)) {
        return *volume;
    }
    if (const bool* on = switchNamed(copy, key)) {
        return *on;
    }
    return {};
}

std::string Menu::settingText(std::string_view setting) const {
    if (setting == "quality") {
        return ui_.text(kQualityNames.at(static_cast<std::size_t>(settings_.quality)));
    }
    if (setting == "render_scale") {
        return settings_.renderScale == 0.0F
                   ? ui_.text("render_scale.auto")
                   : std::format("{:.0f}%", settings_.renderScale * 100.0F);
    }
    if (setting == "upscaler") {
        return ui_.text(kUpscalerNames.at(static_cast<std::size_t>(settings_.upscaler)));
    }
    if (setting == "frame_rate") {
        return std::format("{:.0f}", settings_.frameRate);
    }
    if (setting == "locale") {
        return ui_.text(settings_.locale.empty() ? "locale.system" : "locale.name");
    }
    return std::format("{:.0f} nit", settings_.paperWhiteNits);
}

std::string Menu::slotLabel(std::string_view slot) const {
    const std::string name = ui_.text(slot == kAutoSlot ? "slot.auto" : "slot.numbered");
    const std::string title = slot == kAutoSlot ? name : std::format("{} {}", name, slot);
    const runtime::SaveSlot* saved = slotNamed(slot);
    if (saved == nullptr) {
        return std::format("{}: {}", title, ui_.text("slot.empty"));
    }
    if (!saved->save) {
        return std::format("{}: {}", title, ui_.text("slot.damaged"));
    }
    const runtime::SaveAbout& about = saved->save->about;
    std::string when = about.savedAt.substr(0, 16);
    std::ranges::replace(when, 'T', ' ');
    return std::format("{}: {}, {} {}, {} UTC", title, about.level, about.seconds / 60,
                       ui_.text("minutes"), when);
}

void Menu::write(std::string_view key, const UiValue& value) {
    if (const auto* number = std::get_if<float>(&value)) {
        if (float* volume = volumeNamed(settings_.volumes, key)) {
            *volume = *number;
        } else if (key == "paper_white") {
            settings_.paperWhiteNits =
                std::round(std::lerp(kMinPaperWhite, kMaxPaperWhite, *number));
        }
    } else if (const auto* flag = std::get_if<bool>(&value)) {
        if (bool* on = switchNamed(settings_, key)) {
            *on = *flag;
        }
    }
}

void Menu::call(std::string_view name) {
    message_.clear();
    if (const auto setting = after(name, "next.")) {
        cycle(*setting);
    } else if (const auto slot = after(name, "slot.")) {
        chooseSlot(*slot);
    } else if (name.starts_with("key.") || name.starts_with("pad.")) {
        rebind(name);
    } else if (name == "defaults") {
        mapper_->setMap(defaults_);
        settings_.bindings.clear();
    } else if (name == "continue") {
        if (const runtime::SaveFile* save = newestSave()) {
            request_ = LoadGame{*save};
        }
    } else if (name == "new") {
        request_ = NewGame{};
    } else if (const auto scene = after(name, "new.")) {
        request_ = NewGame{std::string(*scene)};
    } else if (name == "leave") {
        request_ = LeaveToTitle{};
    } else if (name == "quit") {
        request_ = QuitGame{};
    } else if (name == "back" || name == "resume") {
        back();
    } else if (name == "load" || name == "save") {
        openSaves(name == "save");
    } else if (const auto page = menuPageNamed(name)) {
        show(*page);
    } else {
        logError("the menu has no \"{}\"", name);
    }
}

void Menu::cycle(std::string_view setting) {
    if (setting == "quality") {
        const auto next = (static_cast<std::size_t>(settings_.quality) + 1) % kQualityNames.size();
        settings_.quality = static_cast<QualityTier>(next);
    } else if (setting == "render_scale") {
        settings_.renderScale = nextAbove(kRenderScales, settings_.renderScale);
    } else if (setting == "upscaler" && !upscalers_.empty()) {
        const auto now = std::ranges::find(upscalers_, settings_.upscaler);
        settings_.upscaler = now == upscalers_.end() || now + 1 == upscalers_.end()
                                 ? upscalers_.front()
                                 : *(now + 1);
    } else if (setting == "frame_rate") {
        settings_.frameRate = nextAbove(kFrameRates, settings_.frameRate);
    } else if (setting == "locale" && !localeOptions_.empty()) {
        const auto now = std::ranges::find(localeOptions_, settings_.locale);
        settings_.locale = now == localeOptions_.end() || now + 1 == localeOptions_.end()
                               ? localeOptions_.front()
                               : *(now + 1);
        ui_.setLocale(locale());
    }
}

void Menu::openSaves(bool saving) {
    refreshSaves();
    show(MenuPage::Saves);
    saving_ = saving;
}

void Menu::chooseSlot(std::string_view slot) {
    if (saving_) {
        request_ = SaveGame{std::string(slot)};
        return;
    }
    const runtime::SaveSlot* saved = slotNamed(slot);
    if (saved != nullptr && saved->save) {
        request_ = LoadGame{*saved->save};
    } else {
        report(saved == nullptr ? "slot.empty" : "slot.damaged");
    }
}

void Menu::save(std::string_view slot, const runtime::SaveFile& save) {
    if (!slots_) {
        return;
    }
    if (const auto written = slots_->write(slot, save); !written) {
        logError("save: {}", written.error().message);
        report("save.failed");
        return;
    }
    refreshSaves();
    report("save.done");
}

void Menu::refreshSaves() {
    saves_ = slots_ ? slots_->list() : std::vector<runtime::SaveSlot>{};
}

const runtime::SaveSlot* Menu::slotNamed(std::string_view name) const {
    const auto found = std::ranges::find(saves_, name, &runtime::SaveSlot::name);
    return found == saves_.end() ? nullptr : &*found;
}

const runtime::SaveFile* Menu::newestSave() const {
    const runtime::SaveFile* newest = nullptr;
    for (const runtime::SaveSlot& slot : saves_) {
        if (slot.save && (newest == nullptr || slot.save->about.savedAt > newest->about.savedAt)) {
            newest = &*slot.save;
        }
    }
    return newest;
}

} // namespace kagami::player
