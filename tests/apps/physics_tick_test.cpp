// SPDX-License-Identifier: Apache-2.0
#include "physics_tick.hpp"

#include <doctest/doctest.h>

#include <format>
#include <vector>

namespace kagami::app {
namespace {

void overflow(runtime::World& world) {
    // The 270 overlapping bodies exceed the default 32,768 contact constraints.
    for (int i = 0; i < 270; ++i) {
        const int z = i / 90;
        REQUIRE(world.apply(runtime::SpawnEntity{
            .name = std::format("crate{}", i),
            .rigidBody = runtime::RigidBody{},
            .transform = {.position = {(i % 9) * 0.01, ((i / 9) % 10) * 0.01, z * 0.01}}}));
    }
}

TEST_CASE("offline playback propagates the first physics overflow") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world);
    overflow(*world);
    unsigned rendered = 0;
    for (int i = 0; i < 3; ++i) {
        const auto ticked = tickChecked(*world);
        if (!ticked) {
            REQUIRE(world->physicsError());
            CHECK(ticked.error().message == world->physicsError().value_or(Error{}).message);
            break;
        }
        ++rendered;
    }
    CHECK(rendered == 0);
    CHECK(world->tickIndex() == 1);
    CHECK_FALSE(world->ticking());
}

TEST_CASE("the window's physics stop survives closing the menu") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world);
    overflow(*world);
    PhysicsStop stop;
    CHECK(stop.advance(*world, false, 16'666'667, {}));
    REQUIRE(world->physicsError());
    const auto message = world->physicsError().value_or(Error{}).message;
    CHECK(stop.stopped());
    CHECK_FALSE(stop.advance(*world, true, 16'666'667, {}));
    CHECK_FALSE(stop.advance(*world, false, 16'666'667, {}));
    CHECK(world->tickIndex() == 1);
    REQUIRE(world->physicsError());
    CHECK(world->physicsError().value_or(Error{}).message == message);

    // A new level replaces the bodies, but World retains the old diagnostic until a good tick.
    std::vector<runtime::Entity> crates;
    world->registry().each<const runtime::RigidBody>(
        [&](runtime::Entity entity, const runtime::RigidBody&) { crates.push_back(entity); });
    for (const auto entity : crates) {
        REQUIRE(world->apply(runtime::RemoveEntity{entity}));
    }
    REQUIRE(world->physicsError());
    stop.reset();
    CHECK_FALSE(stop.advance(*world, true, 16'666'667, {}));
    CHECK(world->tickIndex() == 1);
    CHECK_FALSE(stop.advance(*world, false, 16'666'667, {}));
    CHECK(world->tickIndex() == 2);
    CHECK_FALSE(world->physicsError());
    CHECK_FALSE(stop.stopped());
    world->setPaused(true);
    CHECK(tickChecked(*world));
    CHECK(world->tickIndex() == 3);
}

} // namespace
} // namespace kagami::app
