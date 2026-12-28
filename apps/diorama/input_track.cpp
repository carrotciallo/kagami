// SPDX-License-Identifier: Apache-2.0
#include "input_track.hpp"

#include <kagami/core/json.hpp>

#include <yyjson.h>

#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>

namespace kagami::diorama {
namespace {

using namespace runtime;
using platform::GamepadAxis;
using platform::GamepadButton;
using platform::KeyCode;

constexpr std::uint64_t kMaxTicks = 36'000;

/// Reads the axes `count` of the action `name` from the member of that name.
[[nodiscard]] bool readAxes(const yyjson_val* step, const char* name, std::size_t count,
                            const ActionMap& actions, ActionState& state) {
    const yyjson_val* value = yyjson_obj_get(step, name);
    const std::optional<std::size_t> action = actions.find(name);
    if (value == nullptr) {
        return true;
    }
    if (!action || (count > 1 && yyjson_arr_size(value) != count)) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const yyjson_val* axis = count > 1 ? yyjson_arr_get(value, i) : value;
        const double number = yyjson_get_num(axis);
        if (!yyjson_is_num(axis) || std::abs(number) > 1.0) {
            return false;
        }
        state.axes.at(actions.slot(*action).index + i) = static_cast<float>(number);
    }
    return true;
}

[[nodiscard]] bool readHeld(const yyjson_val* step, const ActionMap& actions, ActionState& state) {
    const yyjson_val* held = yyjson_obj_get(step, "held");
    if (held != nullptr && !yyjson_is_arr(held)) {
        return false;
    }
    for (std::size_t i = 0; i < yyjson_arr_size(held); ++i) {
        const yyjson_val* name = yyjson_arr_get(held, i);
        const auto action = yyjson_is_str(name) ? actions.find(yyjson_get_str(name)) : std::nullopt;
        if (!action || actions.slot(*action).kind != ActionKind::Button) {
            return false;
        }
        state.held |= std::uint64_t{1} << actions.slot(*action).index;
    }
    return true;
}

} // namespace

Result<ActionMap> actionMap() {
    return ActionMap::create({
        {.name = "move",
         .kind = ActionKind::Stick,
         .bindings = {KeyStickBinding{}, GamepadStickBinding{}}},
        {.name = "turn",
         .kind = ActionKind::Axis,
         .bindings = {KeyAxisBinding{.negative = KeyCode::Q, .positive = KeyCode::R},
                      GamepadAxisBinding{GamepadAxis::RightX}}},
        {.name = "jump",
         .bindings = {KeyBinding{KeyCode::Space}, GamepadButtonBinding{GamepadButton::South}}},
        {.name = "run",
         .bindings = {KeyBinding{KeyCode::LeftShift},
                      GamepadAxisBinding{GamepadAxis::RightTrigger}}},
        {.name = "use",
         .bindings = {KeyBinding{KeyCode::E}, GamepadButtonBinding{GamepadButton::West}}},
        {.name = "view",
         .bindings = {KeyBinding{KeyCode::V}, GamepadButtonBinding{GamepadButton::North}}},
        {.name = "restart"}, // The button of the closing card.
    });
}

bool keepWhileLoading(const platform::WindowEvent& event) {
    using namespace platform;
    return std::visit(
        []<typename E>(const E& e) {
            if constexpr (std::is_same_v<E, KeyEvent> || std::is_same_v<E, MouseButtonEvent>) {
                return !e.pressed;
            } else if constexpr (std::is_same_v<E, FocusEvent> || std::is_same_v<E, ResizeEvent>) {
                return true;
            } else {
                static_assert(
                    std::is_same_v<E, CloseRequestedEvent> || std::is_same_v<E, KeyRepeatEvent> ||
                        std::is_same_v<E, TextEvent> || std::is_same_v<E, TextInputEvent> ||
                        std::is_same_v<E, PasteEvent> || std::is_same_v<E, FileDropEvent> ||
                        std::is_same_v<E, MouseMoveEvent> || std::is_same_v<E, MouseDeltaEvent> ||
                        std::is_same_v<E, ScrollEvent> || std::is_same_v<E, PointerLockEvent> ||
                        std::is_same_v<E, DisplayColorChanged>,
                    "handle the new window event");
                return false;
            }
        },
        event.payload);
}

bool keepWhileLoading(const platform::GamepadEvent& event) {
    using namespace platform;
    return std::visit(
        []<typename E>(const E& e) {
            if constexpr (std::is_same_v<E, GamepadButtonEvent>) {
                return !e.pressed;
            } else {
                static_assert(std::is_same_v<E, GamepadConnectedEvent> ||
                                  std::is_same_v<E, GamepadDisconnectedEvent> ||
                                  std::is_same_v<E, GamepadAxisEvent>,
                              "handle the new gamepad event");
                return true;
            }
        },
        event.payload);
}

Result<InputTrack> InputTrack::parse(std::string_view json, const ActionMap& actions) {
    const auto parsed = json::read(json);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const yyjson_val* steps = yyjson_obj_get(yyjson_doc_get_root(parsed->get()), "steps");
    if (!yyjson_is_arr(steps)) {
        return makeError(ErrorCode::InvalidArgument, "input track: expected an array \"steps\"");
    }
    InputTrack track;
    std::uint64_t held = 0;
    for (std::size_t i = 0; i < yyjson_arr_size(steps); ++i) {
        const yyjson_val* step = yyjson_arr_get(steps, i);
        const std::uint64_t ticks = yyjson_get_uint(yyjson_obj_get(step, "ticks"));
        ActionState state;
        if (ticks == 0 || ticks > kMaxTicks - track.ticks() ||
            json::unknownKey(step, {"ticks", "move", "turn", "held"}) ||
            !readAxes(step, "move", 2, actions, state) ||
            !readAxes(step, "turn", 1, actions, state) || !readHeld(step, actions, state)) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("input track: steps[{}] needs positive ticks, axes in [-1, 1] and "
                            "names of buttons",
                            i));
        }
        state.pressed = state.held & ~held;
        state.released = held & ~state.held;
        held = state.held;
        track.states_.push_back(state);
        state.pressed = 0;
        state.released = 0;
        track.states_.insert(track.states_.end(), ticks - 1, state);
    }
    return track;
}

ActionState InputTrack::at(std::uint64_t tick) const {
    if (tick < states_.size()) {
        return states_[tick];
    }
    ActionState rest;
    rest.released = tick == states_.size() && tick != 0 ? states_.back().held : 0;
    return rest;
}

} // namespace kagami::diorama
