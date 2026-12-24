// SPDX-License-Identifier: Apache-2.0
// Rays, sweeps, overlaps and impulses (docs/physics.md §7.1; gate P-query of §9).
#include <kagami/core/binary_io.hpp>
#include <kagami/core/random.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Vec3;
using kagami::Vec3d;
using physics::QueryHit;

namespace {

/// Allocations through the global operator new of this program. Not counted in sanitizer builds:
/// their runtimes own operator new, and Jolt's stack-based containers go to the heap there.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): operator new has no other.
std::atomic<std::uint64_t> allocations{0};

} // namespace

#ifdef KAGAMI_COUNT_ALLOCATIONS
// NOLINTBEGIN(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): the replaced global
// allocator has nothing else to build on.
void* operator new(std::size_t size) {
    allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* block = std::malloc(std::max<std::size_t>(size, 1))) {
        return block;
    }
    throw std::bad_alloc();
}
void operator delete(void* block) noexcept {
    std::free(block);
}
void operator delete(void* block, std::size_t /*size*/) noexcept {
    std::free(block);
}
// NOLINTEND(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
#endif

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr Vec3 kDown{0.0F, -1.0F, 0.0F};

physics::World makeWorld(const Vec3& gravity = {0.0F, -9.81F, 0.0F}) {
    auto world = physics::World::create({.maxBodies = 1024, .gravity = gravity}, nullptr);
    REQUIRE(world.has_value());
    return std::move(*world);
}

physics::BodyId add(physics::World& world, const physics::BodyDesc& desc, physics::BodyId id = {}) {
    const auto added = world.addBody(desc, id);
    REQUIRE(added.has_value());
    return *added;
}

physics::BodyDesc box(std::uint64_t user, const Vec3d& center, const Vec3& half,
                      physics::Motion motion = physics::Motion::Static) {
    return {.shape = {.halfExtents = half},
            .motion = motion,
            .pose = {.position = center},
            .user = user};
}

physics::BodyDesc floorBody(std::uint64_t user) {
    return box(user, {0.0, -0.5, 0.0}, {20.0F, 0.5F, 20.0F});
}

/// A 2 m square of two triangles in the plane y = 0, facing up.
physics::Collider sheet() {
    constexpr std::array<Vec3, 4> kVertices{
        {{-1.0F, 0.0F, -1.0F}, {-1.0F, 0.0F, 1.0F}, {1.0F, 0.0F, 1.0F}, {1.0F, 0.0F, -1.0F}}};
    constexpr std::array<std::uint32_t, 6> kIndices{0, 1, 2, 0, 2, 3};
    constexpr std::array<std::uint32_t, 2> kSlots{};
    const auto cooked = physics::cookMeshCollider(kVertices, kIndices, kSlots, 1);
    REQUIRE(cooked.has_value());
    auto collider = physics::Collider::load(
        cooked->stream,
        std::array{std::optional(physics::Surface{.material = {.high = 7, .low = 9}})});
    REQUIRE(collider.has_value());
    return std::move(*collider);
}

/// A unit cube from (1, 0, 0) to (2, 1, 1): its center of mass is not its origin.
physics::Collider offCenterCube() {
    physics::HullSource source;
    for (std::uint32_t i = 0; i < 8; ++i) {
        source.points.push_back({(i & 1U) != 0 ? 2.0F : 1.0F, (i & 2U) != 0 ? 1.0F : 0.0F,
                                 (i & 4U) != 0 ? 1.0F : 0.0F});
    }
    const auto cooked = physics::cookHullCollider({&source, 1}, 1);
    REQUIRE(cooked.has_value());
    auto collider =
        physics::Collider::load(cooked->stream, std::array<std::optional<physics::Surface>, 1>{});
    REQUIRE(collider.has_value());
    return std::move(*collider);
}

QueryHit nearest(const kagami::Result<std::optional<QueryHit>>& hit) {
    REQUIRE(hit.has_value());
    REQUIRE(hit->has_value());
    return hit->value_or(QueryHit{});
}

std::vector<std::uint64_t> overlapping(const physics::World& world, const physics::ShapeDesc& shape,
                                       const physics::Pose& pose, float tolerance = 0.01F,
                                       const physics::QueryFilter& filter = {}) {
    std::vector<std::uint64_t> users(1024);
    const auto total = world.overlapShape(shape, pose, tolerance, filter, users);
    REQUIRE(total.has_value());
    REQUIRE(*total <= users.size());
    users.resize(*total);
    return users;
}

/// The queries of gate P-query and what they found.
struct Probe {
    physics::ShapeDesc shape;
    physics::Pose pose;
    Vec3 direction;
    float length = 0.0F;
};
struct Answers {
    std::vector<std::vector<QueryHit>> rays;
    std::vector<std::vector<QueryHit>> sweeps;
    std::vector<std::vector<std::uint64_t>> overlaps;
    friend bool operator==(const Answers&, const Answers&) = default;
};

float between(kagami::Pcg32& random, float low, float high) {
    return low + ((high - low) * random.nextFloat01());
}

Vec3 randomUnit(kagami::Pcg32& random) {
    for (;;) {
        const Vec3 v{between(random, -1.0F, 1.0F), between(random, -1.0F, 1.0F),
                     between(random, -1.0F, 1.0F)};
        const float length = std::sqrt((v.x * v.x) + (v.y * v.y) + (v.z * v.z));
        if (length > 0.1F && length <= 1.0F) {
            return {v.x / length, v.y / length, v.z / length};
        }
    }
}

kagami::Quat randomRotation(kagami::Pcg32& random) {
    const Vec3 axis = randomUnit(random);
    const float half = between(random, 0.0F, 3.0F);
    const float sine = std::sin(half);
    return {axis.x * sine, axis.y * sine, axis.z * sine, std::cos(half)};
}

physics::ShapeDesc randomPrimitive(kagami::Pcg32& random) {
    return {.type = std::array{physics::ShapeType::Box, physics::ShapeType::Sphere,
                               physics::ShapeType::Capsule}[random.nextBounded(3)],
            .halfExtents = {between(random, 0.1F, 1.0F), between(random, 0.1F, 1.0F),
                            between(random, 0.1F, 1.0F)},
            .radius = between(random, 0.1F, 0.6F),
            .halfHeight = between(random, 0.1F, 0.8F),
            .offset = {between(random, -0.5F, 0.5F), 0.0F, between(random, -0.5F, 0.5F)}};
}

std::vector<Probe> probes(const Vec3d& origin) {
    kagami::Pcg32 random(11, 3);
    std::vector<Probe> out;
    for (int i = 0; i < 200; ++i) {
        Probe probe{.shape = randomPrimitive(random),
                    .pose = {.position = {origin.x + between(random, -8.0F, 8.0F),
                                          origin.y + between(random, -1.0F, 6.0F),
                                          origin.z + between(random, -8.0F, 8.0F)},
                             .rotation = randomRotation(random)},
                    .direction = randomUnit(random),
                    .length = between(random, 0.0F, 20.0F)};
        if (i % 4 == 0) { // Along an axis, onto tops of the same height, and without a turn.
            probe.pose.rotation = {};
            probe.direction = kDown;
        }
        if (i % 25 == 0) {
            probe.length = 0.0F;
        }
        out.push_back(probe);
    }
    return out;
}

std::vector<QueryHit> trimmed(const kagami::Result<std::uint32_t>& total,
                              std::span<const QueryHit> hits) {
    REQUIRE(total.has_value());
    REQUIRE(*total <= hits.size());
    const auto found = hits.first(*total);
    return {found.begin(), found.end()};
}

Answers ask(const physics::World& world, std::span<const Probe> all) {
    Answers answers;
    std::vector<QueryHit> hits(1024);
    for (const Probe& probe : all) {
        const Vec3 way{probe.direction.x * probe.length, probe.direction.y * probe.length,
                       probe.direction.z * probe.length};
        answers.rays.push_back(trimmed(
            world.castRayAll(probe.pose.position, probe.direction, probe.length, {}, hits), hits));
        answers.sweeps.push_back(
            trimmed(world.castShapeAll(probe.shape, probe.pose, way, {}, hits), hits));
        answers.overlaps.push_back(overlapping(world, probe.shape, probe.pose));
        // The nearest one is the first of all.
        const auto first = [](const std::vector<QueryHit>& found) {
            return found.empty() ? std::nullopt : std::optional(found.front());
        };
        CHECK(world.castRay(probe.pose.position, probe.direction, probe.length)
                  .value_or(std::nullopt) == first(answers.rays.back()));
        CHECK(world.castShape(probe.shape, probe.pose, way).value_or(std::nullopt) ==
              first(answers.sweeps.back()));
    }
    return answers;
}

/// Bodies of every shape around `origin`, 27 of them boxes with tops at the same height.
std::vector<physics::BodyDesc> crowd(const Vec3d& origin, const physics::Collider& mesh,
                                     const physics::Collider& hull) {
    kagami::Pcg32 random(5, 1);
    std::vector<physics::BodyDesc> bodies;
    for (std::uint32_t i = 0; i < 160; ++i) {
        physics::BodyDesc body{.shape = randomPrimitive(random),
                               .motion = physics::Motion::Static,
                               .pose = {.position = {origin.x + between(random, -8.0F, 8.0F),
                                                     origin.y + between(random, 0.0F, 5.0F),
                                                     origin.z + between(random, -8.0F, 8.0F)},
                                        .rotation = randomRotation(random)},
                               // Not in the order of the bodies.
                               .user = 1000 - i};
        if (i % 6 == 0) {
            body = box(body.user,
                       {origin.x + between(random, -4.0F, 4.0F), origin.y + 0.25,
                        origin.z + between(random, -4.0F, 4.0F)},
                       {1.5F, 0.25F, 1.5F});
        } else if (i % 6 == 1) {
            body.shape = {.type = physics::ShapeType::Collider,
                          .collider = i % 4 == 1 ? &mesh : &hull,
                          .scale = {1.5F, 1.0F, 0.75F}};
        }
        bodies.push_back(body);
    }
    return bodies;
}

} // namespace

TEST_CASE("P-query: queries find what each body alone would give, in order") {
    const physics::Collider mesh = sheet();
    const physics::Collider hull = offCenterCube();
    for (const Vec3d origin : {Vec3d{}, Vec3d{100000.0, 0.0, -100000.0}}) {
        CAPTURE(origin.x);
        const std::vector<physics::BodyDesc> bodies = crowd(origin, mesh, hull);
        const std::vector<Probe> all = probes(origin);
        physics::World world = makeWorld();
        for (const physics::BodyDesc& body : bodies) {
            add(world, body);
        }
        const Answers together = ask(world, all);

        Answers alone{.rays = std::vector<std::vector<QueryHit>>(all.size()),
                      .sweeps = std::vector<std::vector<QueryHit>>(all.size()),
                      .overlaps = std::vector<std::vector<std::uint64_t>>(all.size())};
        for (std::uint32_t slot = 0; slot < bodies.size(); ++slot) {
            world.clear();
            add(world, bodies[slot], {.value = slot});
            const Answers one = ask(world, all);
            for (std::size_t i = 0; i < all.size(); ++i) {
                const auto append = [](auto& to, const auto& from) {
                    to.insert(to.end(), from.begin(), from.end());
                };
                append(alone.rays[i], one.rays[i]);
                append(alone.sweeps[i], one.sweeps[i]);
                append(alone.overlaps[i], one.overlaps[i]);
            }
        }
        const auto order = [](const QueryHit& a, const QueryHit& b) {
            return a.distance != b.distance ? a.distance < b.distance : a.user < b.user;
        };
        std::size_t rayHits = 0;
        std::size_t ties = 0;
        for (std::size_t i = 0; i < all.size(); ++i) {
            std::ranges::sort(alone.rays[i], order);
            std::ranges::sort(alone.sweeps[i], order);
            std::ranges::sort(alone.overlaps[i]);
            rayHits += alone.rays[i].size();
            const std::vector<QueryHit>& swept = alone.sweeps[i];
            if (swept.size() > 1 && swept[0].distance == swept[1].distance) {
                ++ties;
            }
        }
        CHECK(rayHits > 100);
        CHECK(ties > 10);
        CHECK(together.rays == alone.rays);
        CHECK(together.sweeps == alone.sweeps);
        CHECK(together.overlaps == alone.overlaps);
    }
}

TEST_CASE("P-query: a rebuilt world gives the same hits, and no query allocates") {
    const physics::Collider mesh = sheet();
    const physics::Collider hull = offCenterCube();
    std::vector<physics::BodyDesc> bodies = crowd({}, mesh, hull);
    bodies.push_back(floorBody(2000));
    for (std::size_t i = 0; i < bodies.size(); i += 2) {
        if (bodies[i].shape.collider != &mesh) {
            bodies[i].motion = physics::Motion::Dynamic;
        }
    }
    bodies.back().motion = physics::Motion::Static;
    const physics::CharacterDesc walker{.pose = {.position = {5.0, 3.0, 5.0}}, .user = 3000};
    const std::vector<Probe> all = probes({});

    physics::World world = makeWorld();
    std::vector<physics::BodyId> ids;
    ids.reserve(bodies.size());
    for (const physics::BodyDesc& body : bodies) {
        ids.push_back(add(world, body));
    }
    const auto character = world.addCharacter(walker);
    REQUIRE(character.has_value());
    const physics::BodyId inner = world.characterBody(*character);
    for (int tick = 0; tick < 90; ++tick) {
        REQUIRE(world.step(kDt, {}).has_value());
    }
    kagami::BinaryWriter saved;
    world.saveState(saved);
    const Answers before = ask(world, all);

    // Fresh trees, filled in another order.
    world.clear();
    for (std::size_t i = bodies.size(); i-- > 0;) {
        add(world, bodies[i], ids[i]);
    }
    REQUIRE(world.addCharacter(walker, *character, inner).has_value());
    REQUIRE(world.restoreState(saved.take()).has_value());
    CHECK(ask(world, all) == before);

    std::vector<QueryHit> hits(8);
    std::vector<std::uint64_t> users(8);
    const std::array<std::uint64_t, 2> ignore{1000, 999};
    const physics::QueryFilter filter{.sensors = true, .ignore = ignore};
    std::uint32_t found = 0;
    const std::uint64_t start = allocations.load();
    for (const Probe& probe : all) {
        const Vec3 way{probe.direction.x * probe.length, probe.direction.y * probe.length,
                       probe.direction.z * probe.length};
        found += world.castRayAll(probe.pose.position, probe.direction, probe.length, filter, hits)
                     .value_or(0);
        found += world.castShapeAll(probe.shape, probe.pose, way, filter, hits).value_or(0);
        found += world.overlapShape(probe.shape, probe.pose, 0.0F, filter, users).value_or(0);
    }
    CHECK(allocations.load() == start);
    CHECK(found > 500);
}

TEST_CASE("rays report distance, normal and surface, also 100 km from the origin") {
    for (const Vec3d origin : {Vec3d{}, Vec3d{100000.0, 0.0, -100000.0}}) {
        CAPTURE(origin.x);
        const auto at = [&](double x, double y) {
            return Vec3d{origin.x + x, origin.y + y, origin.z};
        };
        physics::World world = makeWorld();
        const physics::BodyId floor = add(world, box(1, at(0.0, -0.5), {50.0F, 0.5F, 50.0F}));
        physics::BodyDesc crate = box(2, at(2.0, 0.5), {0.5F, 0.5F, 0.5F});
        crate.surface.material = {.high = 1, .low = 2};
        add(world, crate);
        const QueryHit down = nearest(world.castRay(at(0.0, 5.0), kDown, 10.0));
        CHECK(down.user == 1);
        CHECK(down.body == floor);
        CHECK(down.distance == doctest::Approx(5.0).epsilon(1e-4));
        CHECK(down.position.y == doctest::Approx(origin.y).epsilon(1e-4));
        CHECK(down.normal.y == doctest::Approx(1.0F));
        CHECK(down.material == kagami::Guid{});
        const QueryHit onCrate = nearest(world.castRay(at(2.0, 5.0), kDown, 10.0));
        CHECK(onCrate.user == 2);
        CHECK(onCrate.position.y == doctest::Approx(origin.y + 1.0).epsilon(1e-4));
        CHECK(onCrate.material == crate.surface.material);
        CHECK(world.castRay(at(0.0, 5.0), {0.0F, 1.0F, 0.0F}, 10.0) == std::nullopt);
        // Out of reach, and inside.
        CHECK(world.castRay(at(0.0, 5.0), kDown, 4.9) == std::nullopt);
        CHECK(nearest(world.castRay(at(2.0, 0.6), kDown, 10.0)).distance == 0.0);
    }
}

TEST_CASE("both sides of a mesh are hit, with the normal of that side") {
    const physics::Collider mesh = sheet();
    physics::World world = makeWorld();
    add(world, {.shape = {.type = physics::ShapeType::Collider, .collider = &mesh},
                .motion = physics::Motion::Static,
                .user = 4});
    const physics::ShapeDesc ball{.type = physics::ShapeType::Sphere, .radius = 0.25F};
    for (const float side : {1.0F, -1.0F}) {
        CAPTURE(side);
        const Vec3d start{0.3, 2.0 * side, 0.1};
        const QueryHit ray = nearest(world.castRay(start, {0.0F, -side, 0.0F}, 5.0));
        CHECK(ray.distance == doctest::Approx(2.0));
        CHECK(ray.normal.y == doctest::Approx(side));
        CHECK(ray.material == kagami::Guid{.high = 7, .low = 9});
        const QueryHit sweep =
            nearest(world.castShape(ball, {.position = start}, {0.0F, -5.0F * side, 0.0F}));
        CHECK(sweep.distance == doctest::Approx(1.75).epsilon(1e-3));
        CHECK(sweep.normal.y == doctest::Approx(side));
        CHECK(sweep.position.y == doctest::Approx(0.0));
        CHECK(sweep.material == kagami::Guid{.high = 7, .low = 9});
    }
}

TEST_CASE("a sweep stops where the shape first touches") {
    physics::World world = makeWorld();
    add(world, floorBody(1));
    add(world, box(2, {3.0, 1.0, 0.0}, {0.5F, 1.0F, 1.0F}));
    const physics::ShapeDesc crate{.halfExtents = {0.5F, 0.5F, 0.5F}};
    const QueryHit down = nearest(world.castShape(crate, {.position = {0.0, 3.0, 0.0}}, //
                                                  {0.0F, -10.0F, 0.0F}));
    CHECK(down.user == 1);
    CHECK(down.distance == doctest::Approx(2.5).epsilon(1e-3));
    CHECK(down.normal.y == doctest::Approx(1.0F));
    // A capsule with its feet at the pose, like a character's.
    const physics::ShapeDesc capsule{.type = physics::ShapeType::Capsule,
                                     .radius = 0.3F,
                                     .halfHeight = 0.6F,
                                     .offset = {0.0F, 0.9F, 0.0F}};
    const QueryHit wall = nearest(world.castShape(capsule, {.position = {0.0, 0.05, 0.0}}, //
                                                  {4.0F, 0.0F, 0.0F}));
    CHECK(wall.user == 2);
    CHECK(wall.distance == doctest::Approx(2.2).epsilon(1e-3));
    CHECK(wall.normal.x == doctest::Approx(-1.0F));
    CHECK(world.castShape(capsule, {.position = {0.0, 0.05, 0.0}}, {2.0F, 0.0F, 0.0F}) ==
          std::nullopt);
    // It starts inside; the way out is up.
    const QueryHit inside = nearest(world.castShape(crate, {.position = {0.0, 0.4, 0.0}}, //
                                                    {1.0F, 0.0F, 0.0F}));
    CHECK(inside.distance == 0.0);
    CHECK(inside.normal.y == doctest::Approx(1.0F));
    CHECK(nearest(world.castShape(crate, {.position = {0.0, 0.4, 0.0}}, {})).user == 1);
    CHECK(world.castShape(crate, {.position = {0.0, 0.6, 0.0}}, {}) == std::nullopt);
}

TEST_CASE("overlaps respect the tolerance and the frame of the shape") {
    physics::World world = makeWorld();
    add(world, floorBody(1));
    add(world, box(3, {2.0, 0.5, 0.0}, {0.5F, 0.5F, 0.5F}));
    add(world, box(2, {2.8, 0.5, 0.0}, {0.5F, 0.5F, 0.5F}));
    using Users = std::vector<std::uint64_t>;
    // Resting on the floor touches it without going deeper than the tolerance.
    const physics::ShapeDesc crate{.halfExtents = {0.5F, 0.5F, 0.5F}};
    CHECK(overlapping(world, crate, {.position = {2.4, 0.5, 0.0}}) == Users{2, 3});
    CHECK(overlapping(world, crate, {.position = {-5.0, 0.5, 0.0}}).empty());
    CHECK(overlapping(world, crate, {.position = {-5.0, 0.2, 0.0}}) == Users{1});
    physics::ShapeDesc raised = crate;
    raised.offset = {0.0F, 2.0F, 0.0F};
    CHECK(overlapping(world, raised, {.position = {2.4, 0.5, 0.0}}).empty());
    CHECK(overlapping(world, raised, {.position = {2.4, -1.5, 0.0}}) == Users{2, 3});
    // The hull spans x from 1 to 2, or 2 to 4 with this scale.
    const physics::Collider hull = offCenterCube();
    physics::ShapeDesc cube{.type = physics::ShapeType::Collider, .collider = &hull};
    CHECK(overlapping(world, cube, {.position = {0.2, 0.1, 0.0}}) == Users{3});
    CHECK(overlapping(world, cube, {.position = {-0.6, 0.1, 0.0}}).empty());
    CHECK(overlapping(world, cube, {.position = {2.4, 0.1, 0.0}}).empty());
    cube.scale = {2.0F, 1.0F, 1.0F};
    CHECK(overlapping(world, cube, {.position = {0.6, 0.1, 0.0}}) == Users{2});
    // A quarter turn about Y: x from 1 to 2 becomes z from -1 to -2.
    cube.scale = {1.0F, 1.0F, 1.0F};
    const physics::Pose turned{.position = {2.0, 0.1, 1.7},
                               .rotation = {0.0F, 0.70710678F, 0.0F, 0.70710678F}};
    CHECK(overlapping(world, cube, turned) == Users{2, 3});
}

TEST_CASE("a filter chooses bodies, and a small buffer keeps the first") {
    physics::World world = makeWorld();
    add(world, floorBody(9));
    for (std::uint32_t i = 0; i < 4; ++i) {
        physics::BodyDesc shelf = box(8 - i, {0.0, 1.0 + i, 0.0}, {1.0F, 0.1F, 1.0F});
        shelf.collision.groups = 1U << i;
        shelf.role = i == 3 ? physics::Role::Sensor : physics::Role::Solid;
        add(world, shelf);
    }
    REQUIRE(world.addCharacter({.pose = {.position = {0.0, 5.0, 0.0}}, .user = 1}).has_value());
    const auto users = [&](const physics::QueryFilter& filter) {
        std::array<QueryHit, 8> hits;
        const auto total = world.castRayAll({0.0, 10.0, 0.0}, kDown, 20.0, filter, hits);
        std::vector<std::uint64_t> out;
        for (const QueryHit& hit : trimmed(total, hits)) {
            out.push_back(hit.user);
        }
        return out;
    };
    using Users = std::vector<std::uint64_t>;
    CHECK(users({}) == Users{1, 6, 7, 8, 9});
    CHECK(users({.sensors = true}) == Users{1, 5, 6, 7, 8, 9});
    CHECK(users({.characters = false}) == Users{6, 7, 8, 9});
    CHECK(users({.groups = 6}) == Users{6, 7});
    CHECK(users({.groups = 0}).empty());
    const std::array<std::uint64_t, 2> ignore{1, 7};
    CHECK(users({.ignore = ignore}) == Users{6, 8, 9});

    std::array<QueryHit, 2> two;
    CHECK(world.castRayAll({0.0, 10.0, 0.0}, kDown, 20.0, {}, two).value_or(0) == 5);
    CHECK((two[0].user == 1 && two[1].user == 6));
    CHECK(world.castRayAll({0.0, 10.0, 0.0}, kDown, 20.0, {}, {}).value_or(0) == 5);
    const physics::ShapeDesc column{.halfExtents = {0.5F, 5.0F, 0.5F}};
    std::array<std::uint64_t, 3> lowest{};
    CHECK(world.overlapShape(column, {.position = {0.0, 4.0, 0.0}}, 0.0F, {}, lowest).value_or(0) ==
          5);
    CHECK(lowest == std::array<std::uint64_t, 3>{1, 6, 7});
}

TEST_CASE("queries refuse shapes, poses and ways that are not valid") {
    const physics::World world = makeWorld();
    const physics::Collider mesh = sheet();
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();
    const Vec3 way{1.0F, 0.0F, 0.0F};
    const auto refused = [&](const physics::ShapeDesc& shape, const physics::Pose& pose) {
        return !world.overlapShape(shape, pose, 0.0F, {}, {}).has_value() &&
               !world.castShape(shape, pose, way).has_value();
    };
    CHECK_FALSE(refused({}, {}));
    CHECK(refused({.halfExtents = {-1.0F, 1.0F, 1.0F}}, {}));
    CHECK(refused({.type = physics::ShapeType::Sphere, .radius = 0.0F}, {}));
    CHECK(refused({.type = physics::ShapeType::Capsule, .halfHeight = kInf}, {}));
    CHECK(refused({.offset = {kNaN, 0.0F, 0.0F}}, {}));
    CHECK(refused({.rotation = {0.0F, 0.0F, 0.0F, 0.5F}}, {}));
    CHECK(refused({}, {.position = {std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0}}));
    CHECK(refused({}, {.rotation = {0.0F, 0.0F, 0.0F, 0.0F}}));
    const physics::ShapeDesc collider{.type = physics::ShapeType::Collider, .collider = &mesh};
    CHECK(world.overlapShape(collider, {}, 0.0F, {}, {}).has_value());
    CHECK_FALSE(world.castShape(collider, {}, way).has_value());
    CHECK_FALSE(world.castShape({}, {}, {kNaN, 0.0F, 0.0F}).has_value());
    CHECK_FALSE(world.castShape({}, {}, {kInf, 0.0F, 0.0F}).has_value());
    // What single precision or the broad phase cannot hold.
    CHECK(refused({}, {.position = {1e100, 0.0, 0.0}}));
    CHECK(refused({.offset = {1e20F, 0.0F, 0.0F}}, {}));
    CHECK_FALSE(world.castShape({}, {}, {1e20F, 0.0F, 0.0F}).has_value());
    CHECK_FALSE(world.castRay({1e100, 0.0, 0.0}, way, 1.0).has_value());
    CHECK_FALSE(world.castRay({}, way, 1e100).has_value());
    CHECK(world.castRay({}, way, physics::kMaxCoordinate).has_value());
    CHECK_FALSE(world.overlapShape({}, {}, kNaN, {}, {}).has_value());
    CHECK_FALSE(world.overlapShape({}, {}, -1.0F, {}, {}).has_value());
}

TEST_CASE("an impulse pushes and turns a dynamic body and wakes it") {
    physics::World world = makeWorld({});
    physics::BodyDesc crate = box(1, {}, {0.5F, 0.5F, 0.5F}, physics::Motion::Dynamic);
    crate.linearDamping = 0.0F;
    const physics::BodyId body = add(world, crate); // 1000 kg.
    for (int tick = 0; tick < 120; ++tick) {
        REQUIRE(world.step(kDt, {}).has_value()); // It falls asleep.
    }
    world.addImpulse(body, {2000.0F, 0.0F, 0.0F});
    REQUIRE(world.step(kDt, {}).has_value());
    CHECK(world.bodyState(body).linearVelocity.x == doctest::Approx(2.0F));
    CHECK(world.bodyState(body).angularVelocity.z == doctest::Approx(0.0F));
    const Vec3d center = world.bodyState(body).pose.position;
    world.addImpulse(body, {0.0F, 100.0F, 0.0F}, Vec3d{center.x + 0.5, center.y, center.z});
    CHECK(world.bodyState(body).linearVelocity.y == doctest::Approx(0.1F));
    CHECK(world.bodyState(body).angularVelocity.z > 0.1F);
}
