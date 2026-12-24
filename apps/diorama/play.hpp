// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "game.hpp"

#include <kagami/core/error.hpp>

namespace kagami::diorama {

/// What only a window needs: the swapchain, the loading screen, sound and gamepads.
[[nodiscard]] Result<void> openWindow(Game& game, const Setup& setup);
/// Runs the window until the player leaves.
[[nodiscard]] Result<void> play(Game& game);

} // namespace kagami::diorama
