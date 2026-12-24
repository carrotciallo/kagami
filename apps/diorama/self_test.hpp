// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "game.hpp"

#include <kagami/core/error.hpp>

namespace kagami::diorama {

/// Whether the game works on this machine, without a window, a sound device or the files of the
/// user (docs/shipping.md §6): plays the recorded input, or the first second, with every tick
/// rendered and mixed, then saves, loads and compares. Logs the state hash of the last tick. Any
/// error in the log fails it.
[[nodiscard]] Result<void> selfTest(Game& game, const Setup& setup);

} // namespace kagami::diorama
