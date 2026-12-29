// SPDX-License-Identifier: Apache-2.0
#pragma once

// Navigation meshes (docs/gameplay.md §9.1): Recast builds square tiles from triangles, Detour
// finds paths over them. Both stay private.
//
// Determinism: a tile depends on the arguments of buildTile() only, and a path on those of
// Navmesh::create() and findPath(), on every machine. Tiles are bytes for the same build of the
// engine: whoever stores them keys them by kTileVersion.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami::navigation {

/// Changes whenever buildTile() gives other bytes for the same arguments.
inline constexpr std::uint32_t kTileVersion = 1;
/// Cells along a side of a tile.
inline constexpr std::uint32_t kTileCells = 64;
inline constexpr std::uint32_t kMaxTilesPerSide = 128;

/// The box that a mesh covers, and the agent that walks on it. Sizes in meters.
struct Settings {
    Vec3d min;
    Vec3 size{64.0F, 32.0F, 64.0F}; ///< At most kMaxTilesPerSide tiles in X and Z.
    float agentRadius = 0.3F;       ///< Up to 32 cells.
    float agentHeight = 1.5F;
    float maxClimb = 0.3F;       ///< The highest step; less than the agent's height.
    float maxSlope = 0.7853982F; ///< Radians, below pi/2.
    float cellSize = 0.15F;      ///< Of a voxel in X and Z; half of it in Y.
    friend bool operator==(const Settings&, const Settings&) = default;
};

[[nodiscard]] Result<void> validate(const Settings& settings);

struct TileCounts {
    std::uint32_t x = 0;
    std::uint32_t z = 0;
};
/// Of valid settings.
[[nodiscard]] TileCounts tileCounts(const Settings& settings) noexcept;

/// A box relative to Settings::min.
struct Box {
    Vec3 min;
    Vec3 max;
};
/// What can change the tile: its place and a border as wide as the agent.
[[nodiscard]] Box tileReach(const Settings& settings, std::uint32_t x, std::uint32_t z) noexcept;

/// Triangles in the order of `Geometry::vertices`, three each, counterclockwise seen from outside.
struct Part {
    std::uint32_t firstVertex = 0;
    std::uint32_t vertexCount = 0;
    /// A closed convex surface: nobody walks inside it. Else only the surface is there.
    bool solid = false;
};

/// A box that turns about Y only and cuts its place out of the mesh.
struct Blocker {
    Vec3 center;
    Vec3 halfExtents;
    Vec2 axis{1.0F, 0.0F}; ///< The direction of its local +X in X and Z; unit.
};

/// What reaches into a tile, relative to Settings::min. More than that does no harm.
struct Geometry {
    std::span<const Vec3> vertices;
    std::span<const Part> parts;
    std::span<const Blocker> blockers;
};

/// Builds the tile (x, z) of valid settings; empty when nothing in it is walkable. Thread-safe.
[[nodiscard]] Result<std::vector<std::byte>> buildTile(const Settings& settings, std::uint32_t x,
                                                       std::uint32_t z, const Geometry& geometry);

struct Tile {
    std::uint32_t x = 0;
    std::uint32_t z = 0;
    std::span<const std::byte> data; ///< Of buildTile(), not empty.
};

struct Path {
    /// The corners to walk to, in order, without the start. The last one is the goal on the mesh or
    /// the nearest place to it that a path leads to. Not empty.
    std::vector<Vec3d> points;
    bool reached = false; ///< The path leads to the goal.
};

class Navmesh {
public:
    /// A mesh of tiles with these settings, by (z, x) ascending. Copies them. Fails when a tile is
    /// damaged where that shows.
    [[nodiscard]] static Result<Navmesh> create(const Settings& settings,
                                                std::span<const Tile> tiles);

    Navmesh(Navmesh&& other) noexcept;
    Navmesh& operator=(Navmesh&& other) noexcept;
    Navmesh(const Navmesh&) = delete;
    Navmesh& operator=(const Navmesh&) = delete;
    ~Navmesh();

    /// The shortest path between the places on the mesh nearest to `from` and `to`; none when one
    /// of them is more than kReach and the agent's radius away to the side, or its height above or
    /// below. Uses scratch memory of the mesh: one thread at a time.
    [[nodiscard]] std::optional<Path> findPath(const Vec3d& from, const Vec3d& to) const;
    static constexpr float kReach = 1.0F;

    /// The sides of all polygons, each once or twice, to look at.
    [[nodiscard]] std::vector<std::array<Vec3d, 2>> edges() const;

    struct Impl;

private:
    explicit Navmesh(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::navigation
