// SPDX-License-Identifier: Apache-2.0
// Cooked colliders: meshes, hulls, compounds, scale, density and per-triangle surfaces
// (docs/physics.md §3; gates P-edge and P-ccd of §9).
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Vec3;

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr std::array<std::optional<physics::Surface>, 1> kBodySurface{};

struct Triangles {
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint32_t> slots;
};

/// A flat square of 2 * cells * cells triangles facing +Y, with unshared vertices like a glTF
/// export with flat normals. Triangles with a center at x > 0 get slot 1 if `slotCount` is 2.
Triangles grid(float size, int cells, std::uint32_t slotCount = 1) {
    Triangles out;
    const float cell = size / static_cast<float>(cells);
    const auto corner = [&](int x, int z) {
        return Vec3{(static_cast<float>(x) * cell) - (size * 0.5F), 0.0F,
                    (static_cast<float>(z) * cell) - (size * 0.5F)};
    };
    for (int z = 0; z < cells; ++z) {
        for (int x = 0; x < cells; ++x) {
            for (const auto& [dx, dz] : std::array<std::pair<int, int>, 6>{
                     {{0, 0}, {0, 1}, {1, 1}, {0, 0}, {1, 1}, {1, 0}}}) {
                out.indices.push_back(static_cast<std::uint32_t>(out.vertices.size()));
                out.vertices.push_back(corner(x + dx, z + dz));
            }
            const std::uint32_t slot = slotCount == 2 && 2 * x >= cells ? 1 : 0;
            out.slots.insert(out.slots.end(), {slot, slot});
        }
    }
    return out;
}

physics::CookedCollider cook(const Triangles& mesh, std::uint32_t slotCount = 1) {
    auto cooked = physics::cookMeshCollider(mesh.vertices, mesh.indices, mesh.slots, slotCount);
    REQUIRE(cooked.has_value());
    return std::move(*cooked);
}

physics::Collider load(const physics::CookedCollider& cooked,
                       std::span<const std::optional<physics::Surface>> slots = kBodySurface) {
    auto collider = physics::Collider::load(cooked.stream, slots);
    REQUIRE(collider.has_value());
    return std::move(*collider);
}

std::vector<Vec3> boxPoints(const Vec3& center, const Vec3& half) {
    std::vector<Vec3> points;
    points.reserve(8);
    for (std::uint32_t i = 0; i < 8; ++i) {
        points.push_back({center.x + ((i & 1U) != 0 ? half.x : -half.x),
                          center.y + ((i & 2U) != 0 ? half.y : -half.y),
                          center.z + ((i & 4U) != 0 ? half.z : -half.z)});
    }
    return points;
}

physics::Collider hulls(std::span<const physics::HullSource> sources) {
    auto cooked = physics::cookHullCollider(sources, 1);
    REQUIRE(cooked.has_value());
    return load(*cooked);
}

physics::World makeWorld(const Vec3& gravity = {0.0F, -9.81F, 0.0F}) {
    auto world = physics::World::create({.gravity = gravity}, nullptr);
    REQUIRE(world.has_value());
    return std::move(*world);
}

physics::BodyId add(physics::World& world, const physics::BodyDesc& desc) {
    const auto id = world.addBody(desc);
    REQUIRE(id.has_value());
    return *id;
}

physics::BodyDesc still(const physics::Collider& collider) {
    return {.shape = {.type = physics::ShapeType::Collider, .collider = &collider},
            .motion = physics::Motion::Static};
}

void run(physics::World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        REQUIRE(world.step(kDt, {}).has_value());
    }
}

/// The height below (x, z), or nothing.
std::optional<double> heightAt(const physics::World& world, double x, double z) {
    const auto hit = world.castRay({x, 100.0, z}, {0.0F, -1.0F, 0.0F}, 200.0);
    REQUIRE(hit.has_value());
    return hit->transform([](const physics::QueryHit& h) { return h.position.y; });
}

} // namespace

TEST_CASE("cooking a collider twice gives the same bytes") {
    const Triangles mesh = grid(8.0F, 32, 2);
    CHECK(cook(mesh, 2).stream == cook(mesh, 2).stream);
    const std::array sources{
        physics::HullSource{.points = boxPoints({}, {0.5F, 1.0F, 0.25F})},
        physics::HullSource{.points = boxPoints({3.0F, 0.0F, 0.0F}, {0.5F, 0.5F, 0.5F})}};
    for (const std::size_t count : {std::size_t{1}, std::size_t{2}}) {
        const auto a = physics::cookHullCollider(std::span(sources).first(count), 1);
        const auto b = physics::cookHullCollider(std::span(sources).first(count), 1);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        CHECK(a->stream == b->stream);
        CHECK(a->hullError < 2e-3F);
    }
}

TEST_CASE("bad collider sources and streams are rejected") {
    const Triangles good = grid(1.0F, 1);
    const auto rejects = [](const Triangles& mesh, std::uint32_t slots = 1) {
        return !physics::cookMeshCollider(mesh.vertices, mesh.indices, mesh.slots, slots);
    };
    CHECK_FALSE(rejects(good));
    CHECK(rejects(good, 0));
    CHECK(rejects(good, physics::kMaxColliderSlots + 1));
    CHECK(rejects({}));
    Triangles bad = good;
    bad.vertices[2].y = std::numeric_limits<float>::quiet_NaN();
    CHECK(rejects(bad));
    bad = good;
    bad.vertices[2].x = 2e4F;
    CHECK(rejects(bad));
    bad = good;
    bad.indices[0] = 6;
    CHECK(rejects(bad));
    bad = good;
    bad.vertices.assign(bad.vertices.size(), Vec3{1.0F, 2.0F, 3.0F}); // No area.
    CHECK(rejects(bad));

    const auto rejectsHull = [](std::vector<Vec3> points) {
        return !physics::cookHullCollider(
            std::array{physics::HullSource{.points = std::move(points)}}, 1);
    };
    CHECK_FALSE(rejectsHull(boxPoints({}, {0.5F, 0.5F, 0.5F})));
    CHECK(rejectsHull({}));
    CHECK(rejectsHull({{0.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 0.0F}, {0.0F, 1.0F, 0.0F}}));
    CHECK(rejectsHull(boxPoints({}, {0.5F, 0.5F, 0.0F})));
    CHECK(rejectsHull(boxPoints({}, {0.5F, 0.5F, 4e-4F})));
    CHECK(rejectsHull(std::vector<Vec3>(physics::kMaxHullPoints + 1)));
    CHECK_FALSE(physics::cookHullCollider({}, 1));

    const physics::CookedCollider cooked = cook(good);
    CHECK_FALSE(physics::Collider::load(cooked.stream, {})); // A slot without its surface.
    const std::span<const std::byte> stream(cooked.stream);
    CHECK_FALSE(physics::Collider::load(stream.first(2), kBodySurface));
    CHECK_FALSE(physics::Collider::load(stream.first(stream.size() - 1), kBodySurface));
    std::vector<std::byte> longer = cooked.stream;
    longer.push_back(std::byte{0});
    CHECK_FALSE(physics::Collider::load(longer, kBodySurface));
}

TEST_CASE("a collider keeps its own origin and takes scale, offset and rotation") {
    const physics::Collider hull = hulls(std::array{
        physics::HullSource{.points = boxPoints({2.0F, 1.0F, 0.0F}, {1.0F, 1.0F, 1.0F})}});
    CHECK_FALSE(hull.isMesh());
    CHECK(hull.boundsMin().x == doctest::Approx(1.0F));
    CHECK(hull.boundsMax().y == doctest::Approx(2.0F));

    physics::World world = makeWorld();
    add(world, still(hull));
    CHECK(heightAt(world, 2.0, 0.0).value_or(0.0) == doctest::Approx(2.0));
    CHECK_FALSE(heightAt(world, 0.5, 0.0).has_value());

    // Scaled by (1, 3, 2) and turned a quarter about +Z: +Y becomes -X and +X becomes +Y.
    physics::BodyDesc turned = still(hull);
    const float half = std::sqrt(0.5F);
    turned.shape.scale = {1.0F, 3.0F, 2.0F};
    turned.shape.rotation = {0.0F, 0.0F, half, half};
    turned.shape.offset = {0.0F, 1.0F, 0.0F};
    turned.pose.position = {20.0, 0.0, 0.0};
    add(world, turned);
    CHECK(heightAt(world, 20.0 - 3.0, 1.9).value_or(0.0) == doctest::Approx(4.0));
    CHECK(heightAt(world, 20.0 - 5.9, 0.0).value_or(0.0) == doctest::Approx(4.0));
    CHECK_FALSE(heightAt(world, 20.0 + 0.1, 0.0).has_value());

    // The shape outlives the collider it came from.
    const auto temporary = [&world] {
        const physics::Collider floor = load(cook(grid(4.0F, 2)));
        CHECK(floor.isMesh());
        physics::BodyDesc desc = still(floor);
        desc.pose.position = {-20.0, 5.0, 0.0};
        add(world, desc);
    };
    temporary();
    CHECK(heightAt(world, -20.0, 0.5).value_or(0.0) == doctest::Approx(5.0));
}

TEST_CASE("bodies that share a hull take their own density") {
    const physics::Collider hull =
        hulls(std::array{physics::HullSource{.points = boxPoints({}, {0.5F, 0.5F, 0.5F})}});
    physics::World world = makeWorld({});
    const physics::BodyDesc light{
        .shape = {.type = physics::ShapeType::Collider, .collider = &hull},
        .linearVelocity = {2.0F, 0.0F, 0.0F},
        .surface = {.restitution = 1.0F},
        .density = 100.0F,
        .linearDamping = 0.0F};
    physics::BodyDesc heavy = light;
    heavy.pose.position = {3.0, 0.0, 0.0};
    heavy.linearVelocity = {};
    heavy.density = 300.0F;
    const auto a = add(world, light);
    const auto b = add(world, heavy);
    run(world, 120);
    // An elastic impact of masses 1 : 3.
    CHECK(world.bodyState(a).linearVelocity.x == doctest::Approx(-1.0F).epsilon(0.02));
    CHECK(world.bodyState(b).linearVelocity.x == doctest::Approx(1.0F).epsilon(0.02));
}

TEST_CASE("a mesh takes its surface per triangle, or the body's where a slot has none") {
    const std::array<std::optional<physics::Surface>, 2> slots{physics::Surface{.friction = 0.0F},
                                                               std::nullopt};
    const physics::Collider floor = load(cook(grid(40.0F, 8, 2), 2), slots);
    physics::World world = makeWorld();
    physics::BodyDesc ground = still(floor);
    ground.surface.friction = 1.0F;
    add(world, ground);
    const auto slide = [&world](double x) {
        return add(world, {.shape = {.halfExtents = {0.25F, 0.25F, 0.25F}},
                           .pose = {.position = {x, 0.26, -15.0}},
                           .linearVelocity = {0.0F, 0.0F, 4.0F},
                           .surface = {.friction = 1.0F},
                           .linearDamping = 0.0F});
    };
    const auto ice = slide(-10.0);
    const auto rough = slide(10.0);
    run(world, 120);
    CHECK(world.bodyState(ice).linearVelocity.z == doctest::Approx(4.0F).epsilon(0.01));
    CHECK(std::abs(world.bodyState(rough).linearVelocity.z) < 0.01F);
}

TEST_CASE("P-edge: bodies cross the interior edges of a flat mesh as if it were one box") {
    const physics::Collider floor = load(cook(grid(32.0F, 64)));
    // The largest vertical speed of a ball and a box that cross the floor at 5 m/s, slightly off
    // the grid's directions.
    const auto roughest = [](const physics::BodyDesc& ground) {
        physics::World world = makeWorld();
        add(world, ground);
        const auto cross = [&world](const physics::ShapeDesc& shape, double x) {
            return add(world, {.shape = shape,
                               .pose = {.position = {x, 0.25, -12.0}},
                               .linearVelocity = {0.6F, 0.0F, 5.0F},
                               .surface = {.friction = 0.0F},
                               .linearDamping = 0.0F});
        };
        const std::array moving{cross({.type = physics::ShapeType::Sphere, .radius = 0.25F}, -5.0),
                                cross({.halfExtents = {0.25F, 0.25F, 0.25F}}, 5.0)};
        run(world, 30); // Settles on the contact margin.
        float worst = 0.0F;
        for (int i = 0; i < 210; ++i) {
            REQUIRE(world.step(kDt, {}).has_value());
            for (const physics::BodyId id : moving) {
                worst = std::max(worst, std::abs(world.bodyState(id).linearVelocity.y));
            }
        }
        for (const physics::BodyId id : moving) {
            CHECK(world.bodyState(id).pose.position.z > 7.0);
            CHECK(world.bodyState(id).linearVelocity.z == doctest::Approx(5.0F).epsilon(1e-3));
        }
        return worst;
    };
    const float mesh = roughest(still(floor));
    const float box = roughest({.shape = {.halfExtents = {16.0F, 0.5F, 16.0F}},
                                .motion = physics::Motion::Static,
                                .pose = {.position = {0.0, -0.5, 0.0}}});
    MESSAGE("vertical speed on the mesh ", mesh, " m/s, on the box ", box, " m/s");
    // Jolt accepts contact normals within one degree of the face, so 5 m/s may turn into
    // 5 sin(1°) m/s. Without internal edge removal this scene reaches 0.13 m/s.
    CHECK(mesh < 0.087F);
    CHECK(box < 1e-3F);
}

TEST_CASE("P-ccd: a swept ball never passes a thin mesh wall that discrete steps miss") {
    // A 5 cm wall: two sheets facing outwards.
    Triangles wall;
    const auto quad = [&wall](const std::array<Vec3, 4>& c) {
        for (const std::size_t i : {0U, 1U, 2U, 0U, 2U, 3U}) {
            wall.indices.push_back(static_cast<std::uint32_t>(wall.vertices.size()));
            wall.vertices.push_back(c.at(i));
        }
        wall.slots.insert(wall.slots.end(), {0U, 0U});
    };
    constexpr float kHalf = 10.0F;
    quad({{{-kHalf, -kHalf, 0.025F},
           {kHalf, -kHalf, 0.025F},
           {kHalf, kHalf, 0.025F},
           {-kHalf, kHalf, 0.025F}}});
    quad({{{-kHalf, -kHalf, -0.025F},
           {-kHalf, kHalf, -0.025F},
           {kHalf, kHalf, -0.025F},
           {kHalf, -kHalf, -0.025F}}});
    const physics::Collider collider = load(cook(wall));
    const auto passed = [&collider](physics::Sweep sweep) {
        int count = 0;
        for (int i = 0; i < 64; ++i) {
            physics::World world = makeWorld({});
            add(world, still(collider));
            const float angle = static_cast<float>(i % 8) * 0.15F; // Off the wall's normal.
            const auto id = add(
                world, {.shape = {.type = physics::ShapeType::Sphere, .radius = 0.1F},
                        .pose = {.position = {0.0, 0.0, 3.0 + (0.1 * (i / 8.0))}},
                        .linearVelocity = {50.0F * std::sin(angle), 0.0F, -50.0F * std::cos(angle)},
                        .sweep = sweep});
            run(world, 20);
            count += world.bodyState(id).pose.position.z < 0.0 ? 1 : 0;
        }
        return count;
    };
    CHECK(passed(physics::Sweep::Linear) == 0);
    CHECK(passed(physics::Sweep::Discrete) > 0);
}

TEST_CASE("a compound collides with each of its hulls and spins about their common center") {
    // A dumbbell: two boxes 2 m apart, the second twice as wide along Z.
    const std::array sources{
        physics::HullSource{.points = boxPoints({-1.0F, 0.0F, 0.0F}, {0.25F, 0.25F, 0.25F})},
        physics::HullSource{.points = boxPoints({1.0F, 0.0F, 0.0F}, {0.25F, 0.25F, 0.5F})}};
    const physics::Collider dumbbell = hulls(sources);
    constexpr std::uint64_t kDumbbell = 1;
    physics::World world = makeWorld();
    add(world, {.shape = {.halfExtents = {20.0F, 0.5F, 20.0F}},
                .motion = physics::Motion::Static,
                .pose = {.position = {0.0, -0.5, 0.0}}});
    const auto id =
        add(world, {.shape = {.type = physics::ShapeType::Collider, .collider = &dumbbell},
                    .pose = {.position = {0.0, 1.0, 0.0}},
                    .user = kDumbbell});
    run(world, 180);
    const physics::Pose pose = world.bodyState(id).pose;
    CHECK(pose.position.y == doctest::Approx(0.25).epsilon(0.05));
    CHECK(heightAt(world, pose.position.x - 1.0, pose.position.z).value_or(0.0) ==
          doctest::Approx(0.5).epsilon(0.05));
    CHECK(heightAt(world, pose.position.x, pose.position.z).value_or(1.0) ==
          doctest::Approx(0.0)); // The gap between the hulls.
    // A triangle mesh query never reports another mesh, and finds the dumbbell.
    const physics::Collider sheet = load(cook(grid(4.0F, 2)));
    physics::BodyDesc other = still(sheet);
    other.pose.position = {0.0, 0.15, 0.0};
    other.user = 2;
    add(world, other);
    std::array<std::uint64_t, 2> found{};
    const auto total = world.overlapShape(other.shape, {.position = {0.0, 0.15, 0.0}}, 1e-3F,
                                          {.ignore = std::array{other.user}}, found);
    CHECK(total.value_or(0) == 1);
    CHECK(found[0] == kDumbbell);
}
