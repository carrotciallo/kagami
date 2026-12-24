// SPDX-License-Identifier: Apache-2.0
#pragma once

// The resource Music (docs/gameplay.md §8).

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>

namespace kagami::runtime {

/// Applies `change` before or in `tick`. Nothing happens when that state plays already.
[[nodiscard]] Result<void> changeMusic(Music& music, const SetMusic& change, std::uint64_t tick);
/// `music` comes from a scene that is loaded before `tick`: it goes on from what was `playing`.
void startMusic(Music& music, const Music& playing, std::uint64_t tick);

} // namespace kagami::runtime
