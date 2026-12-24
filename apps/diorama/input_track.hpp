// SPDX-License-Identifier: Apache-2.0
#pragma once

// The actions of the diorama, and recorded input for them: a JSON file of steps, each held for a
// number of ticks (docs/gameplay.md §11).

#include <kagami/core/error.hpp>
#include <kagami/runtime/actions.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace kagami::diorama {

/// The scripts of assets/diorama read these actions by slot.
[[nodiscard]] Result<runtime::ActionMap> actionMap();

/// Events kept behind the loading screen: releases, focus changes, resizes and gamepad
/// hot-plug/axis updates; presses and pointer/text events are dropped.
[[nodiscard]] bool keepWhileLoading(const platform::WindowEvent& event);
[[nodiscard]] bool keepWhileLoading(const platform::GamepadEvent& event);

class InputTrack {
public:
    /// `{"steps": [{"ticks": 90, "move": [0, 1], "turn": 0, "held": ["run"]}]}`: every member but
    /// `ticks` is optional.
    [[nodiscard]] static Result<InputTrack> parse(std::string_view json,
                                                  const runtime::ActionMap& actions);

    [[nodiscard]] std::uint64_t ticks() const noexcept { return states_.size(); }
    /// Of the tick `tick` after the start; at rest past the end.
    [[nodiscard]] runtime::ActionState at(std::uint64_t tick) const;

private:
    std::vector<runtime::ActionState> states_; ///< By tick.
};

} // namespace kagami::diorama
