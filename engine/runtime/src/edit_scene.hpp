// SPDX-License-Identifier: Apache-2.0
#pragma once

// The command EditScene (docs/data_model.md §2): the edit is made in a copy of the registry, which
// is checked like a loaded scene before the world takes it.

#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <vector>

namespace kagami::runtime {

/// `registry` after `edit`, but with the removed entities still there, without components. Fails
/// when a world could not have it, or `library` cannot load what it names.
[[nodiscard]] Result<Registry> editedRegistry(const Registry& registry, SimulationLibrary* library,
                                              const EditScene& edit);
/// Puts `edited`, which editedRegistry() made of `registry` for `edit`, in its place, and brings
/// physics, view, music and messages up to date.
void applyEdit(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
               Registry edited, const EditScene& edit, std::uint64_t tick);

} // namespace kagami::runtime
