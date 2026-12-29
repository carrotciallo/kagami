// SPDX-License-Identifier: Apache-2.0
// Tiles and paths (docs/gameplay.md §9.1, gate P-nav): what is walkable, seams between tiles,
// blockers, and results that are the same on every machine.
#include <kagami/core/hash.hpp>
#include <kagami/navigation/navmesh.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::navigation;

/// Triangles in the coordinates of the mesh bounds, whose minimum is (100, -2, 100) in the world.
struct Scene {
    Settings settings{.min = {100.0, -2.0, 100.0}, .size = {24.0F, 10.0F, 24.0F}};
    std::vector<Vec3> vertices;
    std::vector<Part> parts;
    std::vector<Blocker> blockers;

    /// `lift` raises the corners at +X.
    void box(const Vec3& center, const Vec3& half, float lift = 0.0F, bool solid = true) {
        const auto corner = [&](std::uint32_t i) {
            const Vec3 sign{(i & 1U) != 0 ? 1.0F : -1.0F, (i & 2U) != 0 ? 1.0F : -1.0F,
                            (i & 4U) != 0 ? 1.0F : -1.0F};
            return Vec3{center.x + (sign.x * half.x),
                        center.y + (sign.y * half.y) + (sign.x > 0.0F ? lift : 0.0F),
                        center.z + (sign.z * half.z)};
        };
        constexpr std::array<std::array<std::uint32_t, 4>, 6> kFaces{
            {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}}};
        const auto first = static_cast<std::uint32_t>(vertices.size());
        for (const auto& f : kFaces) {
            for (const std::uint32_t i : {f[0], f[1], f[2], f[0], f[2], f[3]}) {
                vertices.push_back(corner(i));
            }
        }
        parts.push_back({.firstVertex = first, .vertexCount = 36, .solid = solid});
    }
    /// 24 x 24 m with its top at world height 0.
    void floor() { box({12.0F, 1.5F, 12.0F}, {12.0F, 0.5F, 12.0F}); }

    [[nodiscard]] std::vector<std::vector<std::byte>> tiles() const {
        std::vector<std::vector<std::byte>> built;
        const TileCounts counts = tileCounts(settings);
        for (std::uint32_t z = 0; z < counts.z; ++z) {
            for (std::uint32_t x = 0; x < counts.x; ++x) {
                auto tile = buildTile(settings, x, z, {vertices, parts, blockers});
                REQUIRE(tile);
                built.push_back(std::move(*tile));
            }
        }
        return built;
    }
    [[nodiscard]] Navmesh mesh() const {
        const auto built = tiles();
        const TileCounts counts = tileCounts(settings);
        std::vector<Tile> views;
        for (std::uint32_t i = 0; i < built.size(); ++i) {
            if (!built[i].empty()) {
                views.push_back({.x = i % counts.x, .z = i / counts.x, .data = built[i]});
            }
        }
        auto made = Navmesh::create(settings, views);
        REQUIRE(made);
        return std::move(*made);
    }
};

/// A place in the world over the bounds, by its coordinates in them, at `y` in the world.
[[nodiscard]] Vec3d at(double x, double z, double y = 0.0) {
    return {100.0 + x, y, 100.0 + z};
}

/// The path between two places that are near the mesh.
[[nodiscard]] Path walk(const Navmesh& mesh, const Vec3d& from, const Vec3d& to) {
    const auto path = mesh.findPath(from, to);
    REQUIRE(path);
    return path.value_or(Path{});
}

[[nodiscard]] double lengthOf(Vec3d from, const Path& path) {
    double sum = 0.0;
    for (const Vec3d& point : path.points) {
        sum += std::hypot(point.x - from.x, point.z - from.z);
        from = point;
    }
    return sum;
}

} // namespace

TEST_CASE("A straight path crosses the seams of an open floor") {
    Scene scene;
    scene.floor();
    CHECK(tileCounts(scene.settings).x == 3);
    const Navmesh mesh = scene.mesh();
    const Path path = walk(mesh, at(1.0, 1.0), at(23.0, 20.0));
    CHECK(path.reached);
    CHECK(lengthOf(at(1.0, 1.0), path) == doctest::Approx(std::hypot(22.0, 19.0)).epsilon(0.001));
    CHECK(path.points.back().x == doctest::Approx(123.0).epsilon(1e-6));
    CHECK(std::abs(path.points.back().y) < 0.1);
    // Off the floor by more than the reach of a query.
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0), at(27.0, 1.0)));
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0, 4.0), at(5.0, 1.0)));
    const auto edges = mesh.edges();
    CHECK(edges.size() >= 9 * 3);
    for (const auto& [a, b] : edges) {
        CHECK(std::abs(a.y) < 0.2);
        CHECK(lengthOf(a, Path{.points = {b}}) < 12.0);
    }
    // An agent stays its radius away from the edge.
    const Path edge = walk(mesh, at(5.0, 5.0), at(5.0, 0.0));
    CHECK(edge.points.back().z == doctest::Approx(100.3).epsilon(0.002));
}

TEST_CASE("A path goes around a wall and not through a solid") {
    Scene scene;
    scene.floor();
    scene.box({12.0F, 3.5F, 9.0F}, {0.2F, 1.5F, 9.0F}); // Open from z = 18.
    scene.box({4.0F, 4.0F, 20.0F}, {3.0F, 2.0F, 3.0F}); // 4 m high: room inside, if it were hollow.
    const Navmesh mesh = scene.mesh();
    const Path path = walk(mesh, at(6.0, 4.0), at(18.0, 4.0));
    CHECK(path.reached);
    CHECK(path.points.size() >= 3);
    const double shortest = (2.0 * std::hypot(5.5, 14.3)) + 1.0;
    CHECK(lengthOf(at(6.0, 4.0), path) == doctest::Approx(shortest).epsilon(0.02));
    CHECK_FALSE(mesh.findPath(at(6.0, 4.0), at(4.0, 20.0)));      // Inside the block.
    const Path beside = walk(mesh, at(10.0, 4.0), at(12.0, 4.0)); // Inside the wall.
    CHECK(std::abs(beside.points.back().x - 112.0) >= 0.45);
}

TEST_CASE("A surface is no solid") {
    Scene scene;
    scene.floor();
    scene.box({12.0F, 4.0F, 12.0F}, {5.0F, 2.0F, 5.0F}, 0.0F, false);
    const Path path = walk(scene.mesh(), at(10.0, 10.0), at(14.0, 14.0));
    CHECK(path.reached);
}

TEST_CASE("Solids that leave the bounds are filled up to them") {
    Scene scene;
    scene.box({12.0F, -5.0F, 12.0F}, {12.0F, 7.0F, 12.0F}); // The floor, 10 m below the bounds.
    scene.box({6.0F, 9.0F, 6.0F}, {3.0F, 7.0F, 3.0F});      // Out at the top.
    scene.box({18.0F, 5.0F, 18.0F}, {3.0F, 20.0F, 3.0F});   // At both ends.
    const Navmesh mesh = scene.mesh();
    CHECK(walk(mesh, at(1.0, 1.0), at(23.0, 1.0)).reached);
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0), at(6.0, 6.0)));
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0), at(18.0, 18.0)));
}

TEST_CASE("A solid that leans out of the bounds leaves the ground under it free") {
    Scene scene;
    scene.floor();
    // A bar from below the floor at x = 2 to above the bounds at x = 22, 1 m thick.
    scene.box({12.0F, 6.0F, 12.0F}, {10.0F, 0.5F, 12.0F}, 12.0F);
    for (Vec3& v : std::span(scene.vertices).subspan(36)) {
        v.y = v.x < 12.0F ? v.y - 8.0F : v.y;
    }
    const Navmesh mesh = scene.mesh();
    // Past where it is 2 m above the floor, and over the end that is above the bounds.
    CHECK(walk(mesh, at(14.0, 1.0), at(20.0, 23.0)).reached);
    CHECK(walk(mesh, at(20.0, 1.0), at(23.5, 23.0)).reached);
}

TEST_CASE("Steps and slopes are walkable up to the limits of the agent") {
    const auto climbs = [](float step, float lift) {
        Scene scene;
        scene.floor();
        // To a platform 2 m up, at x > 16.
        scene.box({20.0F, 3.0F, 12.0F}, {4.0F, 1.0F, 12.0F});
        if (step > 0.0F) {
            const int steps = static_cast<int>(2.0F / step);
            for (int i = 0; i < steps; ++i) {
                const float top = static_cast<float>(i + 1) * step;
                const float x = 16.0F - (0.4F * static_cast<float>(steps - i)) + 0.2F;
                scene.box({x, 2.0F + (top * 0.5F), 12.0F}, {0.2F, top * 0.5F, 2.0F});
            }
        } else { // A ramp whose upper end meets the platform.
            const float run = 2.0F / lift;
            scene.box({16.0F - (run * 0.5F), 1.5F, 12.0F}, {run * 0.5F, 0.5F, 2.0F}, 2.0F);
        }
        const Path path = walk(scene.mesh(), at(2.0, 12.0), at(20.0, 12.0, 2.0));
        CHECK((!path.reached || std::abs(path.points.back().y - 2.0) < 0.1));
        return path.reached;
    };
    CHECK(climbs(0.25F, 0.0F));
    CHECK_FALSE(climbs(0.5F, 0.0F));
    CHECK(climbs(0.0F, 0.8F)); // 39 degrees.
    CHECK_FALSE(climbs(0.0F, 1.4F));
}

TEST_CASE("A blocker closes a door, turned as well") {
    Scene scene;
    scene.floor();
    // Two walls with a gap of 2 m, on a line that crosses tiles.
    scene.box({12.0F, 3.5F, 5.5F}, {0.2F, 1.5F, 5.5F});
    scene.box({12.0F, 3.5F, 18.5F}, {0.2F, 1.5F, 5.5F});
    CHECK(walk(scene.mesh(), at(6.0, 12.0), at(18.0, 12.0)).reached);
    const float half = std::sqrt(0.5F);
    for (const Blocker& door :
         {Blocker{.center = {12.0F, 3.0F, 12.0F}, .halfExtents = {0.01F, 1.0F, 1.0F}},
          Blocker{.center = {12.0F, 3.0F, 12.0F},
                  .halfExtents = {0.8F, 1.0F, 0.8F},
                  .axis = {half, half}}}) {
        scene.blockers = {door};
        const Path path = walk(scene.mesh(), at(6.0, 12.0), at(18.0, 12.0));
        CHECK_FALSE(path.reached);
        CHECK(path.points.back().x < 112.0); // Before the door, not beyond it.
        CHECK(path.points.back().x > 110.0);
    }
    // One above the heads, and one below the floor, block nothing.
    scene.blockers = {{.center = {12.0F, 5.0F, 12.0F}, .halfExtents = {1.0F, 1.4F, 1.0F}},
                      {.center = {12.0F, 1.0F, 12.0F}, .halfExtents = {1.0F, 1.0F, 1.0F}}};
    CHECK(walk(scene.mesh(), at(6.0, 12.0), at(18.0, 12.0)).reached);
}

TEST_CASE("A tile is a function of what reaches into it") {
    Scene scene;
    scene.floor();
    const auto before = scene.tiles();
    const Box reach = tileReach(scene.settings, 0, 0);
    scene.box({reach.max.x + 1.0F, 3.0F, 4.0F}, {0.9F, 1.0F, 0.9F});
    const auto after = scene.tiles();
    CHECK(after[0] == before[0]);
    CHECK(after[1] != before[1]);
    CHECK(scene.tiles() == after);
}

TEST_CASE("Tiles and paths are the same on every machine") {
    Scene scene;
    scene.floor();
    scene.box({12.0F, 3.5F, 9.0F}, {0.2F, 1.5F, 9.0F});
    scene.box({5.3F, 2.4F, 17.1F}, {2.7F, 0.4F, 1.9F}, 1.3F);
    scene.box({17.7F, 2.9F, 14.2F}, {1.1F, 0.9F, 1.3F});
    scene.blockers = {
        {.center = {7.0F, 3.0F, 7.0F}, .halfExtents = {1.0F, 1.0F, 2.0F}, .axis = {0.8F, 0.6F}}};
    std::uint64_t hash = 0;
    for (const auto& tile : scene.tiles()) {
        hash = hash64(tile, hash);
    }
    CHECK(hash == 9638131439967797163ULL); // Another value needs another kTileVersion.
    const Path path = walk(scene.mesh(), at(2.0, 5.0), at(21.0, 6.0));
    CHECK(path.reached);
    CHECK(hash64(std::as_bytes(std::span(path.points))) == 2549835455669406650ULL);
}

TEST_CASE("Settings and tiles from outside are checked") {
    const Settings good{};
    CHECK(validate(good));
    const auto fails = [&good](auto change) {
        Settings settings = good;
        change(settings);
        return !validate(settings);
    };
    CHECK(fails([](Settings& s) { s.cellSize = 0.0F; }));
    CHECK(fails([](Settings& s) { s.cellSize = std::nanf(""); }));
    CHECK(fails([](Settings& s) { s.size.x = 1300.0F; }));
    CHECK(fails([](Settings& s) { s.size.y = 700.0F; }));
    CHECK(fails([](Settings& s) { s.agentRadius = 5.0F; }));
    CHECK(fails([](Settings& s) { s.agentHeight = 0.1F; }));
    CHECK(fails([](Settings& s) { s.maxClimb = 1.5F; }));
    CHECK(fails([](Settings& s) { s.cellSize = 0.01F; })); // An agent of 300 half cells.
    CHECK(fails([](Settings& s) { s.maxSlope = 1.6F; }));

    Scene scene;
    scene.floor();
    auto tiles = scene.tiles();
    CHECK_FALSE(
        Navmesh::create(scene.settings, std::array{Tile{.x = 1, .z = 0, .data = tiles[0]}}));
    const auto rejected = [&scene](std::span<const std::byte> data) {
        return !Navmesh::create(scene.settings, std::array{Tile{.x = 0, .z = 0, .data = data}});
    };
    CHECK_FALSE(rejected(tiles[0]));
    CHECK(rejected(std::span(tiles[0]).first(40)));
    CHECK(rejected(std::span(tiles[0]).first(tiles[0].size() - 4)));
    // The magic number, and the counts of polygons to detail triangles.
    for (const std::size_t field : {0U, 6U, 7U, 8U, 9U, 10U, 11U}) {
        auto damaged = tiles[0];
        damaged[(field * 4) + 2] ^= std::byte{1};
        CHECK(rejected(damaged));
    }

    // Places that no integer cell of Detour can hold.
    const Navmesh mesh = scene.mesh();
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0), at(1e12, 1.0)));
    CHECK_FALSE(mesh.findPath(at(1.0, -1e300), at(1.0, 1.0)));
    CHECK_FALSE(mesh.findPath(at(1.0, 1.0), at(1.0, 1.0, 1e300)));
    const auto empty = Navmesh::create(scene.settings, {});
    REQUIRE(empty);
    CHECK_FALSE(empty->findPath(at(1.0, 1.0), at(2.0, 2.0)));
}
