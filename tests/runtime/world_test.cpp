// SPDX-License-Identifier: Apache-2.0
// World command, transaction and replay tests (docs/prototype.md A6, A7).
#include "particle_step.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ostream>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::uint64_t kTickNs = 1'000'000'000ULL / World::kTicksPerSecond;

Registry baseScene() {
    Registry scene;
    scene.resource<Camera>() =
        Camera{.position = {0.0, 1.6, 4.0}, .verticalFov = 1.0F, .ev100 = 2.0F};
    return scene;
}

World make(Registry scene) {
    auto world = World::create(std::move(scene));
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

/// The light of `entity` (or a default one) with a new intensity.
SetLight dimmed(const World& world, Entity entity, float intensity) {
    const auto* current = world.registry().get<Light>(entity);
    Light light = current != nullptr ? *current : Light{};
    light.intensity = intensity;
    return {.entity = entity, .light = light};
}

SpawnEntity spinner(float rate) {
    return SpawnEntity{.name = "spinner",
                       .model = kagami::deriveGuid(kagami::Guid{}, "model"),
                       .spin = Spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = rate},
                       .transform = Transform{.position = {1.0, 0.5, -2.0}}};
}

SpawnEntity spotLight() {
    return SpawnEntity{.name = "spot",
                       .light = Light{.kind = LightKind::Spot,
                                      .intensity = 800.0F,
                                      .innerCone = 0.3F,
                                      .outerCone = 0.6F},
                       .transform = Transform{.position = {0.0, 2.5, 0.0}}};
}

} // namespace

TEST_CASE("commands validate at the boundary and leave state untouched on rejection") {
    World world = make(baseScene());
    const std::uint64_t before = world.stateHash();

    auto badScale = spinner(1.0F);
    badScale.transform.scale = Vec3{0.0F, 1.0F, 1.0F};
    CHECK_FALSE(world.apply(badScale).has_value());
    auto badQuat = spinner(1.0F);
    badQuat.transform.rotation = Quat{0.0F, 0.0F, 0.0F, 2.0F};
    CHECK_FALSE(world.apply(badQuat).has_value());
    CHECK_FALSE(world.apply(RemoveEntity{.entity = entityFromPacked(42)}).has_value());
    CHECK_FALSE(world.apply(dimmed(world, entityFromPacked(1), 5.0F)).has_value());
    CHECK_FALSE(world.apply(SetCamera{.camera = Camera{.verticalFov = 4.0F}}).has_value());
    CHECK(world.stateHash() == before);
    CHECK(world.journal().empty());

    const Entity spot = spawn(world, spotLight());
    CHECK(nameOf(world.registry(), spot) == "spot");
    CHECK_FALSE(world.apply(dimmed(world, spot, -1.0F)).has_value());
    SetLight negativeRadius = dimmed(world, spot, 800.0F);
    negativeRadius.light.radius = -0.1F;
    CHECK_FALSE(world.apply(negativeRadius).has_value());
    SetLight negativeDisk = dimmed(world, spot, 800.0F);
    negativeDisk.light.angularRadius = -0.1F;
    CHECK_FALSE(world.apply(negativeDisk).has_value());
    // IES profiles and gobos need a spot light; gobos an outer cone below 90 degrees.
    SetLight directionalProfile = dimmed(world, spot, 800.0F);
    directionalProfile.light.kind = LightKind::Directional;
    directionalProfile.light.ies = kagami::deriveGuid(kagami::Guid{}, "profile");
    CHECK_FALSE(world.apply(directionalProfile).has_value());
    SetLight wideGobo = dimmed(world, spot, 800.0F);
    wideGobo.light.gobo = kagami::deriveGuid(kagami::Guid{}, "gobo");
    wideGobo.light.outerCone = 1.6F;
    CHECK_FALSE(world.apply(wideGobo).has_value());
    REQUIRE(world.apply(dimmed(world, spot, 1600.0F)).has_value());
    const auto* light = world.registry().get<Light>(spot);
    REQUIRE(light != nullptr);
    CHECK(light->intensity == doctest::Approx(1600.0F));
    auto longName = spotLight();
    longName.name.assign(64, 'x');
    CHECK_FALSE(world.apply(longName).has_value());
    // At most one Sun light: a second one is rejected whether spawned or set.
    auto sun = spotLight();
    sun.light = Light{.kind = LightKind::Sun};
    const Entity first = spawn(world, sun);
    CHECK_FALSE(world.apply(sun).has_value());
    SetLight secondSun = dimmed(world, spot, 1600.0F);
    secondSun.light.kind = LightKind::Sun;
    CHECK_FALSE(world.apply(secondSun).has_value());
    REQUIRE(world.apply(dimmed(world, first, 10.0F)).has_value()); // The sun itself may change.
    REQUIRE(world.journal().size() == 4);
    // Outside a transaction every command is its own transaction.
    CHECK(world.journal()[0].transaction == 1);
    CHECK(world.journal()[1].transaction == 2);

    // Particle emitters: bounded count, positive life and sizes, unit colors and opacities.
    const auto emitter = [](runtime::ParticleEmitter e) {
        auto c = spotLight();
        c.light.reset();
        c.particleEmitter = e;
        return c;
    };
    CHECK_FALSE(world.apply(emitter({.rate = 5000.0F, .lifetime = 1.0F})).has_value());
    CHECK_FALSE(world.apply(emitter({.lifetime = 0.0F})).has_value());
    CHECK_FALSE(world.apply(emitter({.sizeStart = 0.0F})).has_value());
    CHECK_FALSE(world.apply(emitter({.colorEnd = {1.5F, 1.0F, 1.0F}})).has_value());
    CHECK_FALSE(world.apply(emitter({.coneAngle = 4.0F})).has_value());
    const Entity smoke = spawn(world, emitter({.rate = 50.0F, .opacityStart = 0.5F}));
    REQUIRE(world.registry().get<runtime::ParticleEmitter>(smoke) != nullptr);
    CHECK(world.registry().get<runtime::ParticleEmitter>(smoke)->rate == 50.0F);

    // Decals: unit colors and factors, an angle fade up to pi / 2, at most 64 per world.
    const auto decal = [](runtime::Decal d) {
        auto c = spotLight();
        c.light.reset();
        c.decal = d;
        return c;
    };
    CHECK_FALSE(world.apply(decal({.opacity = 1.5F})).has_value());
    CHECK_FALSE(world.apply(decal({.angleFade = 2.0F})).has_value());
    for (int i = 0; i < 64; ++i) {
        spawn(world, decal({.color = {0.2F, 0.4F, 0.6F}}));
    }
    CHECK_FALSE(world.apply(decal({})).has_value());

    // Fog volumes: a physical medium, at most 32 per world.
    const auto fogVolume = [](runtime::FogVolume v) {
        auto c = spotLight();
        c.light.reset();
        c.fogVolume = v;
        return c;
    };
    CHECK_FALSE(world.apply(fogVolume({.density = -0.1F})).has_value());
    CHECK_FALSE(world.apply(fogVolume({.g = 1.0F})).has_value());
    for (int i = 0; i < 32; ++i) {
        spawn(world, fogVolume({.density = 0.2F}));
    }
    CHECK_FALSE(world.apply(fogVolume({})).has_value());
}

TEST_CASE("A6: rollback restores the begin snapshot exactly; commit journals the batch") {
    World world = make(baseScene());
    const Entity spinning = spawn(world, spinner(1.0F));
    const Entity spot = spawn(world, spotLight());
    for (int i = 0; i < 10; ++i) {
        world.tick();
    }
    const std::uint64_t before = world.stateHash();
    const std::size_t journalBefore = world.journal().size();

    REQUIRE(world.begin().has_value());
    CHECK_FALSE(world.begin().has_value());
    CHECK_FALSE(world.ticking());
    CHECK(world.advance(kTickNs * 3) == 0); // Simulation pauses while a transaction is open.
    REQUIRE(
        world.apply(SetTransform{.entity = spinning, .transform = {.position = {5.0, 0.0, 0.0}}}));
    REQUIRE(world.apply(dimmed(world, spot, 10.0F)));
    REQUIRE(world.apply(RemoveEntity{.entity = spinning}));
    REQUIRE(world.apply(spinner(2.0F)));
    CHECK(world.stateHash() != before);
    REQUIRE(world.rollback().has_value());
    CHECK(world.stateHash() == before);
    CHECK(world.journal().size() == journalBefore);
    CHECK(world.registry().size() == 2U);
    CHECK_FALSE(world.rollback().has_value());

    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(dimmed(world, spot, 10.0F)));
    REQUIRE(world.apply(RemoveEntity{.entity = spinning}));
    REQUIRE(world.commit().has_value());
    CHECK_FALSE(world.registry().alive(spinning));
    REQUIRE(world.journal().size() == journalBefore + 2);
    CHECK(world.journal().back().tick == world.tickIndex());
    // Both commands of the committed transaction share its id, after the earlier ones.
    const auto& committed = world.journal();
    CHECK(committed[journalBefore].transaction == committed[journalBefore + 1].transaction);
    CHECK(committed[journalBefore].transaction > committed[journalBefore - 1].transaction);
    CHECK(world.ticking());
}

TEST_CASE("A7: journal replay reproduces every per-tick state hash") {
    World world = make(baseScene());
    const Snapshot initial = world.snapshot();
    Entity spinning;
    Entity spot;
    std::vector<std::uint64_t> live;
    for (std::uint64_t tick = 0; tick < 600; ++tick) {
        if (tick == 0) {
            spinning = spawn(world, spinner(1.3F));
            spot = spawn(world, spotLight());
        }
        if (tick == 120) {
            REQUIRE(world.begin().has_value());
            REQUIRE(world.apply(
                SetTransform{.entity = spinning, .transform = {.position = {0.0, 1.0, 0.0}}}));
            REQUIRE(world.apply(spinner(-0.7F)));
            REQUIRE(world.commit().has_value());
        }
        if (tick == 300) {
            REQUIRE(world.begin().has_value());
            REQUIRE(world.apply(RemoveEntity{.entity = spot}));
            REQUIRE(world.rollback().has_value());
            REQUIRE(world.apply(dimmed(world, spot, 50.0F)));
        }
        world.tick();
        live.push_back(world.stateHash());
    }
    // Three serial and three parallel replays (the schedule spreads systems over the jobs).
    auto jobs = kagami::JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    const std::vector<std::uint64_t> none;
    for (int run = 0; run < 3; ++run) {
        CHECK(World::replay(initial, world.journal(), live.size()).value_or(none) == live);
        CHECK(World::replay(initial, world.journal(), live.size(), jobs->get()).value_or(none) ==
              live);
    }
}

// Audit #96 A22: a spawned emitter must survive the session codec, or a replay from disk loses it.
TEST_CASE("a session file keeps the emitter of a spawned entity") {
    World world = make(baseScene());
    Session session{.start = world.snapshot()};
    SpawnEntity smoke = spotLight();
    smoke.light.reset();
    smoke.particleEmitter = runtime::ParticleEmitter{.rate = 45.0F, .opacityStart = 0.5F};
    smoke.decal = runtime::Decal{.opacity = 0.25F};
    smoke.fogVolume =
        runtime::FogVolume{.shape = runtime::FogVolumeShape::Ellipsoid, .density = 0.4F};
    smoke.flurry = runtime::Flurry{.count = 12};
    spawn(world, smoke);
    for (int i = 0; i < 3; ++i) {
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    REQUIRE(read->journal.size() == 1);
    const auto* boxed = std::get_if<Box<SpawnEntity>>(&read->journal.front().command);
    REQUIRE(boxed != nullptr);
    const SpawnEntity& spawned = **boxed;
    CHECK(spawned.particleEmitter.has_value());
    const runtime::ParticleEmitter decoded =
        spawned.particleEmitter.value_or(runtime::ParticleEmitter{});
    CHECK(decoded.rate == 45.0F);
    CHECK(decoded.opacityStart == 0.5F);
    CHECK(spawned.decal.value_or(runtime::Decal{}).opacity == 0.25F);
    CHECK(spawned.fogVolume.value_or(runtime::FogVolume{}).density == 0.4F);
    CHECK(spawned.flurry.value_or(runtime::Flurry{}).count == 12);
    CHECK(spawned.fogVolume.value_or(runtime::FogVolume{}).shape ==
          runtime::FogVolumeShape::Ellipsoid);
    const std::vector<std::uint64_t> none;
    CHECK(World::replay(read->start, read->journal, session.hashes.size()).value_or(none) ==
          session.hashes);
}

TEST_CASE("spin advances by the fixed step and interpolation blends previous and current") {
    World world = make(baseScene());
    const Entity spinning = spawn(world, spinner(kPi)); // Half a turn per second.
    for (std::uint32_t i = 0; i < World::kTicksPerSecond; ++i) {
        world.tick();
    }
    const Quat q = world.registry().get<Transform>(spinning)->rotation;
    CHECK(std::abs(q.y) == doctest::Approx(1.0F).epsilon(1e-4));

    World half = make(baseScene());
    const Entity entity = spawn(half, spinner(kPi));
    CHECK(half.advance((kTickNs * 3) + (kTickNs / 2)) == 3);
    CHECK(half.interpolationAlpha() == doctest::Approx(0.5).epsilon(1e-6));
    const Quat mid = half.renderTransform(entity).rotation;
    // Halfway between ticks 2 and 3: 2.5 ticks of rotation = 2.5 * pi / 60 rad about +Y.
    CHECK(mid.y == doctest::Approx(std::sin(2.5F * kPi / 120.0F)).epsilon(1e-4));
    half.setPaused(true);
    CHECK(half.advance(kTickNs * 10) == 0);
    CHECK(half.renderTransform(entity).rotation ==
          half.registry().get<Transform>(entity)->rotation);
}

TEST_CASE("advance() calls back before each tick with the time from its end to now") {
    World world = make(baseScene());
    std::vector<std::uint64_t> ticks;
    std::vector<std::uint64_t> ages;
    const auto before = [&](std::uint64_t age) {
        ticks.push_back(world.tickIndex());
        ages.push_back(age);
    };
    CHECK(world.advance((kTickNs * 3) + (kTickNs / 2), before) == 3);
    CHECK(ticks == std::vector<std::uint64_t>{0, 1, 2});
    REQUIRE(ages.size() == 3);
    for (std::size_t i = 0; i < ages.size(); ++i) {
        const double expected = static_cast<double>(kTickNs) * (2.5 - static_cast<double>(i));
        CHECK(static_cast<double>(ages[i]) == doctest::Approx(expected).epsilon(1e-6));
    }
    world.setPaused(true);
    world.advance(kTickNs, before);
    CHECK(ages.size() == 3);
}

TEST_CASE("an animator advances with the ticks; a new clip or time does not interpolate") {
    World world = make(baseScene());
    Animator run{.speed = 1.5F};
    std::ranges::copy(std::string_view("run"), run.clip.begin());
    const auto spawned = world.apply(SpawnEntity{.name = "runner", .animator = run});
    REQUIRE(spawned.has_value());
    const Entity runner = spawned->entity;
    const auto now = [&] { return *world.registry().get<Animator>(runner); };
    world.tick();
    world.tick();
    CHECK(now().time == doctest::Approx(0.05));
    CHECK(now().previousTime == doctest::Approx(0.025));

    // Another speed keeps the interpolation; a seek or another clip starts afresh.
    Animator next = now();
    next.speed = -1.0F;
    next.previousTime = 7.0; // The simulation's field: ignored.
    REQUIRE(world.apply(SetAnimator{.entity = runner, .animator = next}).has_value());
    CHECK(now().previousTime == doctest::Approx(0.025));
    next.time = 1.0;
    REQUIRE(world.apply(SetAnimator{.entity = runner, .animator = next}).has_value());
    CHECK(now().previousTime == 1.0);
    world.tick();
    CHECK(now().time == doctest::Approx(1.0 - (1.0 / 60.0)));
    next = now();
    next.clip.front() = 'R';
    REQUIRE(world.apply(SetAnimator{.entity = runner, .animator = next}).has_value());
    CHECK(now().previousTime == now().time);

    // A rolled back transaction leaves no trace, and an entity without one gets one.
    const auto other = world.apply(SpawnEntity{.name = "statue"});
    REQUIRE(other.has_value());
    const std::uint64_t before = world.stateHash();
    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(SetAnimator{.entity = other->entity, .animator = run}).has_value());
    REQUIRE(world.apply(SetAnimator{.entity = runner, .animator = run}).has_value());
    CHECK(world.registry().get<Animator>(other->entity) != nullptr);
    REQUIRE(world.rollback().has_value());
    CHECK(world.stateHash() == before);

    next.speed = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(world.apply(SetAnimator{.entity = runner, .animator = next}).has_value());
    next.speed = 1.0F;
    next.time = std::numeric_limits<double>::infinity();
    CHECK_FALSE(world.apply(SetAnimator{.entity = runner, .animator = next}).has_value());
    CHECK_FALSE(world.apply(SetAnimator{.entity = Entity{}, .animator = run}).has_value());
}

TEST_CASE("a static entity renders its stored transform at every interpolation alpha") {
    // The renderer keys lighting history on the light's bytes, so a static light must not drift.
    World world = make(baseScene());
    SpawnEntity light = spotLight();
    light.transform.rotation = normalize(Quat{0.3F, -0.5F, 0.2F, 0.78F});
    const Entity entity = spawn(world, light);
    const Transform stored = *world.registry().get<Transform>(entity);
    for (std::uint64_t step = 1; step < 64; ++step) {
        world.advance((kTickNs * step) / 7);
        const Transform rendered = world.renderTransform(entity);
        CHECK(rendered.position == stored.position);
        CHECK(rendered.rotation == stored.rotation);
        CHECK(rendered.scale == stored.scale);
    }
}

TEST_CASE("replay skips journal entries the snapshot already holds, even within one tick") {
    auto created = World::create(Registry{});
    REQUIRE(created.has_value());
    World world = std::move(*created);
    world.setJournaling(true);
    REQUIRE(world.apply(SpawnEntity{.name = "before"}).has_value());
    const Snapshot start = world.snapshot();
    REQUIRE(world.apply(SpawnEntity{.name = "after"}).has_value()); // Same tick as the snapshot.
    std::vector<std::uint64_t> live;
    for (int i = 0; i < 3; ++i) {
        world.tick();
        live.push_back(world.stateHash());
    }
    REQUIRE(world.journal().size() == 2);
    const std::vector<std::uint64_t> none;
    CHECK(World::replay(start, world.journal(), live.size()).value_or(none) == live);
    const std::vector suffix(world.journal().begin() + 1, world.journal().end());
    CHECK(World::replay(start, suffix, live.size()).value_or(none) == live);
    const auto read = readSession(
        writeSession(Session{.start = start, .journal = world.journal(), .hashes = live}));
    REQUIRE(read.has_value());
    CHECK(read->journal.size() == 1);
    CHECK(World::replay(read->start, read->journal, live.size()).value_or(none) == live);
}

TEST_CASE("a session whose journal transactions run backwards is damaged") {
    auto created = World::create(Registry{});
    REQUIRE(created.has_value());
    World world = std::move(*created);
    world.setJournaling(true);
    REQUIRE(world.apply(SpawnEntity{.name = "a"}).has_value());
    REQUIRE(world.apply(SpawnEntity{.name = "b"}).has_value());
    std::vector<JournalEntry> journal = world.journal();
    REQUIRE(journal.size() == 2);
    const Session session{.start = Snapshot{}, .journal = journal};
    CHECK(readSession(writeSession(session)).has_value());
    std::swap(journal[0].transaction, journal[1].transaction);
    CHECK_FALSE(
        readSession(writeSession(Session{.start = Snapshot{}, .journal = journal})).has_value());
}

TEST_CASE("journaling is opt-in, transactions stay monotonic and JournalEntry stays small") {
    static_assert(sizeof(JournalEntry) <= 256, "large commands must stay boxed");
    auto created = World::create(Registry{});
    REQUIRE(created.has_value());
    World world = std::move(*created);
    CHECK_FALSE(world.journaling());
    CHECK(world.transactions() == 0);

    REQUIRE(world.apply(SetActionState{ActionState{.held = 1}}).has_value());
    CHECK(world.journal().empty());
    CHECK(world.transactions() == 1);

    // An empty transaction leaves transactions() unchanged.
    REQUIRE(world.begin().has_value());
    REQUIRE(world.commit().has_value());
    CHECK(world.transactions() == 1);

    // A non-empty transaction advances transactions() even with journaling off.
    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(SpawnEntity{.name = "quiet"}).has_value());
    REQUIRE(world.commit().has_value());
    CHECK(world.transactions() == 2);
    CHECK(world.journal().empty());

    // Opting in records subsequent commands with matching transaction ids.
    world.setJournaling(true);
    REQUIRE(world.apply(SetActionState{ActionState{.held = 2}}).has_value());
    REQUIRE(world.journal().size() == 1);
    CHECK(world.journal().back().transaction == 3);
    CHECK(world.transactions() == 3);
    world.clearJournal();
    CHECK(world.journal().empty());
}

namespace {

struct TestParticle {
    Vec3d position;
    Vec3 velocity;
    float age = 0.0F;
    float rotation = 0.0F;
};
struct TestEmitterState {
    std::vector<TestParticle> particles;
    Pcg32 random{1, 0x9E3779B97F4A7C15ULL};
    double carry = 0.0;
};

} // namespace

TEST_CASE("particle steps spawn only live births and bound their work") {
    const auto step = [](ParticleEmitter emitter, float dt, int steps = 1) {
        TestEmitterState state;
        const auto budget = static_cast<std::size_t>(std::ceil(emitter.rate * emitter.lifetime));
        for (int i = 0; i < steps; ++i) {
            stepEmitter(emitter, Transform{}, dt, state);
            CHECK(state.particles.size() <= budget);
            CHECK(state.carry >= 0.0);
            CHECK(state.carry < 1.0);
        }
        for (const TestParticle& p : state.particles) {
            CHECK(p.age >= 0.0F);
            CHECK(p.age < emitter.lifetime); // So the opacity ramp age / lifetime stays in [0, 1).
        }
        return state;
    };
    constexpr float kDt = 1.0F / 60.0F;
    // dt above the lifetime: of the 10 births due, only those of the last 5 ms are alive.
    CHECK(step(ParticleEmitter{.rate = 600.0F, .lifetime = 0.005F}, kDt).particles.size() == 3);
    // Fewer than one survivor per step on average: the mean holds, not zero. Every particle
    // dies within one step, so the per-step counts sum to the survivors, about 600 * 0.2.
    {
        const ParticleEmitter flicker{.rate = 20.0F, .lifetime = 0.01F};
        TestEmitterState state;
        std::size_t shown = 0;
        for (int i = 0; i < 600; ++i) {
            stepEmitter(flicker, Transform{}, kDt, state);
            shown += state.particles.size();
        }
        CHECK(shown >= 80);
        CHECK(shown <= 160);
    }
    // dt below and equal to the lifetime: every birth due lives.
    CHECK(step(ParticleEmitter{.rate = 600.0F, .lifetime = 1.0F}, kDt).particles.size() == 10);
    CHECK(step(ParticleEmitter{.rate = 600.0F, .lifetime = kDt}, kDt).particles.size() == 10);
    // Zero dt spawns nothing and carries nothing.
    const TestEmitterState still = step(ParticleEmitter{.rate = 600.0F, .lifetime = 1.0F}, 0.0F);
    CHECK(still.particles.empty());
    CHECK(still.carry == 0.0);
    // Saturation: the budget holds even when the births due dwarf it.
    CHECK(step(ParticleEmitter{.rate = 4096.0F, .lifetime = 1.0F}, 0.25F, 8).particles.size() ==
          4096);
    const ParticleEmitter burst{.rate = 1.0e9F, .lifetime = 4.0e-6F};
    CHECK(step(burst, 0.25F).particles.size() >= 3999); // About rate * lifetime = 4000.
}

} // namespace kagami::runtime
