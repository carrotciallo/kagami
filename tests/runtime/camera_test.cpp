// SPDX-License-Identifier: Apache-2.0
// Virtual cameras and rigs (docs/gameplay.md §7), with the gate P-camera.
#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/math.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

World makeWorld(Registry registry = {}) {
    auto created = World::create(std::move(registry));
    INFO((created ? std::string{} : created.error().message));
    REQUIRE(created.has_value());
    created->setJournaling(true);
    return std::move(*created);
}

Entity spawn(World& world, const SpawnEntity& command) {
    const auto spawned = world.apply(command);
    INFO((spawned ? std::string{} : spawned.error().message));
    REQUIRE(spawned.has_value());
    return spawned.value_or(CommandResult{}).entity;
}

void run(World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        world.tick();
    }
}

double distance(const Vec3d& a, const Vec3d& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

const CameraView& viewOf(const World& world) {
    return world.registry().resource<CameraView>();
}

bool samePlace(const Camera& a, const Camera& b) {
    return a.position == b.position && a.rotation == b.rotation;
}

/// The direction from the camera to `point` against where the camera looks, as a cosine.
double aim(const Camera& camera, const Vec3d& point) {
    return dot(rotate(camera.rotation, Vec3{0.0F, 0.0F, -1.0F}),
               normalize(toCameraRelative(point, camera.position)));
}

SpawnEntity wall(const Vec3d& position, const Vec3& halfExtents) {
    return {.rigidBody = RigidBody{.motion = MotionType::Static, .halfExtents = halfExtents},
            .transform = {.position = position}};
}

} // namespace

TEST_CASE("the active camera of the highest priority is the view; changes blend or cut") {
    World world = makeWorld();
    REQUIRE(world.apply(SetCamera{.camera = {.position = {9.0, 9.0, 9.0}}}));
    run(world, 3);
    CHECK(world.camera().position == Vec3d{9.0, 9.0, 9.0}); // No VirtualCamera: as set.
    CHECK(viewOf(world).cuts == 0);

    const Entity a = spawn(world, {.virtualCamera = VirtualCamera{.blendSeconds = 0.5F},
                                   .transform = {.position = {0.0, 1.0, 4.0}}});
    const Entity b = spawn(world, {.virtualCamera = VirtualCamera{.priority = 0},
                                   .transform = {.position = {0.0, 1.0, 9.0}}});
    world.tick();
    CHECK(viewOf(world).entity == a); // The lowest index among equals.
    CHECK(viewOf(world).cuts == 1);   // The first view of a world has nothing to blend from.
    CHECK(world.camera().position == Vec3d{0.0, 1.0, 4.0});
    CHECK(world.renderCamera().position == world.camera().position);

    REQUIRE(world.apply(SetVirtualCamera{
        .entity = b,
        .camera = {.priority = 1, .blendSeconds = 0.5F, .verticalFov = 0.5F, .fNumber = 2.0F}}));
    std::vector<double> path;
    for (int i = 0; i < 30; ++i) {
        world.tick();
        path.push_back(world.camera().position.z);
    }
    CHECK(viewOf(world).entity == b);
    CHECK(viewOf(world).cuts == 1);
    CHECK(std::ranges::is_sorted(path));
    CHECK(path.front() > 4.0);
    CHECK(path.front() < 4.1); // A smooth step starts slowly.
    CHECK(path[14] == doctest::Approx(6.5).epsilon(1e-6));
    CHECK(path.back() == 9.0);
    CHECK(world.camera().verticalFov == 0.5F);
    CHECK(world.camera().fNumber == 2.0F);

    // Two orthographic views blend; to and from a perspective one the projection changes at once.
    const Entity c = spawn(
        world, {.virtualCamera =
                    VirtualCamera{.priority = 9, .blendSeconds = 0.5F, .orthographicHeight = 4.0F},
                .transform = {.position = {0.0, 1.0, 9.0}}});
    world.tick();
    CHECK(world.camera().orthographicHeight == 4.0F);
    run(world, 40);
    const Entity d = spawn(
        world, {.virtualCamera =
                    VirtualCamera{.priority = 10, .blendSeconds = 0.5F, .orthographicHeight = 8.0F},
                .transform = {.position = {0.0, 1.0, 9.0}}});
    run(world, 15);
    CHECK(world.camera().orthographicHeight == doctest::Approx(6.0));
    REQUIRE(world.apply(RemoveEntity{.entity = d}));
    REQUIRE(world.apply(RemoveEntity{.entity = c}));
    run(world, 40);
    CHECK(viewOf(world).entity == b);
    CHECK(world.camera().orthographicHeight == 0.0F);
    CHECK(viewOf(world).cuts == 1);

    // Interrupted half way, the blend back starts from what is seen.
    REQUIRE(world.apply(SetVirtualCamera{.entity = b, .camera = {.active = 0}}));
    run(world, 15);
    const double half = world.camera().position.z;
    CHECK(half == doctest::Approx(6.5).epsilon(1e-6));
    REQUIRE(world.apply(
        SetVirtualCamera{.entity = b, .camera = {.priority = 1, .blendSeconds = 0.5F}}));
    world.tick();
    CHECK(std::abs(world.camera().position.z - half) < 0.1);

    REQUIRE(world.apply(
        SetVirtualCamera{.entity = a, .camera = {.priority = 2, .blendSeconds = 0.0F}}));
    world.tick();
    CHECK(world.camera().position.z == 4.0);
    CHECK(viewOf(world).cuts == 2);

    // A teleport of the view is a cut, its removal blends to the next one.
    REQUIRE(world.apply(SetTransform{.entity = a, .transform = {.position = {0.0, 1.0, -4.0}}}));
    world.tick();
    CHECK(viewOf(world).cuts == 3);
    CHECK(world.renderCamera().position.z == -4.0);
    REQUIRE(world.apply(RemoveEntity{.entity = a}));
    CHECK_FALSE(viewOf(world).entity.isValid());
    world.tick();
    CHECK(viewOf(world).entity == b);
    CHECK(viewOf(world).cuts == 3);
    REQUIRE(world.apply(RemoveEntity{.entity = b}));
    world.tick();
    CHECK_FALSE(viewOf(world).entity.isValid());
}

TEST_CASE("a blend between two close focuses stays in reach of the lens") {
    World world = makeWorld();
    const VirtualCamera macro{
        .blendSeconds = 0.0F, .focalLength = 0.05F, .fNumber = 2.0F, .focusDistance = 0.051F};
    const VirtualCamera tele{.priority = 1,
                             .blendSeconds = 0.5F,
                             .focalLength = 5.0F,
                             .fNumber = 2.0F,
                             .focusDistance = 5.1F};
    spawn(world, {.virtualCamera = macro});
    world.tick();
    spawn(world, {.virtualCamera = tele});
    run(world, 15);
    CHECK(world.camera().focalLength > 1.0F);
    CHECK(world.camera().focusDistance > world.camera().focalLength);
    CHECK(world.renderCamera().focusDistance > world.renderCamera().focalLength);
    CHECK(World::create(world.snapshot()).has_value()); // The camera of the blend is valid.
    run(world, 30);
    CHECK(world.camera().focusDistance == 5.1F);
}

TEST_CASE("the frame interpolates the view between ticks") {
    World world = makeWorld();
    const Entity target = spawn(world, {});
    spawn(world, {.virtualCamera = VirtualCamera{},
                  .cameraRig = CameraRig{.target = target, .positionHalfLife = 0.0F}});
    world.tick();
    const double before = world.camera().position.x;
    // Not a teleport: a script or an animation moves the target.
    constexpr std::string_view kStep = R"(function tick(self)
        kagami.set(self, "Transform", {position = {1, 0, 0}})
    end)";
    REQUIRE(world.apply(SetScript{.name = "step", .source = std::string(kStep)}));
    Script script;
    std::ranges::copy(std::string_view("step"), script.name.begin());
    const Entity mover = spawn(world, {.script = script, .scriptState = ScriptState{}});
    auto rig = *world.registry().get<CameraRig>(Entity{viewOf(world).entity});
    rig.target = mover;
    REQUIRE(world.apply(SetCameraRig{.entity = viewOf(world).entity, .rig = rig}));
    constexpr std::uint64_t kTick = 1'000'000'000 / World::kTicksPerSecond;
    REQUIRE(world.advance(kTick + (kTick / 2) + 1) == 1);
    CHECK(world.camera().position.x == doctest::Approx(before + 1.0));
    CHECK(world.renderCamera().position.x ==
          doctest::Approx(before + world.interpolationAlpha()).epsilon(1e-3));
}

TEST_CASE("rigs place the camera about their target") {
    World world = makeWorld();
    const Quat quarter = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * kPi); // Faces -X.
    const Entity target =
        spawn(world, {.transform = {.position = {10.0, 0.0, 0.0}, .rotation = quarter}});
    const Entity camera = spawn(world, {.virtualCamera = VirtualCamera{},
                                        .cameraRig = CameraRig{.target = target,
                                                               .offset = {0.0F, 2.0F, 5.0F},
                                                               .lookOffset = {0.0F, 1.0F, 0.0F}}});
    world.tick(); // The first one places it at once.
    CHECK(distance(world.camera().position, {15.0, 2.0, 0.0}) < 1e-5);
    CHECK(aim(world.camera(), {10.0, 1.0, 0.0}) == doctest::Approx(1.0));

    const CameraRig orbit{.target = target,
                          .kind = CameraRigKind::Orbit,
                          .lookOffset = {},
                          .yaw = 0.5F * kPi,
                          .pitch = kPi / 6.0F,
                          .distance = 4.0F};
    REQUIRE(world.apply(SetCameraRig{.entity = camera, .rig = orbit}));
    world.tick();
    CHECK(distance(world.camera().position, {10.0 + (4.0 * std::cos(kPiD / 6.0)), 2.0, 0.0}) <
          1e-5);
    CHECK(aim(world.camera(), {10.0, 0.0, 0.0}) == doctest::Approx(1.0));
    // Upright: the right of the camera is level.
    CHECK(std::abs(rotate(world.camera().rotation, Vec3{1.0F, 0.0F, 0.0F}).y) < 1e-6F);

    CameraRig diorama = orbit;
    diorama.kind = CameraRigKind::Diorama;
    diorama.boundsMin = {-3.0, 0.0, -3.0};
    diorama.boundsMax = {3.0, 0.0, 3.0};
    REQUIRE(world.apply(SetCameraRig{.entity = camera, .rig = diorama}));
    world.tick();
    CHECK(aim(world.camera(), {3.0, 0.0, 0.0}) == doctest::Approx(1.0));

    // Without its target it stays.
    const Vec3d place = world.camera().position;
    REQUIRE(world.apply(RemoveEntity{.entity = target}));
    CHECK_FALSE(world.registry().get<CameraRig>(camera)->target.isValid());
    run(world, 5);
    CHECK(world.camera().position == place);
}

TEST_CASE("a rig follows with its half-life, and a teleport of the target cuts") {
    World world = makeWorld();
    REQUIRE(world.apply(SetScript{.name = "jump", .source = R"(function tick(self)
        kagami.set(self, "Transform", {position = {8, 0, 0}})
    end)"}));
    const Entity target = spawn(world, {});
    const Entity camera =
        spawn(world, {.virtualCamera = VirtualCamera{},
                      .cameraRig = CameraRig{.target = target, .positionHalfLife = 0.1F}});
    world.tick();
    CHECK(viewOf(world).cuts == 1);
    Script script;
    std::ranges::copy(std::string_view("jump"), script.name.begin());
    const Entity mover = spawn(world, {.script = script, .scriptState = ScriptState{}});
    CameraRig rig = *world.registry().get<CameraRig>(camera);
    rig.target = mover;
    REQUIRE(world.apply(SetCameraRig{.entity = camera, .rig = rig}));
    run(world, World::kTicksPerSecond / 10);
    CHECK(world.camera().position.x == doctest::Approx(4.0).epsilon(1e-4)); // Half of the way.
    CHECK(viewOf(world).cuts == 1);
    REQUIRE(
        world.apply(SetTransform{.entity = mover, .transform = {.position = {50.0, 0.0, 0.0}}}));
    REQUIRE(world.apply(SetScript{.name = "jump", .source = "function tick(self) end"}));
    world.tick();
    CHECK(world.camera().position.x == 50.0);
    CHECK(viewOf(world).cuts == 2);
}

TEST_CASE("a script turns its camera and switches the view") {
    World world = makeWorld();
    REQUIRE(world.apply(SetScript{.name = "view", .source = R"(function tick(self)
        local rig = kagami.get(self, "CameraRig")
        kagami.set(self, "CameraRig", {yaw = rig.yaw + 0.1})
        kagami.set(self, "VirtualCamera", {priority = 2, blendSeconds = 0})
    end)"}));
    Script script;
    std::ranges::copy(std::string_view("view"), script.name.begin());
    spawn(world, {.virtualCamera = VirtualCamera{.priority = 1}});
    const Entity target = spawn(world, {});
    const Entity camera = spawn(world, {.script = script,
                                        .scriptState = ScriptState{},
                                        .virtualCamera = VirtualCamera{},
                                        .cameraRig = CameraRig{.target = target,
                                                               .kind = CameraRigKind::Orbit,
                                                               .pitch = 0.0F,
                                                               .positionHalfLife = 0.0F}});
    run(world, 10);
    CHECK(world.scriptErrors().empty());
    CHECK(viewOf(world).entity == camera);
    CHECK(world.camera().position.x == doctest::Approx(5.0 * std::sin(1.0)));
}

TEST_CASE("P-camera: no wall comes between a rig and its target, at any render rate") {
    const auto room = [] {
        World world = makeWorld();
        spawn(world, wall({0.0, -0.5, 0.0}, {30.0F, 0.5F, 30.0F}));
        spawn(world, wall({0.0, 2.0, 3.0}, {4.0F, 2.0F, 0.1F}));
        spawn(world, wall({4.0, 2.0, 0.0}, {0.1F, 2.0F, 3.0F}));
        const Entity walker =
            spawn(world, {.character = Character{}, .transform = {.position = {-6.0, 1.0, 0.0}}});
        REQUIRE(world.apply(
            SetCharacterInput{.entity = walker, .input = {.velocity = {2.0F, 0.0F, 0.0F}}}));
        spawn(world, {.virtualCamera = VirtualCamera{},
                      .cameraRig = CameraRig{.target = walker,
                                             .kind = CameraRigKind::Orbit,
                                             .lookOffset = {0.0F, 0.6F, 0.0F},
                                             .pitch = 0.2F,
                                             .distance = 6.0F}});
        return std::pair{std::move(world), walker};
    };
    auto [world, walker] = room();
    float nearest = 1.0F;
    for (int i = 0; i < 600; ++i) {
        world.tick();
        const CameraRig& rig = *world.registry().get<CameraRig>(viewOf(world).entity);
        nearest = std::min(nearest, rig.share);
        const Vec3d look = world.registry().get<Transform>(walker)->position + Vec3d{0.0, 0.6, 0.0};
        const Vec3 way = toCameraRelative(world.camera().position, look);
        const auto between = world.physicsWorld().castRay(
            look, normalize(way), static_cast<double>(length(way)), {.characters = false});
        REQUIRE(between.has_value());
        CHECK_FALSE(between->has_value());
    }
    CHECK(nearest < 0.6F); // The wall did stand in the way.
    const Camera settled = world.camera();
    world.tick();
    CHECK(samePlace(world.camera(), settled)); // To the last bit, for the history of the renderer.

    for (const std::uint64_t frame : {33'333'333ULL, 6'944'444ULL}) {
        World other = room().first;
        while (other.tickIndex() < world.tickIndex()) {
            other.advance(frame);
        }
        run(other, 5);
        CHECK(samePlace(other.camera(), settled));
    }
}

TEST_CASE("cameras in a scene are the view from the start") {
    const auto registry = parseSceneJson(R"({"schema_version": 23,
        "resources": {"Camera": {"position": [1, 2, 3]}, "CameraView": {"cuts": 7}},
        "entities": [
            {"id": 1, "components": {"Transform": {"position": [5, 0, 0]}}},
            {"id": 2, "components": {"Transform": {}, "VirtualCamera": {"ev100": 3},
                "CameraRig": {"target": 1, "kind": "Diorama", "lookOffset": [0, 0, 0], "pitch": 0,
                    "distance": 2, "boundsMin": [-9, 0, 0], "boundsMax": [9, 0, 0]}}}]})");
    INFO((registry ? std::string{} : registry.error().message));
    REQUIRE(registry.has_value());
    const World world = makeWorld(*registry);
    CHECK(distance(world.camera().position, {5.0, 0.0, 2.0}) < 1e-6);
    CHECK(world.camera().ev100 == 3.0F);
    CHECK(world.renderCamera().position == world.camera().position);
    CHECK(viewOf(world).cuts == 1);

    // As a level, placed about its own origin; as a prefab turned, with its box.
    constexpr Guid kStage{.high = 7, .low = 1};
    const test::ScratchDir directory{"camera"};
    test::CookOutput output(directory.path());
    output.add(kStage, cooked::AssetType::Scene, writeCookedScene(*registry), {});
    output.finish();
    const auto library = output.open();
    auto created = World::create(Registry{}, nullptr, library.get());
    REQUIRE(created.has_value());
    created->setJournaling(true);
    REQUIRE(created->apply(LoadLevel{.scene = kStage}));
    CHECK(distance(created->camera().position, {5.0, 0.0, 2.0}) < 1e-6);
    CHECK(viewOf(*created).cuts == 1);
    REQUIRE(
        created->apply(SpawnPrefab{.prefab = kStage,
                                   .position = {0.0, 0.0, 100.0},
                                   .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * kPi)}));
    CameraRig placed; // The last one is the new one.
    created->registry().each<const CameraRig>([&](Entity, const CameraRig& rig) { placed = rig; });
    CHECK(distance(placed.boundsMin, {0.0, 0.0, 91.0}) < 1e-5);
    CHECK(distance(placed.boundsMax, {0.0, 0.0, 109.0}) < 1e-5);
}

TEST_CASE("camera components are validated, and a session replays them") {
    World world = makeWorld();
    const Entity body = spawn(world, {.rigidBody = RigidBody{}});
    const Entity plain = spawn(world, {});
    CHECK_FALSE(world.apply(SpawnEntity{.rigidBody = RigidBody{}, .cameraRig = CameraRig{}}));
    CHECK_FALSE(world.apply(SetCameraRig{.entity = body, .rig = {}}));
    CHECK_FALSE(world.apply(SetCameraRig{.entity = plain, .rig = {.target = plain}}));
    CHECK_FALSE(world.apply(SetCameraRig{.entity = plain, .rig = {.pitch = 1.6F}}));
    CHECK_FALSE(world.apply(SetCameraRig{.entity = plain, .rig = {.positionHalfLife = -1.0F}}));
    CHECK_FALSE(world.apply(
        SetCameraRig{.entity = plain, .rig = {.boundsMin = {1.0, 0.0, 0.0}, .boundsMax = {}}}));
    CHECK_FALSE(world.apply(SetVirtualCamera{.entity = plain, .camera = {.active = 2}}));
    CHECK_FALSE(world.apply(SetVirtualCamera{.entity = plain, .camera = {.verticalFov = 4.0F}}));
    CHECK_FALSE(world.apply(SetVirtualCamera{.entity = plain, .camera = {.blendSeconds = -1.0F}}));

    Session session{.start = world.snapshot()};
    REQUIRE(world.apply(SetVirtualCamera{.entity = plain, .camera = {}}));
    REQUIRE(world.apply(SetCameraRig{.entity = plain, .rig = {.target = body}}));
    for (int i = 0; i < 60; ++i) {
        if (i == 20) {
            spawn(world, {.virtualCamera = VirtualCamera{.priority = 3, .blendSeconds = 0.4F},
                          .cameraRig = CameraRig{.target = body}});
        }
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const auto loaded = readSession(writeSession(session));
    REQUIRE(loaded.has_value());
    const std::vector<std::uint64_t> none;
    CHECK(World::replay(loaded->start, loaded->journal, session.hashes.size()).value_or(none) ==
          session.hashes);

    // A snapshot in the middle of a blend goes on with it.
    World again = [&] {
        auto created = World::create(world.snapshot());
        REQUIRE(created.has_value());
        return std::move(*created);
    }();
    world.tick();
    again.tick();
    CHECK(again.stateHash() == world.stateHash());
}

} // namespace kagami::runtime
