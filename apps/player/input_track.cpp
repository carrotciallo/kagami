// SPDX-License-Identifier: Apache-2.0
#include "input_track.hpp"

#include <kagami/core/json.hpp>

#include <yyjson.h>

#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>

namespace kagami::player {
namespace {

constexpr std::uint64_t kMaxTicks = 36'000;

[[nodiscard]] bool readAxisValue(const yyjson_val* value, float& out) {
    if (!yyjson_is_num(value)) {
        return false;
    }
    const double number = yyjson_get_num(value);
    if (!std::isfinite(number) || std::abs(number) > 1.0) {
        return false;
    }
    out = static_cast<float>(number);
    return true;
}

[[nodiscard]] bool readHeld(const yyjson_val* held, const runtime::ActionMap& map,
                            runtime::ActionState& state) {
    if (!yyjson_is_arr(held)) {
        return false;
    }
    for (std::size_t i = 0; i < yyjson_arr_size(held); ++i) {
        const yyjson_val* name = yyjson_arr_get(held, i);
        if (!yyjson_is_str(name)) {
            return false;
        }
        const std::string_view text(yyjson_get_str(name), yyjson_get_len(name));
        const auto action = map.find(text);
        if (!action || map.slot(*action).kind != runtime::ActionKind::Button) {
            return false;
        }
        state.held |= std::uint64_t{1} << map.slot(*action).index;
    }
    return true;
}

[[nodiscard]] bool readStep(const yyjson_val* step, const runtime::ActionMap& map,
                            runtime::ActionState& state) {
    if (!yyjson_is_obj(step)) {
        return false;
    }
    const yyjson_val* key = nullptr;
    const yyjson_val* value = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_obj_foreach(step, index, max, key, value) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (name == "ticks") {
            continue;
        }
        if (name == "held") {
            if (!readHeld(value, map, state)) {
                return false;
            }
            continue;
        }
        const auto action = map.find(name);
        if (!action) {
            return false;
        }
        const runtime::ActionSlot slot = map.slot(*action);
        switch (slot.kind) {
        case runtime::ActionKind::Button:
            return false;
        case runtime::ActionKind::Axis:
            if (!readAxisValue(value, state.axes.at(slot.index))) {
                return false;
            }
            break;
        case runtime::ActionKind::Stick:
            if (!yyjson_is_arr(value) || yyjson_arr_size(value) != 2 ||
                !readAxisValue(yyjson_arr_get(value, 0), state.axes.at(slot.index)) ||
                !readAxisValue(yyjson_arr_get(value, 1), state.axes.at(slot.index + 1U))) {
                return false;
            }
            break;
        }
    }
    return true;
}

} // namespace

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

Result<InputTrack> InputTrack::parse(std::string_view json, const runtime::ActionMap& map) {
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
        const yyjson_val* ticksVal = yyjson_obj_get(step, "ticks");
        const std::uint64_t ticks = yyjson_is_uint(ticksVal) ? yyjson_get_uint(ticksVal) : 0;
        runtime::ActionState state;
        if (ticks == 0 || ticks > kMaxTicks - track.ticks() || !readStep(step, map, state)) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("input track: steps[{}] needs positive ticks, axes in [-1, 1] and "
                            "valid action names",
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

runtime::ActionState InputTrack::at(std::uint64_t tick) const {
    if (tick < states_.size()) {
        return states_[tick];
    }
    runtime::ActionState rest;
    rest.released = tick == states_.size() && tick != 0 ? states_.back().held : 0;
    return rest;
}

} // namespace kagami::player
