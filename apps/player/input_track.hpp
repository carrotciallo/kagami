// SPDX-License-Identifier: Apache-2.0
#pragma once

// Recorded action input for any game's ActionMap: a JSON file of steps, each held for a number of
// ticks. Maps any ActionKind::Stick / ActionKind::Axis action name plus "held" buttons.

#include <kagami/core/error.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/runtime/actions.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace kagami::player {

/// Events kept behind a loading screen: releases, focus changes, resizes and gamepad hot-plug/axis
/// updates; presses and pointer/text events are dropped.
[[nodiscard]] bool keepWhileLoading(const platform::WindowEvent& event);
[[nodiscard]] bool keepWhileLoading(const platform::GamepadEvent& event);

class InputTrack {
public:
    /// `{"steps": [{"ticks": 90, "<stick>": [x, y], "<axis>": v, "held": ["<button>"]}]}`: every
    /// member except `ticks` is optional and validated against `map`.
    [[nodiscard]] static Result<InputTrack> parse(std::string_view json,
                                                  const runtime::ActionMap& map);

    [[nodiscard]] std::uint64_t ticks() const noexcept { return states_.size(); }
    /// Action state at `tick` after the start; returns to rest (releasing held buttons on the
    /// boundary tick) past the end.
    [[nodiscard]] runtime::ActionState at(std::uint64_t tick) const;

private:
    std::vector<runtime::ActionState> states_; ///< By tick.
};

} // namespace kagami::player
