// SPDX-License-Identifier: Apache-2.0
#pragma once

// Replay capture (Charter §4, docs/data_model.md §6): a start snapshot (registry plus physics
// step state), the tick-stamped command journal recorded from it, and the state hash after
// every tick. World::replay() of the journal from the snapshot must reproduce the hashes
// exactly with the same binary. The file format is a same-binary artifact: it embeds the
// canonical registry and Jolt state streams and carries no compatibility promise across builds.

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::runtime {

struct Session {
    Snapshot start;
    std::vector<JournalEntry> journal; ///< Entries at or after start.tick, in order.
    std::vector<std::uint64_t> hashes; ///< World::stateHash() after each tick from start.tick.
};

[[nodiscard]] std::vector<std::byte> writeSession(const Session& session);
[[nodiscard]] Result<Session> readSession(std::span<const std::byte> bytes);

} // namespace kagami::runtime
