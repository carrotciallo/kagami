// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sequence components in a tick (docs/gameplay.md §7.2).

#include "script_host.hpp"

#include <kagami/core/error.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/world.hpp>

#include <optional>
#include <vector>

namespace kagami::runtime {

[[nodiscard]] Result<void> validateSequence(const Sequence& sequence);
/// validateSequence(), and loads the asset. Without a library, a Sequence is an error.
[[nodiscard]] Result<void> loadSequence(SimulationLibrary* library, const Sequence& sequence);

/// Plays every Sequence for one tick: places entities, sets lenses, starts clips, states and
/// sounds, and sends messages, which arrive in the same tick.
void stepSequences(const ScriptWorld& world, std::vector<ScriptError>& errors);

/// The view that a playing Sequence asks for: that of the lowest entity index which has one.
struct SequenceShot {
    Entity sequence;
    Entity camera;
    Entity before;        ///< Camera of the shot before, or invalid.
    float blend = 0.0F;   ///< Seconds from `before`, or from the view that the sequence found.
    float elapsed = 0.0F; ///< Seconds since the shot began.
};
[[nodiscard]] std::optional<SequenceShot> sequenceShot(const Registry& registry,
                                                       const SimulationLibrary* library);

} // namespace kagami::runtime
