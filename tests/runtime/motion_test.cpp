// SPDX-License-Identifier: Apache-2.0
// Clip events, root motion and animation graphs in ticks (docs/gameplay.md §6), with the gates
// P-events, P-root, P-blend and P-state.
#include "animate.hpp"
#include "motion_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

using test::kLocomotion;
using test::kWalker;

std::unique_ptr<SimulationLibrary> openLibrary(const std::filesystem::path& directory) {
    test::CookOutput output(directory);
    test::addMotion(output);
    output.finish();
    return output.open();
}

Animator animatorOf(std::string_view clip, float speed = 1.0F) {
    Animator animator{.speed = speed, .rootMotion = 1};
    std::ranges::copy(clip, animator.clip.begin());
    return animator;
}

struct Fixture {
    test::ScratchDir directory{"motion"};
    std::unique_ptr<SimulationLibrary> library = openLibrary(directory.path());
    World world = [this] {
        auto created = World::create(Registry{}, nullptr, library.get());
        REQUIRE(created.has_value());
        created->setJournaling(true);
        return std::move(*created);
    }();

    Entity spawn(const SpawnEntity& command) {
        const auto spawned = world.apply(command);
        INFO((spawned ? std::string{} : spawned.error().message));
        REQUIRE(spawned.has_value());
        return spawned.value_or(CommandResult{}).entity;
    }

    void floor() {
        spawn({.rigidBody =
                   RigidBody{.motion = MotionType::Static, .halfExtents = {20.0F, 0.5F, 20.0F}},
               .transform = {.position = {0.0, -0.5, 0.0}}});
    }

    /// An entity with kWalker and a graph that runs `source` every tick.
    Entity actor(std::string source) {
        REQUIRE(world.apply(SetScript{.name = "actor", .source = std::move(source)}));
        Script script;
        std::ranges::copy(std::string_view("actor"), script.name.begin());
        return spawn({.name = "actor",
                      .model = kWalker,
                      .script = script,
                      .scriptState = ScriptState{},
                      .animationGraph = AnimationGraph{.graph = kLocomotion}});
    }

    void run(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.tick();
        }
    }

    [[nodiscard]] const Transform& transform(Entity entity) const {
        const auto* found = world.registry().get<Transform>(entity);
        REQUIRE(found != nullptr);
        return *found;
    }

    [[nodiscard]] const AnimationGraph& graph(Entity entity) const {
        const auto* found = world.registry().get<AnimationGraph>(entity);
        REQUIRE(found != nullptr);
        return *found;
    }

    [[nodiscard]] double value(Entity entity, std::size_t index) const {
        const auto* state = world.registry().get<ScriptState>(entity);
        REQUIRE(state != nullptr);
        return state->values.at(index);
    }

    /// The angle of the leg about X that a frame shows between the last two ticks.
    [[nodiscard]] double leg(Entity entity, double alpha) const {
        const animation::AnimationSet& set = *library->findAnimation(kWalker);
        std::vector<animation::ClipSample> samples;
        const auto unknown = graphSamples(*library->findMotionGraph(kLocomotion), graph(entity),
                                          set, alpha, samples);
        CHECK_FALSE(unknown.has_value());
        float sum = 0.0F;
        for (const animation::ClipSample& sample : samples) {
            sum += sample.weight;
        }
        CHECK(sum == doctest::Approx(1.0F));
        animation::Pose pose;
        set.blend(samples, pose);
        const auto& rows = pose.joints()[1].rows;
        return static_cast<double>(std::atan2(rows[2].y, rows[1].y));
    }
};

void checkNear(const Vec3d& a, const Vec3d& b, double tolerance) {
    CAPTURE(a.x);
    CAPTURE(a.y);
    CAPTURE(a.z);
    CHECK(std::abs(a.x - b.x) < tolerance);
    CHECK(std::abs(a.y - b.y) < tolerance);
    CHECK(std::abs(a.z - b.z) < tolerance);
}

TEST_CASE("simulation animation lookup keeps shared and unloaded bindings") {
    const test::ScratchDir directory{"animation-bindings"};
    test::CookOutput output(directory.path());
    test::addMotion(output);
    constexpr Guid kAlias{.high = 8, .low = 1};
    constexpr Guid kRigid{.high = 8, .low = 2};
    constexpr Guid kMesh{.high = 8, .low = 3};
    constexpr Guid kClips{.high = 7, .low = 3};
    constexpr Guid kUnknown{.high = 8, .low = 4};
    output.add(kMesh, cooked::AssetType::Mesh, {});
    output.add(kRigid, cooked::AssetType::Model, {}, std::array{kMesh});
    output.add(kAlias, cooked::AssetType::Model, {}, std::array{kMesh, kClips});
    output.finish();
    const auto library = output.open();
    CHECK(library->findAnimation(kWalker) == nullptr);
    CHECK(library->findAnimation(kAlias) == nullptr);
    CHECK(library->findAnimation(kRigid) == nullptr);
    CHECK(library->findAnimation(kUnknown) == nullptr);
    const auto loaded = library->animation(kAlias);
    REQUIRE(loaded.has_value());
    REQUIRE(*loaded != nullptr);
    CHECK(library->findAnimation(kAlias) == *loaded);
    CHECK(library->findAnimation(kWalker) == *loaded);
    CHECK(library->animation(kWalker).value() == *loaded);
    CHECK(library->animation(kRigid).value() == nullptr);
    CHECK_FALSE(library->animation(kUnknown).has_value());

    // Opening a new manifest resolves its own bindings without sharing residency.
    const auto fresh = output.open();
    CHECK(fresh->findAnimation(kAlias) == nullptr);
    CHECK(fresh->findAnimation(kWalker) == nullptr);
}

TEST_CASE_FIXTURE(Fixture, "P-root: a character walks as far as its clip and stops at a wall") {
    floor();
    const Entity walker =
        spawn({.model = kWalker, .character = Character{}, .animator = animatorOf("walk")});
    run(30); // It settles on the ground.
    const Vec3d start = transform(walker).position;
    run(120);
    checkNear(transform(walker).position - start, {0.0, 0.0, -2.8}, 0.028);

    spawn({.rigidBody = RigidBody{.motion = MotionType::Static, .halfExtents = {3.0F, 2.0F, 0.5F}},
           .transform = {.position = {0.0, 2.0, -6.0}}});
    run(300);
    const double radius = static_cast<double>(Character{}.radius);
    CHECK(transform(walker).position.z == doctest::Approx(-5.5 + radius).epsilon(0.02));
}

TEST_CASE_FIXTURE(Fixture, "P-root: a character walks where its input faces") {
    floor();
    const Entity walker =
        spawn({.model = kWalker, .character = Character{}, .animator = animatorOf("walk")});
    REQUIRE(world
                .apply(SetCharacterInput{
                    .entity = walker,
                    .input = {.velocity = {0.0F, 0.0F, 9.0F}, .facing = {0.6F, 0.0F, 0.8F}}})
                .has_value());
    run(30);
    const Vec3d start = transform(walker).position;
    run(120);
    checkNear(transform(walker).position - start, {0.6 * 2.8, 0.0, 0.8 * 2.8}, 0.028);
    const Vec3 forward = rotate(transform(walker).rotation, {0.0F, 0.0F, -1.0F});
    CHECK(length(forward - Vec3{0.6F, 0.0F, 0.8F}) < 0.001F);

    // The square of this facing is 0 in a float.
    REQUIRE(
        world.apply(SetCharacterInput{.entity = walker, .input = {.facing = {1e-30F, 0.0F, 0.0F}}})
            .has_value());
    const Vec3d turn = transform(walker).position;
    run(60);
    checkNear(transform(walker).position - turn, {1.4, 0.0, 0.0}, 0.028);
}

TEST_CASE_FIXTURE(Fixture, "P-root: a character turns as far as its clip") {
    floor();
    const Entity walker =
        spawn({.model = kWalker, .character = Character{}, .animator = animatorOf("turn", 0.5F)});
    run(120);
    const Vec3 forward = rotate(transform(walker).rotation, {0.0F, 0.0F, -1.0F});
    CHECK(length(forward - Vec3{-1.0F, 0.0F, 0.0F}) < 0.01F);
}

TEST_CASE_FIXTURE(Fixture, "P-root: what no solver moves is placed, and dynamic bodies ignore it") {
    const float quarter = std::numbers::pi_v<float> / 2.0F;
    const Transform turned{.position = {5.0, 1.0, 0.0},
                           .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, quarter),
                           .scale = {0.5F, 0.5F, 0.5F}};
    const Entity plain =
        spawn({.model = kWalker, .animator = animatorOf("walk"), .transform = turned});
    const Entity kinematic = spawn({.model = kWalker,
                                    .rigidBody = RigidBody{.motion = MotionType::Kinematic},
                                    .animator = animatorOf("walk", -1.0F),
                                    .transform = {.position = {-5.0, 1.0, 0.0}}});
    const Entity dynamic =
        spawn({.model = kWalker,
               .rigidBody = RigidBody{.motion = MotionType::Dynamic, .gravityFactor = 0.0F},
               .animator = animatorOf("walk"),
               .transform = {.position = {0.0, 1.0, 9.0}}});
    Animator still = animatorOf("walk");
    still.rootMotion = 0;
    const Entity unasked =
        spawn({.model = kWalker, .animator = still, .transform = {.position = {0.0, 1.0, -9.0}}});
    run(90);
    checkNear(transform(plain).position, {5.0 - (0.5 * 2.1), 1.0, 0.0}, 1e-3); // Along its own -Z.
    checkNear(transform(kinematic).position, {-5.0, 1.0, 2.1}, 1e-3);
    checkNear(transform(dynamic).position, {0.0, 1.0, 9.0}, 1e-6);
    checkNear(transform(unasked).position, {0.0, 1.0, -9.0}, 0.0 + 1e-9);
}

TEST_CASE_FIXTURE(Fixture, "P-events: every clip event reaches the script once, before messages") {
    const Entity walker = actor(R"(
function event(self, event)
    local s = kagami.get(self, "ScriptState").values
    if event.kind == "animation" and event.name == "step" then
        s[1] += 1
        s[2] = kagami.tick()
        if s[1] == 1 then kagami.send(self, "x", { delay = 0.5 }) end
        s[3] = 1
    elseif event.kind == "message" then
        s[4] = s[3] -- The step of this tick came first.
    end
    kagami.set(self, "ScriptState", { values = s })
end
function tick(self)
    local s = kagami.get(self, "ScriptState").values
    s[3] = 0
    kagami.set(self, "ScriptState", { values = s })
    if kagami.tick() == 0 then kagami.animate(self, { speed = 1.4 }) end
end)");
    // Tick 0 plays idle, the parameter counts from tick 1; the walk has steps every 0.5 s.
    run(3 + 600);
    INFO((world.scriptErrors().empty() ? std::string{} : world.scriptErrors().back().message));
    CHECK(world.scriptErrors().empty());
    CHECK(value(walker, 0) == 20.0);
    CHECK(value(walker, 1) > 580.0);
    CHECK(value(walker, 3) == 1.0);
}

TEST_CASE_FIXTURE(Fixture, "transitions follow the parameters, and a script may force a state") {
    const Entity walker = actor(R"(
function event(self, event)
    if event.kind == "animation" and event.name == "impact" then
        kagami.set(self, "ScriptState", { values = { kagami.tick(), 0, 0, 0, 0, 0, 0, 0 } })
    end
end
function tick(self)
    local at = kagami.tick()
    if at == 0 then kagami.animate(self, { speed = 4, angry = 1 }) end
    if at == 1 then kagami.animate(self, { angry = 0 }) end
    if at == 60 then kagami.animate(self, { state = "Turn" }) end
end)");
    run(1);
    CHECK(graph(walker).layers == 1);
    run(1);
    REQUIRE(graph(walker).layers == 2); // Move below Hit.
    CHECK(graph(walker).states[1] == 1);
    CHECK(graph(walker).weights[1] == doctest::Approx(1.0F / 6.0F));
    CHECK(graph(walker).places[0] == 4.0F);
    run(6);
    CHECK(graph(walker).layers == 1); // The fade of 0.1 s is over.
    CHECK(graph(walker).states[0] == 1);
    run(27); // Hit lasts 30 ticks.
    REQUIRE(graph(walker).layers == 2);
    CHECK(graph(walker).states[1] == 0);
    CHECK(value(walker, 0) == doctest::Approx(1.0 + 6.0).epsilon(0.2));
    run(26);
    CHECK(graph(walker).layers == 1); // At tick 60 without a fade, and at once back to Move.
    CHECK(graph(walker).states[0] == 2);
    run(1);
    REQUIRE(graph(walker).layers == 2);
    CHECK(graph(walker).states[1] == 0);
    CHECK(world.scriptErrors().empty());
}

TEST_CASE_FIXTURE(Fixture, "kagami.animate names what the graph lacks") {
    const auto message = [this](std::string source) {
        const Entity entity = actor(std::move(source));
        run(1);
        REQUIRE(world.apply(RemoveEntity{entity}));
        return world.scriptErrors().empty() ? "" : world.scriptErrors().back().message;
    };
    CHECK(message("function tick(self) kagami.animate(self, { sped = 1 }) end")
              .contains("no parameter 'sped'"));
    CHECK(message("function tick(self) kagami.animate(self, { state = 'Fly' }) end")
              .contains("no state 'Fly'"));
    CHECK(message("function tick(self) kagami.animate(self, { speed = 0/0 }) end")
              .contains("finite"));
}

TEST_CASE_FIXTURE(Fixture, "P-blend: interrupted transitions do not jump") {
    const Entity walker = actor("function tick(self) end");
    const auto steer = [&](float speed, float angry) {
        AnimationGraph next = graph(walker);
        next.parameters = {speed, angry};
        REQUIRE(world.apply(SetAnimationGraph{.entity = walker, .graph = next}));
    };
    run(1);
    steer(4.0F, 0.0F);
    run(20);
    std::uint32_t most = 0;
    double last = leg(walker, 1.0);
    for (int i = 0; i < 240; ++i) {
        if (i % 40 == 5) {
            steer(3.0F, 1.0F); // To Hit in 0.1 s ...
        } else if (i % 40 == 7) {
            steer(3.0F, -1.0F); // ... interrupted by Turn in 0.3 s ...
        } else if (i % 40 == 9) {
            steer(3.0F, 0.0F); // ... and that by Move.
        }
        run(1);
        most = std::max(most, graph(walker).layers);
        CAPTURE(i);
        // The first frame after a tick shows what the last one before it did.
        CHECK(std::abs(leg(walker, 0.0) - last) < 1e-4);
        const double middle = leg(walker, 0.5);
        const double end = leg(walker, 1.0);
        // The run swings by 4 rad/s, and the fastest fade covers 1.7 rad in 0.1 s.
        CHECK(std::abs(middle - last) < (4.0 + 17.0) / 120.0 * 1.1);
        CHECK(std::abs(end - middle) < (4.0 + 17.0) / 120.0 * 1.1);
        last = end;
    }
    CHECK(most == 4);
}

TEST_CASE_FIXTURE(Fixture, "an entity plays an Animator or a graph that its world can load") {
    const AnimationGraph graph{.graph = kLocomotion};
    const auto fails = [this](const SpawnEntity& command, std::string_view reason) {
        const auto spawned = world.apply(command);
        REQUIRE_FALSE(spawned.has_value());
        CAPTURE(spawned.error().message);
        CHECK(spawned.error().message.contains(reason));
    };
    fails({.model = kWalker, .animator = Animator{}, .animationGraph = graph}, "not both");
    fails({.animationGraph = AnimationGraph{.graph = kWalker}}, "");
    fails({.animationGraph = AnimationGraph{.graph = {.high = 9, .low = 9}}}, "");
    AnimationGraph broken = graph;
    broken.layers = 1;
    broken.states[0] = 3;
    fails({.animationGraph = broken}, "layers");
    broken = {.graph = kLocomotion, .layers = 1, .fades = {-1.0F}};
    fails({.animationGraph = broken}, "layers");
    CHECK(world.registry().size() == 0);

    const Entity entity = spawn({.model = kWalker, .animator = animatorOf("walk")});
    CHECK_FALSE(world.apply(SetAnimationGraph{.entity = entity, .graph = graph}).has_value());

    auto bare = World::create(Registry{});
    REQUIRE(bare.has_value());
    CHECK_FALSE(bare->apply(SpawnEntity{.animationGraph = graph}).has_value());
    // An Animator then only counts time.
    REQUIRE(bare->apply(SpawnEntity{.model = kWalker, .animator = animatorOf("walk")}));
    bare->tick();
}

TEST_CASE("P-state: graphs, events and root motion roll back and replay") {
    auto jobs = JobSystem::create({.workerCount = 3});
    REQUIRE(jobs.has_value());
    Fixture f;
    f.floor();
    const Entity walker = f.actor(R"(
function event(self, event)
    if event.kind ~= "animation" then return end
    local s = kagami.get(self, "ScriptState").values
    s[1] += 1
    kagami.set(self, "ScriptState", { values = s })
    kagami.animate(self, { speed = kagami.random() * 4, angry = kagami.random() * 2 - 1 })
end
function tick(self)
    if kagami.tick() % 50 == 0 then kagami.animate(self, { speed = 2, angry = 0 }) end
end)");
    AnimationGraph moving = f.graph(walker);
    moving.rootMotion = 1;
    REQUIRE(f.world.apply(SetAnimationGraph{.entity = walker, .graph = moving}));
    f.spawn({.model = kWalker, .character = Character{}, .animator = animatorOf("run")});
    f.run(75);

    const std::uint64_t before = f.world.stateHash();
    REQUIRE(f.world.begin());
    REQUIRE(f.world.apply(SetAnimationGraph{.entity = walker, .graph = {.graph = kLocomotion}}));
    CHECK(f.world.stateHash() != before);
    REQUIRE(f.world.rollback());
    CHECK(f.world.stateHash() == before);

    Session session{.start = f.world.snapshot()};
    for (int i = 0; i < 300; ++i) {
        if (i == 40) {
            moving = f.graph(walker);
            moving.parameters[1] = 1.0F;
            REQUIRE(f.world.apply(SetAnimationGraph{.entity = walker, .graph = moving}));
        }
        f.world.tick();
        session.hashes.push_back(f.world.stateHash());
    }
    CHECK(f.world.scriptErrors().empty());
    CHECK(f.value(walker, 0) > 3.0);
    session.journal = f.world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    for (JobSystem* workers : {static_cast<JobSystem*>(nullptr), jobs->get()}) {
        const test::ScratchDir directory("motion"); // A fresh library.
        const auto library = openLibrary(directory.path());
        const auto replayed = World::replay(read->start, read->journal, session.hashes.size(),
                                            workers, library.get());
        INFO((replayed ? std::string{} : replayed.error().message));
        REQUIRE(replayed.has_value());
        CHECK(*replayed == session.hashes);
    }
}

TEST_CASE("IK components take edits, survive replay and forget a model that is removed") {
    Fixture f;
    const Entity body = f.spawn({.name = "body", .footIk = FootIk{}});
    IkTarget target{.model = body, .weight = 0.0F};
    std::ranges::copy(std::string_view("hand"), target.chain.begin());
    REQUIRE(f.world.apply(SetScript{.name = "grab", .source = R"(
function tick(self)
    kagami.set(self, "IkTarget", { weight = kagami.get(self, "IkTarget").weight + 0.25 })
    kagami.set(kagami.find("body"), "FootIk", { weight = 0.5 })
end)"}));
    Script script;
    std::ranges::copy(std::string_view("grab"), script.name.begin());
    const Entity handle = f.spawn({.script = script, .ikTarget = target});
    const auto held = [&] { return *f.world.registry().get<IkTarget>(handle); };

    Session session{.start = f.world.snapshot()};
    for (int i = 0; i < 6; ++i) {
        if (i == 2) {
            REQUIRE(f.world.apply(SetIkTarget{.entity = handle, .target = target}));
            REQUIRE(f.world.apply(SetFootIk{.entity = handle, .feet = {.reach = 1.0F}}));
        }
        f.world.tick();
        session.hashes.push_back(f.world.stateHash());
    }
    CHECK(held().weight == 1.0F);
    CHECK(held().model == body);
    CHECK(f.world.registry().get<FootIk>(body)->weight == 0.5F);
    session.journal = f.world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    const auto replayed =
        World::replay(read->start, read->journal, session.hashes.size(), nullptr, f.library.get());
    REQUIRE(replayed.has_value());
    CHECK(*replayed == session.hashes);
    f.world.tick(); // Beyond the weight 1: the script fails and changes nothing.
    CHECK(f.world.scriptErrors().size() == 1);
    CHECK(held().weight == 1.0F);

    REQUIRE(f.world.apply(RemoveEntity{.entity = body}));
    CHECK_FALSE(held().model.isValid());
    const auto refuses = [&](const auto& command) {
        CHECK_FALSE(f.world.apply(command).has_value());
    };
    refuses(SetIkTarget{.entity = handle, .target = target}); // Names the removed entity.
    refuses(SetIkTarget{.entity = handle, .target = {.weight = 1.5F}});
    refuses(SetIkTarget{.entity = body, .target = {}});
    refuses(SetFootIk{.entity = handle, .feet = {.reach = 0.0F}});
    refuses(SetFootIk{.entity = handle, .feet = {.weight = NAN}});
    refuses(SpawnEntity{.ikTarget = target});
    refuses(SpawnEntity{.footIk = FootIk{.weight = -1.0F}});
}

} // namespace
} // namespace kagami::runtime
