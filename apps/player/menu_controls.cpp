// SPDX-License-Identifier: Apache-2.0
// Control-rebinding and prompt-formatting helpers for Menu (split from menu.cpp to stay concise).
#include "menu.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::player {
namespace {

[[nodiscard]] std::optional<std::string_view> after(std::string_view text,
                                                    std::string_view prefix) {
    return text.starts_with(prefix) ? std::optional(text.substr(prefix.size())) : std::nullopt;
}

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
    if (std::holds_alternative<runtime::MouseMotionBinding>(binding)) {
        return "Mouse";
    }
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

} // namespace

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
                const std::string next =
                    inputName(*binding, part, runtime::GlyphSet::KeyboardMouse);
                input += (next.size() == 1 ? "" : " ") + next;
            }
        } else if (std::holds_alternative<runtime::KeyAxisBinding>(*binding)) {
            input += "/" + inputName(*binding, 1, runtime::GlyphSet::KeyboardMouse);
        }
        add(input, action.name);
    }
    add(pad ? "Start" : "Esc", "menu");
    return out;
}

std::optional<runtime::BindingPlace> Menu::placeNamed(std::string_view name) const {
    const auto resolve = [&](const ControlSlot& slot,
                             runtime::InputDevice device) -> std::optional<runtime::BindingPlace> {
        const auto action = mapper_->map().find(slot.action);
        if (!action) {
            return std::nullopt;
        }
        return runtime::BindingPlace{.action = *action, .device = device, .part = slot.part};
    };
    for (const ControlSlot& slot : controls_) {
        if (slot.keyUiId == name) {
            return resolve(slot, runtime::InputDevice::KeyboardMouse);
        }
        if (!slot.padUiId.empty() && slot.padUiId == name) {
            return resolve(slot, runtime::InputDevice::Gamepad);
        }
    }
    // Generic fallback for `<action>_up/_down/_left/_right` or `<action>_neg/_pos`.
    if (const auto rest = after(name, "key.")) {
        static constexpr std::array<std::pair<std::string_view, std::size_t>, 6> kSuffixes{
            {{"_up", 0}, {"_down", 1}, {"_left", 2}, {"_right", 3}, {"_neg", 0}, {"_pos", 1}}};
        for (const auto& [suffix, part] : kSuffixes) {
            if (!rest->ends_with(suffix)) {
                continue;
            }
            const std::string_view actionName = rest->substr(0, rest->size() - suffix.size());
            const auto action = mapper_->map().find(actionName);
            if (!action) {
                continue;
            }
            const auto kind = mapper_->map().slot(*action).kind;
            const bool fitsAxis =
                kind == runtime::ActionKind::Axis && (suffix == "_neg" || suffix == "_pos");
            const bool fitsStick =
                kind == runtime::ActionKind::Stick && suffix != "_neg" && suffix != "_pos";
            if (fitsAxis || fitsStick) {
                return runtime::BindingPlace{
                    .action = *action, .device = runtime::InputDevice::KeyboardMouse, .part = part};
            }
        }
    }
    return std::nullopt;
}

std::string Menu::bindingLabel(std::string_view place) const {
    if (place == capturing_) {
        return "...";
    }
    const auto at = placeNamed(place);
    if (!at) {
        return "-";
    }
    const auto& bindings = mapper_->map().actions()[at->action].bindings;
    const auto binding = std::ranges::find_if(bindings, [&](const runtime::Binding& candidate) {
        return deviceOf(candidate) == at->device;
    });
    return binding == bindings.end() ? "-" : inputName(*binding, at->part, mapper_->glyphSet());
}

void Menu::rebind(std::string_view place) {
    const auto at = placeNamed(place);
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

} // namespace kagami::player
