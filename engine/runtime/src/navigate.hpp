// SPDX-License-Identifier: Apache-2.0
#pragma once

// Navigation of a world (docs/gameplay.md §9.1): keeps the mesh up to date with the bodies and
// moves the agents.

#include <kagami/core/error.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/navigation/navmesh.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace kagami {
class JobSystem;
} // namespace kagami

namespace kagami::runtime {

[[nodiscard]] Result<void> validateNavigation(const Navigation& navigation);
[[nodiscard]] Result<void> validateNavBlocker(const NavBlocker& blocker);
[[nodiscard]] Result<void> validateNavAgent(const NavAgent& agent);

/// Moves the places in it by `offset`, and asks for a new path.
void moveAgent(NavAgent& agent, const Vec3d& offset) noexcept;

/// The mesh of a world and the tiles it built. The mesh is a function of the registry and the
/// bodies: this class only remembers it, and is no part of the state.
class Navigator {
public:
    /// `jobs` may be null.
    explicit Navigator(JobSystem* jobs) noexcept : jobs_(jobs) {}

    /// The path over the bodies and blockers as they are now; none without a mesh, or when a place
    /// is not near it.
    [[nodiscard]] std::optional<navigation::Path> findPath(const Registry& registry,
                                                           const EntityPhysics& physics,
                                                           const Vec3d& from, const Vec3d& to);
    /// The tiles of the mesh as it is now.
    [[nodiscard]] NavTiles tiles(const Registry& registry, const EntityPhysics& physics);

    /// navigation::Navmesh::edges() of the mesh as it is now.
    [[nodiscard]] std::vector<std::array<Vec3d, 2>> edges(const Registry& registry,
                                                          const EntityPhysics& physics);

    /// One tick of every NavAgent, before the characters move.
    void stepAgents(Registry& registry, const EntityPhysics& physics, float seconds);

private:
    /// A place in the grid with something in it, by (z, x).
    struct Slot {
        std::uint32_t x = 0;
        std::uint32_t z = 0;
        Hash128 key;
        std::vector<std::uint32_t> bodies; ///< Into the sources of update().
        std::vector<std::uint32_t> blockers;
    };
    struct Sources;

    /// Brings the mesh up to date, and returns it. Null without one.
    [[nodiscard]] const navigation::Navmesh* update(const Registry& registry,
                                                    const EntityPhysics& physics);
    void build(const EntityPhysics& physics, const Sources& sources);
    /// Makes mesh_ of the tiles of slots_.
    [[nodiscard]] const navigation::Navmesh* assemble(const EntityPhysics& physics,
                                                      const navigation::Settings& settings);
    /// The tile `key`, or null when it has to be built.
    [[nodiscard]] const std::vector<std::byte>* find(const EntityPhysics& physics,
                                                     const Hash128& key) const;

    JobSystem* jobs_;
    /// What slots_ and mesh_ belong to.
    std::optional<Hash128> state_;
    std::vector<Slot> slots_;
    std::optional<navigation::Navmesh> mesh_;
    /// What this world built; an undone edit finds its tiles again.
    NavTiles built_;
    std::vector<Entity> agents_; ///< Scratch list, rebuilt each tick before writing inputs.
};

} // namespace kagami::runtime
