// SPDX-License-Identifier: Apache-2.0
#include "menu.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <format>
#include <span>
#include <utility>

namespace kagami::diorama {
namespace {

using platform::GamepadButton;
using platform::KeyCode;
using renderer::QualityTier;
using runtime::UiValue;

constexpr float kMinPaperWhite = 80.0F;
constexpr float kMaxPaperWhite = 500.0F;

struct PageInfo {
    MenuPage page = MenuPage::None;
    std::string_view name;
    std::string_view first; ///< The node that has the focus on a new page.
};
// Searched as spans, whose iterators are classes on every compiler.
constexpr std::array kPages{
    PageInfo{MenuPage::Title, "title", "title.new"},
    PageInfo{MenuPage::Pause, "pause", "pause.resume"},
    PageInfo{MenuPage::Settings, "settings", "settings.master"},
    PageInfo{MenuPage::Controls, "controls", "key.forward"},
    PageInfo{MenuPage::Saves, "saves", "slot.1"},
    PageInfo{MenuPage::Credits, "credits", "credits.back"},
};

/// What one row of the controls changes.
struct Control {
    std::string_view name;
    std::string_view action;
    std::size_t part = 0; ///< BindingPlace::part
};
constexpr std::array kControls{
    Control{"forward", "move", 0},   Control{"back", "move", 1},
    Control{"left", "move", 2},      Control{"right", "move", 3},
    Control{"turn_left", "turn", 0}, Control{"turn_right", "turn", 1},
    Control{"jump", "jump"},         Control{"run", "run"},
    Control{"use", "use"},           Control{"view", "view"},
};

constexpr std::array<std::string_view, 4> kQualityNames{"quality.low", "quality.medium",
                                                        "quality.high", "quality.ultra"};
constexpr std::array<std::string_view, 6> kUpscalerNames{"upscaler.taau", "upscaler.fsr3",
                                                         "upscaler.dlss", "upscaler.dlss_rr",
                                                         "upscaler.fsr4", "upscaler.xess"};
constexpr std::array kRenderScales{0.0F, 0.5F, 0.67F, 0.75F, 0.85F, 1.0F};
constexpr std::array kFrameRates{30.0F, 60.0F, 90.0F, 120.0F, 144.0F, 165.0F, 240.0F};
constexpr std::array<std::string_view, 3> kLocales{"", "en", "zh"};

/// The rest of `text` after `prefix`.
[[nodiscard]] std::optional<std::string_view> after(std::string_view text,
                                                    std::string_view prefix) {
    return text.starts_with(prefix) ? std::optional(text.substr(prefix.size())) : std::nullopt;
}

/// The first value above `now`, or the first of all.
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

/// `left_shift` as "Left Shift".
[[nodiscard]] std::string titled(std::string_view name) {
    std::string out(name);
    bool start = true;
    for (char& c : out) {
        if (start) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        start = c == '_';
        c = start ? ' ' : c;
    }
    return out;
}

/// What a player calls the part `part` of `binding`.
[[nodiscard]] std::string inputName(const runtime::Binding& binding, std::size_t part,
                                    runtime::GlyphSet glyphs) {
    if (const auto* button = std::get_if<runtime::GamepadButtonBinding>(&binding)) {
        return std::string(gamepadButtonGlyph(
            button->button,
            glyphs == runtime::GlyphSet::KeyboardMouse ? runtime::GlyphSet::Xbox : glyphs));
    }
    if (const auto* stick = std::get_if<runtime::GamepadStickBinding>(&binding)) {
        return stick->stick == runtime::GamepadStick::Left ? "Left Stick" : "Right Stick";
    }
    // `kind:name` or `kind:name,name`
    const std::string text = bindingText(binding);
    std::string_view names = std::string_view(text).substr(text.find(':') + 1);
    for (; part != 0; --part) {
        names.remove_prefix(names.find(',') + 1);
    }
    names = names.substr(0, names.find(','));
    if (names == "none") {
        return "-";
    }
    return std::holds_alternative<runtime::MouseButtonBinding>(binding)
               ? std::format("Mouse {}", titled(names))
               : titled(names);
}

/// The place that `name`, as in `key.jump` or `pad.jump`, means.
[[nodiscard]] std::optional<runtime::BindingPlace> placeNamed(const runtime::ActionMap& map,
                                                              std::string_view name) {
    const bool pad = name.starts_with("pad.");
    const auto control = std::ranges::find(
        std::span(kControls), name.substr(std::min(name.size(), std::size_t{4})), &Control::name);
    if (control == std::span(kControls).end()) {
        return std::nullopt;
    }
    const auto action = map.find(control->action);
    if (!action) {
        return std::nullopt;
    }
    return runtime::BindingPlace{.action = *action,
                                 .device = pad ? runtime::InputDevice::Gamepad
                                               : runtime::InputDevice::KeyboardMouse,
                                 .part = control->part};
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
    const auto page = std::ranges::find(std::span(kPages), name, &PageInfo::name);
    return page == std::span(kPages).end() ? std::nullopt : std::optional(page->page);
}

std::string_view uiLocale(const runtime::Settings& settings, std::string_view systemLocale) {
    const std::string_view wanted = settings.locale.empty() ? systemLocale : settings.locale;
    return wanted.starts_with("zh") ? "zh" : "en";
}

std::string controlsHint(const runtime::UiRuntime& strings, const runtime::ActionMapper& mapper) {
    const bool pad = mapper.glyphSet() != runtime::GlyphSet::KeyboardMouse;
    std::string out;
    const auto add = [&](const std::string& input, std::string_view what) {
        out += std::format("{}{} {}", out.empty() ? "" : "   ", input,
                           strings.text(std::format("hint.{}", what)));
    };
    for (const runtime::ActionDesc& action : mapper.map().actions()) {
        const auto index = mapper.map().find(action.name);
        const runtime::Binding* binding = mapper.promptBinding(index.value_or(0));
        if (binding == nullptr) {
            continue;
        }
        std::string input = inputName(*binding, 0, mapper.glyphSet());
        if (std::holds_alternative<runtime::KeyStickBinding>(*binding)) {
            for (const std::size_t part : {2U, 1U, 3U}) { // Up, left, down, right: WASD.
                const std::string next = inputName(*binding, part, {});
                input += (next.size() == 1 ? "" : " ") + next;
            }
        } else if (std::holds_alternative<runtime::KeyAxisBinding>(*binding)) {
            input += "/" + inputName(*binding, 1, {});
        }
        add(input, action.name);
    }
    add(pad ? "Start" : "Esc", "menu");
    return out;
}

Result<std::unique_ptr<Menu>> Menu::create(Desc desc, const runtime::UiFonts& fonts,
                                           runtime::ActionMapper& mapper) {
    return runtime::UiRuntime::load(desc.document, fonts, mapper.map())
        .transform([&](runtime::UiRuntime&& ui) {
            return std::unique_ptr<Menu>(new Menu(std::move(desc), std::move(ui), mapper));
        });
}

Menu::Menu(Desc desc, runtime::UiRuntime ui, runtime::ActionMapper& mapper)
    : settings_(std::move(desc.settings)), slots_(std::move(desc.slots)),
      systemLocale_(std::move(desc.systemLocale)), upscalers_(std::move(desc.upscalers)),
      offersFrameGeneration_(desc.offersFrameGeneration), ui_(std::move(ui)), mapper_(&mapper),
      defaults_(mapper.map()) {
    mapper.setMap(withOverrides(defaults_, settings_.bindings));
    ui_.setLocale(locale());
    ui_.setApp({.read = [this](std::string_view key) { return read(key); },
                .write = [this](std::string_view key, const UiValue& value) { write(key, value); },
                .call = [this](std::string_view name) { call(name); }});
}

std::string_view Menu::locale() const {
    return uiLocale(settings_, systemLocale_);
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
            // The way out for a player without a keyboard at hand.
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

Result<void> Menu::sync(const runtime::World& world) {
    if (auto synced = ui_.syncBindings(world); !synced) {
        return synced;
    }
    if (std::exchange(focusPage_, false) && open()) {
        const auto page = std::ranges::find(std::span(kPages), page_, &PageInfo::page);
        const bool resume = page_ == MenuPage::Title && newestSave() != nullptr;
        ui_.focus(resume ? "title.continue" : page->first);
    }
    return {};
}

std::optional<MenuRequest> Menu::takeRequest() {
    return std::exchange(request_, std::nullopt);
}

// --- What the document shows ---------------------------------------------------------------------

// NOLINTNEXTLINE(misc-no-recursion): `percent.` shows another value, one level deep.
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

std::string Menu::bindingLabel(std::string_view place) const {
    if (place == capturing_) {
        return "...";
    }
    const auto at = placeNamed(mapper_->map(), place);
    if (!at) {
        return "-";
    }
    const auto& bindings = mapper_->map().actions()[at->action].bindings;
    const auto binding = std::ranges::find_if(bindings, [&](const runtime::Binding& candidate) {
        return deviceOf(candidate) == at->device;
    });
    return binding == bindings.end() ? "-" : inputName(*binding, at->part, mapper_->glyphSet());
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
    std::string when = about.savedAt.substr(0, 16); // Without the seconds.
    std::ranges::replace(when, 'T', ' ');
    return std::format("{}: {}, {} {}, {} UTC", title, about.level, about.seconds / 60,
                       ui_.text("minutes"), when);
}

// --- What the player does ------------------------------------------------------------------------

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
    } else if (setting == "upscaler") {
        const auto now = std::ranges::find(upscalers_, settings_.upscaler);
        settings_.upscaler = now == upscalers_.end() || now + 1 == upscalers_.end()
                                 ? upscalers_.front()
                                 : *(now + 1);
    } else if (setting == "frame_rate") {
        settings_.frameRate = nextAbove(kFrameRates, settings_.frameRate);
    } else if (setting == "locale") {
        const auto now = std::ranges::find(std::span(kLocales), settings_.locale);
        settings_.locale = now == std::span(kLocales).end() || now + 1 == std::span(kLocales).end()
                               ? kLocales.front()
                               : *(now + 1);
        ui_.setLocale(locale());
    }
}

// --- Saved games ---------------------------------------------------------------------------------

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
        // ISO 8601 in UTC sorts by time.
        if (slot.save && (newest == nullptr || slot.save->about.savedAt > newest->about.savedAt)) {
            newest = &*slot.save;
        }
    }
    return newest;
}

// --- Bindings ------------------------------------------------------------------------------------

void Menu::rebind(std::string_view place) {
    const auto at = placeNamed(mapper_->map(), place);
    const Result<void> started =
        at ? mapper_->startCapture(*at) : makeError(ErrorCode::NotFound, "no such control");
    if (!started) {
        logError("the menu cannot change {}: {}", place, started.error().message);
        return;
    }
    capturing_ = place;
    report(place.starts_with("pad.") ? "bind.pad" : "bind.key");
}

void Menu::finishCapture() {
    const auto outcome = mapper_->takeCaptureOutcome();
    if (!outcome) {
        return;
    }
    capturing_.clear();
    message_.clear();
    if (outcome->cancelled) {
        return;
    }
    settings_.bindings = changedBindings(mapper_->map(), defaults_);
    for (const std::size_t action : outcome->takenFrom) {
        const auto& name = mapper_->map().actions()[action].name;
        message_ += std::format("{}{}", message_.empty() ? ui_.text("bind.taken") + " " : ", ",
                                ui_.text("action." + name));
    }
}

} // namespace kagami::diorama
