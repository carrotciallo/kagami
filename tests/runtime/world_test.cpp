// SPDX-License-Identifier: Apache-2.0
// World command, transaction and replay tests (docs/prototype.md A6, A7).
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::uint64_t kTickNs = 1'000'000'000ULL / World::kTicksPerSecond;

SceneState baseScene() {
    SceneState scene;
    scene.camera = Camera{.position = {0.0, 1.6, 4.0}, .verticalFov = 1.0F, .ev100 = 2.0F};
    return scene;
}

SpawnEntity spinner(float rate) {
    return SpawnEntity{.name = "spinner",
                       .asset = 0U,
                       .spin = Spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = rate},
                       .transform = Transform{.position = {1.0, 0.5, -2.0}}};
}

SpawnEntity spotLight() {
    return SpawnEntity{.name = "spot",
                       .light = Light{.type = renderer::LightType::Spot,
                                      .intensity = 800.0F,
                                      .innerCone = 0.3F,
                                      .outerCone = 0.6F},
                       .transform = Transform{.position = {0.0, 2.5, 0.0}}};
}

} // namespace

TEST_CASE("commands validate at the boundary and leave state untouched on rejection") {
    World world(baseScene());
    const std::uint64_t before = world.stateHash();

    auto badScale = spinner(1.0F);
    badScale.transform.scale = Vec3{0.0F, 1.0F, 1.0F};
    CHECK_FALSE(world.apply(badScale).has_value());
    auto badQuat = spinner(1.0F);
    badQuat.transform.rotation = Quat{0.0F, 0.0F, 0.0F, 2.0F};
    CHECK_FALSE(world.apply(badQuat).has_value());
    CHECK_FALSE(world.apply(RemoveEntity{.id = 42}).has_value());
    CHECK_FALSE(world.apply(SetLight{.id = 1, .intensity = 5.0F}).has_value());
    CHECK_FALSE(world.apply(SetCamera{.camera = Camera{.verticalFov = 4.0F}}).has_value());
    CHECK(world.stateHash() == before);
    CHECK(world.journal().empty());

    const auto spawned = world.apply(spotLight());
    REQUIRE(spawned.has_value());
    CHECK(spawned->entity == 1U);
    CHECK_FALSE(world.apply(SetLight{.id = 1, .intensity = -1.0F}).has_value());
    REQUIRE(world.apply(SetLight{.id = 1, .intensity = 1600.0F}).has_value());
    const Entity* light = world.find(1);
    REQUIRE(light != nullptr);
    CHECK(light->light.value_or(Light{}).intensity == doctest::Approx(1600.0F));
    CHECK(world.journal().size() == 2);
}

TEST_CASE("A6: rollback restores the begin snapshot exactly; commit journals the batch") {
    World world(baseScene());
    REQUIRE(world.apply(spinner(1.0F)).has_value());
    REQUIRE(world.apply(spotLight()).has_value());
    for (int i = 0; i < 10; ++i) {
        world.tick();
    }
    const std::uint64_t before = world.stateHash();
    const std::size_t journalBefore = world.journal().size();

    REQUIRE(world.begin().has_value());
    CHECK_FALSE(world.begin().has_value());
    CHECK_FALSE(world.ticking());
    CHECK(world.advance(kTickNs * 3) == 0); // Simulation pauses while a transaction is open.
    REQUIRE(world.apply(SetTransform{.id = 1, .transform = {.position = {5.0, 0.0, 0.0}}}));
    REQUIRE(world.apply(SetLight{.id = 2, .intensity = 10.0F}));
    REQUIRE(world.apply(RemoveEntity{.id = 1}));
    REQUIRE(world.apply(spinner(2.0F)));
    CHECK(world.stateHash() != before);
    REQUIRE(world.rollback().has_value());
    CHECK(world.stateHash() == before);
    CHECK(world.journal().size() == journalBefore);
    CHECK(world.state().nextId == 3U);
    CHECK_FALSE(world.rollback().has_value());

    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(SetLight{.id = 2, .intensity = 10.0F}));
    REQUIRE(world.apply(RemoveEntity{.id = 1}));
    REQUIRE(world.commit().has_value());
    CHECK(world.find(1) == nullptr);
    REQUIRE(world.journal().size() == journalBefore + 2);
    CHECK(world.journal().back().tick == world.tickIndex());
    CHECK(world.ticking());
}

TEST_CASE("A7: journal replay reproduces every per-tick state hash") {
    const SceneState initial = baseScene();
    World world(initial);
    std::vector<std::uint64_t> live;
    for (std::uint64_t tick = 0; tick < 600; ++tick) {
        if (tick == 0) {
            REQUIRE(world.apply(spinner(1.3F)).has_value());
            REQUIRE(world.apply(spotLight()).has_value());
        }
        if (tick == 120) {
            REQUIRE(world.begin().has_value());
            REQUIRE(world.apply(SetTransform{.id = 1, .transform = {.position = {0.0, 1.0, 0.0}}}));
            REQUIRE(world.apply(spinner(-0.7F)));
            REQUIRE(world.commit().has_value());
        }
        if (tick == 300) {
            REQUIRE(world.begin().has_value());
            REQUIRE(world.apply(RemoveEntity{.id = 2}));
            REQUIRE(world.rollback().has_value());
            REQUIRE(world.apply(SetLight{.id = 2, .intensity = 50.0F}));
        }
        world.tick();
        live.push_back(world.stateHash());
    }
    for (int run = 0; run < 3; ++run) {
        CHECK(World::replay(initial, world.journal(), live.size()) == live);
    }
}

TEST_CASE("spin advances by the fixed step and interpolation blends previous and current") {
    World world(baseScene());
    REQUIRE(world.apply(spinner(kPi)).has_value()); // Half a turn per second.
    for (std::uint32_t i = 0; i < World::kTicksPerSecond; ++i) {
        world.tick();
    }
    const Quat q = world.find(1)->transform.rotation;
    CHECK(std::abs(q.y) == doctest::Approx(1.0F).epsilon(1e-4));

    World half(baseScene());
    REQUIRE(half.apply(spinner(kPi)).has_value());
    CHECK(half.advance((kTickNs * 3) + (kTickNs / 2)) == 3);
    CHECK(half.interpolationAlpha() == doctest::Approx(0.5).epsilon(1e-6));
    const Entity& entity = *half.find(1);
    const Quat mid = half.renderTransform(entity).rotation;
    // Halfway between ticks 2 and 3: 2.5 ticks of rotation = 2.5 * pi / 60 rad about +Y.
    CHECK(mid.y == doctest::Approx(std::sin(2.5F * kPi / 120.0F)).epsilon(1e-4));
    half.setPaused(true);
    CHECK(half.advance(kTickNs * 10) == 0);
    CHECK(half.renderTransform(entity).rotation == entity.transform.rotation);
}

} // namespace kagami::runtime
