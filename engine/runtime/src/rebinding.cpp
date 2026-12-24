// SPDX-License-Identifier: Apache-2.0
// Bindings as text, and bindings that a player changes (docs/shipping.md §3).
#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/actions.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <memory>
#include <ranges>
#include <system_error>
#include <utility>

namespace kagami::runtime {
namespace {

using platform::GamepadAxis;
using platform::GamepadButton;
using platform::KeyCode;
using platform::MouseButton;

template <typename Enum, std::size_t N>
struct Names {
    std::array<std::string_view, N> names;

    /// Every value has a name of its own: a new enumerator does not compile without one.
    [[nodiscard]] consteval bool complete() const {
        for (std::size_t i = 0; i < N; ++i) {
            if (names.at(i).empty() || std::ranges::count(names, names.at(i)) != 1) {
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] std::string_view of(Enum value) const {
        return names.at(static_cast<std::size_t>(value));
    }
    [[nodiscard]] std::optional<Enum> find(std::string_view name) const {
        const auto it = std::ranges::find(names, name);
        return it != names.end() ? std::optional(static_cast<Enum>(it - names.begin()))
                                 : std::nullopt;
    }
};

constexpr Names<KeyCode, static_cast<std::size_t>(KeyCode::Count)> kKeys{{"none",
                                                                          "a",
                                                                          "b",
                                                                          "c",
                                                                          "d",
                                                                          "e",
                                                                          "f",
                                                                          "g",
                                                                          "h",
                                                                          "i",
                                                                          "j",
                                                                          "k",
                                                                          "l",
                                                                          "m",
                                                                          "n",
                                                                          "o",
                                                                          "p",
                                                                          "q",
                                                                          "r",
                                                                          "s",
                                                                          "t",
                                                                          "u",
                                                                          "v",
                                                                          "w",
                                                                          "x",
                                                                          "y",
                                                                          "z",
                                                                          "0",
                                                                          "1",
                                                                          "2",
                                                                          "3",
                                                                          "4",
                                                                          "5",
                                                                          "6",
                                                                          "7",
                                                                          "8",
                                                                          "9",
                                                                          "escape",
                                                                          "enter",
                                                                          "tab",
                                                                          "space",
                                                                          "backspace",
                                                                          "insert",
                                                                          "delete",
                                                                          "home",
                                                                          "end",
                                                                          "page_up",
                                                                          "page_down",
                                                                          "left",
                                                                          "right",
                                                                          "up",
                                                                          "down",
                                                                          "minus",
                                                                          "equal",
                                                                          "left_bracket",
                                                                          "right_bracket",
                                                                          "backslash",
                                                                          "semicolon",
                                                                          "apostrophe",
                                                                          "grave",
                                                                          "comma",
                                                                          "period",
                                                                          "slash",
                                                                          "caps_lock",
                                                                          "left_shift",
                                                                          "right_shift",
                                                                          "left_control",
                                                                          "right_control",
                                                                          "left_alt",
                                                                          "right_alt",
                                                                          "left_super",
                                                                          "right_super",
                                                                          "f1",
                                                                          "f2",
                                                                          "f3",
                                                                          "f4",
                                                                          "f5",
                                                                          "f6",
                                                                          "f7",
                                                                          "f8",
                                                                          "f9",
                                                                          "f10",
                                                                          "f11",
                                                                          "f12"}};
constexpr Names<MouseButton, static_cast<std::size_t>(MouseButton::Other) + 1> kMouseButtons{
    {"left", "right", "middle", "back", "forward", "other"}};
constexpr Names<GamepadButton, static_cast<std::size_t>(GamepadButton::Count)> kPadButtons{
    {"south",          "east",          "west",         "north",         "back",
     "guide",          "start",         "left_stick",   "right_stick",   "left_shoulder",
     "right_shoulder", "dpad_up",       "dpad_down",    "dpad_left",     "dpad_right",
     "misc1",          "right_paddle1", "left_paddle1", "right_paddle2", "left_paddle2",
     "touchpad"}};
constexpr Names<GamepadAxis, static_cast<std::size_t>(GamepadAxis::Count)> kPadAxes{
    {"left_x", "left_y", "right_x", "right_y", "left_trigger", "right_trigger"}};
constexpr Names<GamepadStick, 2> kSticks{{"left", "right"}};
static_assert(kKeys.complete() && kMouseButtons.complete() && kPadButtons.complete() &&
              kPadAxes.complete() && kSticks.complete());

std::string text(const KeyBinding& b) {
    return std::format("key:{}", kKeys.of(b.key));
}
std::string text(const MouseButtonBinding& b) {
    return std::format("mouse:{}", kMouseButtons.of(b.button));
}
std::string text(const GamepadButtonBinding& b) {
    return std::format("pad:{}", kPadButtons.of(b.button));
}
std::string text(const GamepadAxisBinding& b) {
    return std::format("pad_axis:{}", kPadAxes.of(b.axis));
}
std::string text(const KeyAxisBinding& b) {
    return std::format("key_axis:{},{}", kKeys.of(b.negative), kKeys.of(b.positive));
}
std::string text(const GamepadStickBinding& b) {
    return std::format("pad_stick:{}", kSticks.of(b.stick));
}
std::string text(const KeyStickBinding& b) {
    return std::format("keys:{},{},{},{}", kKeys.of(b.up), kKeys.of(b.down), kKeys.of(b.left),
                       kKeys.of(b.right));
}
std::string text(const MouseMotionBinding& b) {
    return std::format("mouse_motion:{}", b.scale);
}

/// `names` as N keys, separated by commas.
template <std::size_t N>
std::optional<std::array<KeyCode, N>> keysOf(std::string_view names) {
    std::array<KeyCode, N> out{};
    std::size_t count = 0;
    for (const auto part : std::views::split(names, ',')) {
        const auto key = kKeys.find(std::string_view(part));
        if (count == N || !key) {
            return std::nullopt;
        }
        out.at(count++) = *key;
    }
    return count == N ? std::optional(out) : std::nullopt;
}

std::optional<Binding> bindingOf(std::string_view kind, std::string_view value) {
    const auto as = [](auto found, auto make) -> std::optional<Binding> {
        return found ? std::optional<Binding>(make(*found)) : std::nullopt;
    };
    if (kind == "key") {
        return as(kKeys.find(value), [](KeyCode key) { return KeyBinding{key}; });
    }
    if (kind == "mouse") {
        return as(kMouseButtons.find(value), [](MouseButton b) { return MouseButtonBinding{b}; });
    }
    if (kind == "pad") {
        return as(kPadButtons.find(value), [](GamepadButton b) { return GamepadButtonBinding{b}; });
    }
    if (kind == "pad_axis") {
        return as(kPadAxes.find(value), [](GamepadAxis axis) { return GamepadAxisBinding{axis}; });
    }
    if (kind == "pad_stick") {
        return as(kSticks.find(value), [](GamepadStick s) { return GamepadStickBinding{s}; });
    }
    if (kind == "key_axis") {
        return as(keysOf<2>(value),
                  [](const auto& keys) { return KeyAxisBinding{keys[0], keys[1]}; });
    }
    if (kind == "keys") {
        return as(keysOf<4>(value), [](const auto& keys) {
            return KeyStickBinding{keys[0], keys[1], keys[2], keys[3]};
        });
    }
    MouseMotionBinding motion;
    const char* end = std::to_address(value.end());
    const auto [stop, error] = std::from_chars(std::to_address(value.begin()), end, motion.scale);
    return kind == "mouse_motion" && error == std::errc{} && stop == end
               ? std::optional<Binding>(motion)
               : std::nullopt;
}

/// The keys of a binding that has several, by their place; empty for the others.
std::vector<KeyCode*> partsOf(Binding& binding) {
    if (auto* axis = std::get_if<KeyAxisBinding>(&binding)) {
        return {&axis->negative, &axis->positive};
    }
    if (auto* stick = std::get_if<KeyStickBinding>(&binding)) {
        return {&stick->up, &stick->down, &stick->left, &stick->right};
    }
    return {};
}

/// Takes `key` away from the parts of a binding, which become none.
bool takeKey(Binding& binding, KeyCode key) {
    bool taken = false;
    for (KeyCode* part : partsOf(binding)) {
        if (*part == key) {
            *part = KeyCode::Unknown;
            taken = true;
        }
    }
    return taken;
}

/// Takes `input` away from `bindings`. A whole binding goes.
bool take(std::vector<Binding>& bindings, const Binding& input) {
    bool taken = std::erase(bindings, input) != 0;
    if (const auto* key = std::get_if<KeyBinding>(&input)) {
        for (Binding& binding : bindings) {
            taken = takeKey(binding, key->key) || taken;
        }
    }
    return taken;
}

} // namespace

std::string bindingText(const Binding& binding) {
    return std::visit([](const auto& b) { return text(b); }, binding);
}

Result<Binding> parseBinding(std::string_view text) {
    const std::size_t colon = text.find(':');
    if (colon != std::string_view::npos) {
        if (auto binding = bindingOf(text.substr(0, colon), text.substr(colon + 1))) {
            return *binding;
        }
    }
    return makeError(ErrorCode::InvalidArgument, std::format("no input is named '{}'", text));
}

Result<ActionMap> ActionMap::with(std::string_view action, std::vector<Binding> bindings) const {
    const auto index = find(action);
    if (!index) {
        return makeError(ErrorCode::NotFound, std::format("no action is named '{}'", action));
    }
    std::vector<ActionDesc> actions = actions_;
    actions[*index].bindings = std::move(bindings);
    return create(std::move(actions)); // Slots follow from the order and the kinds.
}

BindingOverrides changedBindings(const ActionMap& map, const ActionMap& defaults) {
    KAGAMI_ASSERT(map.actions().size() == defaults.actions().size(), "maps of the same actions");
    BindingOverrides out;
    for (const auto& [now, before] : std::views::zip(map.actions(), defaults.actions())) {
        if (now.bindings != before.bindings) {
            out.emplace(now.name, now.bindings);
        }
    }
    return out;
}

ActionMap withOverrides(ActionMap defaults, const BindingOverrides& overrides) {
    for (const auto& [action, bindings] : overrides) {
        if (auto changed = defaults.with(action, bindings)) {
            defaults = std::move(*changed);
        } else {
            logWarn("settings: {}", changed.error().message);
        }
    }
    return defaults;
}

// --- Capture -----------------------------------------------------------------------------------

void ActionMapper::setMap(ActionMap map) {
    KAGAMI_ASSERT(
        std::ranges::equal(map.actions(), map_.actions(), {}, &ActionDesc::name, &ActionDesc::name),
        "the actions stay when their bindings change");
    map_ = std::move(map);
    // An input that is down while it changes its action was not pressed for the new one.
    const std::uint64_t now = heldMask();
    released_ |= held_ & ~now;
    held_ = now;
}

Result<void> ActionMapper::startCapture(const BindingPlace& place) {
    if (place.action >= map_.actions().size()) {
        return makeError(ErrorCode::InvalidArgument, "no such action");
    }
    const ActionDesc& action = map_.actions()[place.action];
    std::size_t parts = 1;
    switch (action.kind) {
    case ActionKind::Button:
        break;
    case ActionKind::Axis:
        parts = 2;
        break;
    case ActionKind::Stick:
        parts = 4;
        break;
    }
    if (place.part >= parts ||
        (place.device == InputDevice::Gamepad && action.kind != ActionKind::Button)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("'{}' has no such binding to change", action.name));
    }
    capture_ = place;
    captureOutcome_.reset();
    return {};
}

bool ActionMapper::capture(const platform::WindowEvent& event) {
    const auto* key = std::get_if<platform::KeyEvent>(&event.payload);
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event.payload);
    const bool press = (key != nullptr && key->pressed) || (button != nullptr && button->pressed);
    if (!capture_ || !press) {
        return false;
    }
    if (key != nullptr && key->key == KeyCode::Escape) {
        capture_.reset();
        captureOutcome_ = CaptureOutcome{.cancelled = true, .takenFrom = {}};
    } else if (capture_->device == InputDevice::KeyboardMouse) {
        bindCaptured(*capture_, key != nullptr ? Binding(KeyBinding{key->key})
                                               : Binding(MouseButtonBinding{button->button}));
    }
    return true;
}

bool ActionMapper::capture(const platform::GamepadEvent& event) {
    const auto* button = std::get_if<platform::GamepadButtonEvent>(&event.payload);
    const auto* axis = std::get_if<platform::GamepadAxisEvent>(&event.payload);
    const bool trigger =
        axis != nullptr &&
        (axis->axis == GamepadAxis::LeftTrigger || axis->axis == GamepadAxis::RightTrigger) &&
        axis->value >= 0.5F;
    const bool press = trigger || (button != nullptr && button->pressed);
    if (!capture_ || !press) {
        return false;
    }
    if (capture_->device == InputDevice::Gamepad) {
        bindCaptured(*capture_, trigger ? Binding(GamepadAxisBinding{axis->axis})
                                        : Binding(GamepadButtonBinding{button->button}));
    }
    return true;
}

void ActionMapper::bindCaptured(BindingPlace place, const Binding& input) {
    const auto* key = std::get_if<KeyBinding>(&input);
    std::vector<ActionDesc> actions(map_.actions().begin(), map_.actions().end());
    ActionDesc& action = actions[place.action];
    const bool whole = action.kind == ActionKind::Button;
    if ((key != nullptr && key->key == KeyCode::Unknown) || (!whole && key == nullptr)) {
        return; // A key without a name, or a mouse button where only a key fits.
    }

    // The binding to change leaves the list first, so that take() cannot take the input from it.
    const auto here = std::ranges::find_if(action.bindings, [&](const Binding& binding) {
        return whole ? deviceOf(binding) == place.device
                     : std::holds_alternative<KeyAxisBinding>(binding) ||
                           std::holds_alternative<KeyStickBinding>(binding);
    });
    const auto position = here - action.bindings.begin();
    Binding changed = input;
    if (!whole) {
        changed = action.kind == ActionKind::Axis
                      ? Binding(KeyAxisBinding{})
                      : Binding(KeyStickBinding{KeyCode::Unknown, KeyCode::Unknown,
                                                KeyCode::Unknown, KeyCode::Unknown});
    }
    if (here != action.bindings.end()) {
        changed = whole ? changed : *here;
        action.bindings.erase(here);
    }
    CaptureOutcome outcome;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        if (take(actions[i].bindings, input) && i != place.action) {
            outcome.takenFrom.push_back(i);
        }
    }
    if (!whole) {
        takeKey(changed, key->key);
        *partsOf(changed).at(place.part) = key->key;
    }
    action.bindings.insert(action.bindings.begin() + position, changed);

    auto map = ActionMap::create(std::move(actions));
    KAGAMI_ASSERT(map.has_value(), "a captured input fits its place");
    setMap(std::move(*map));
    capture_.reset();
    captureOutcome_ = std::move(outcome);
}

std::optional<CaptureOutcome> ActionMapper::takeCaptureOutcome() {
    return std::exchange(captureOutcome_, std::nullopt);
}

} // namespace kagami::runtime
