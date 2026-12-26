// SPDX-License-Identifier: Apache-2.0
// Sequences in ticks (docs/gameplay.md §7.2), with the gate P-sequence.
#include "motion_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/timeline.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr Guid kIntro{.high = 8, .low = 1};
constexpr Guid kBell{.high = 8, .low = 2};

/// 2 s: a door that rises, waits and jumps back, a clip, a state, a sound, two messages, a camera
/// that moves and zooms, and a second one that the view blends to.
Timeline intro() {
    using Ease = Timeline::Ease;
    Timeline out{.duration = 2.0F,
                 .shots = {{.time = 0.0F, .camera = "wide", .blend = 0.25F},
                           {.time = 1.0F, .camera = "close", .blend = 0.5F}}};
    out.tracks.push_back(
        {.entity = "door",
         .placements = {{.time = 0.0F, .position = Vec3d{0.0, 0.0, 0.0}, .ease = Ease::Smooth},
                        {.time = 1.0F, .position = Vec3d{0.0, 2.0, 0.0}, .ease = Ease::Step},
                        {.time = 1.5F, .position = Vec3d{0.0, 0.0, 0.0}}},
         .sounds = {{.time = 1.0F, .sound = kBell, .gain = 0.5F, .bus = AudioBus::Voice}},
         .cues = {{.time = 0.0F, .name = "begin", .value = 1.0},
                  {.time = 2.0F, .name = "late", .value = 100.0}}});
    out.tracks.push_back({.entity = "walker",
                          .animations = {{.time = 0.5F, .action = TimelineClip{.clip = "run"}}}});
    out.tracks.push_back({.entity = "dancer",
                          .animations = {{.time = 0.5F, .action = TimelineState{.state = "Hit"}}}});
    out.tracks.push_back({.entity = "wide",
                          .placements = {{.time = 0.0F, .position = Vec3d{0.0, 1.0, 8.0}},
                                         {.time = 2.0F, .position = Vec3d{4.0, 1.0, 8.0}}},
                          .lenses = {{.time = 0.0F, .verticalFov = 1.0F, .focusDistance = 0.1F},
                                     {.time = 2.0F, .verticalFov = 0.5F, .focusDistance = 0.1F}}});
    return out;
}

constexpr std::string_view kCounter = R"(
    function event(self, event)
        if event.kind ~= "message" then return end
        local values = kagami.get(self, "ScriptState").values
        values[1] = values[1] + event.value
        if event.name == "ended" then values[2] = values[2] + 1 end
        kagami.set(self, "ScriptState", {values = values})
    end
)";

struct Stage {
    test::ScratchDir directory{"sequence"};
    std::unique_ptr<SimulationLibrary> library = [this] {
        test::CookOutput output(directory.path());
        test::addMotion(output);
        output.add(kIntro, cooked::AssetType::Sequence, writeTimeline(intro()), {});
        output.finish();
        return output.open();
    }();

    Entity door;
    Entity walker;
    Entity dancer;
    Entity wide;
    Entity close;
    Entity player; ///< Has the Sequence, at first not playing.
    World world = [this] {
        auto created = World::create(Registry{}, nullptr, library.get());
        REQUIRE(created.has_value());
        created->setJournaling(true);
        return std::move(*created);
    }();

    Stage() {
        REQUIRE(world.apply(SetScript{.name = "counter", .source = std::string(kCounter)}));
        Script script;
        std::ranges::copy(std::string_view("counter"), script.name.begin());
        spawn({.virtualCamera = VirtualCamera{}, .transform = {.position = {0.0, 0.0, 20.0}}});
        door = spawn({.name = "door",
                      .rigidBody = RigidBody{.motion = MotionType::Kinematic},
                      .script = script,
                      .scriptState = ScriptState{}});
        walker = spawn({.name = "walker", .model = test::kWalker, .animator = Animator{}});
        dancer = spawn({.name = "dancer",
                        .model = test::kWalker,
                        .animationGraph = AnimationGraph{.graph = test::kLocomotion}});
        wide = spawn({.name = "wide", .virtualCamera = VirtualCamera{.active = 0}});
        close = spawn({.name = "close",
                       .virtualCamera = VirtualCamera{.active = 0},
                       .transform = {.position = {0.0, 1.0, 2.0}}});
        player = spawn({.script = script,
                        .scriptState = ScriptState{},
                        .sequence = Sequence{.asset = kIntro, .playing = 0}});
        run(2);
        static_cast<void>(world.takeSoundEvents());
    }

    Entity spawn(const SpawnEntity& command) {
        const auto spawned = world.apply(command);
        INFO((spawned ? std::string{} : spawned.error().message));
        REQUIRE(spawned.has_value());
        return spawned.value_or(CommandResult{}).entity;
    }
    void run(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.tick();
        }
    }
    [[nodiscard]] Sequence sequence() const { return *world.registry().get<Sequence>(player); }
    void set(double time, float speed) {
        Sequence next = sequence();
        next.time = time;
        next.speed = speed;
        next.playing = 1;
        REQUIRE(world.apply(SetSequence{.entity = player, .sequence = next}));
    }
    [[nodiscard]] double value(Entity entity, std::size_t index) const {
        return world.registry().get<ScriptState>(entity)->values.at(index);
    }
    [[nodiscard]] Vec3d position(Entity entity) const {
        return world.registry().get<Transform>(entity)->position;
    }
};

} // namespace

TEST_CASE("a lens track stops at the closest focus of its camera") {
    Stage stage;
    REQUIRE(stage.world.apply(SetVirtualCamera{
        .entity = stage.wide, .camera = {.active = 0, .focalLength = 0.5F, .fNumber = 2.0F}}));
    stage.set(0.0, 1.0F);
    stage.run(30);
    const auto& wide = *stage.world.registry().get<VirtualCamera>(stage.wide);
    CHECK(wide.verticalFov < 1.0F);
    CHECK(wide.focusDistance > wide.focalLength);
    CHECK(wide.focusDistance < 0.51F);
    CHECK(World::create(stage.world.snapshot(), nullptr, stage.library.get()).has_value());
}

TEST_CASE("a sequence places, animates, sounds and sends, then ends") {
    Stage stage;
    World& world = stage.world;
    CHECK(stage.sequence().time == 0.0); // It does not play yet.
    stage.set(0.0, 1.0F);
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stage.value(stage.door, 0) == 1.0); // The message at 0 arrived in the same tick.
    stage.run(28);
    CHECK(world.registry().get<Animator>(stage.walker)->clip.at(0) == '\0');
    stage.run(2); // Past 0.5 s.
    const Animator& animator = *world.registry().get<Animator>(stage.walker);
    CHECK(std::string_view(animator.clip.data()) == "run");
    CHECK(animator.time == doctest::Approx(1.0 / 60.0).epsilon(1e-6));
    CHECK(world.registry().get<AnimationGraph>(stage.dancer)->states.at(0) == 1); // Hit
    CHECK(stage.position(stage.door).y == doctest::Approx(1.0).epsilon(0.1));

    stage.run(30); // 61 ticks: past 1 s.
    CHECK(stage.position(stage.door).y == 2.0);
    std::vector<SoundStart> sounds;
    for (const SoundEvent& event : world.takeSoundEvents()) {
        if (const auto* start = std::get_if<SoundStart>(&event)) {
            sounds.push_back(*start);
        }
    }
    REQUIRE(sounds.size() == 1);
    CHECK(sounds[0].sound == kBell);
    CHECK(sounds[0].gain == 0.5F);
    CHECK(sounds[0].bus == AudioBus::Voice);
    CHECK(sounds[0].position.value_or(Vec3d{}).y == 2.0);

    const std::uint32_t teleports = world.registry().get<PreviousTransform>(stage.door)->teleports;
    stage.run(30); // Past 1.5 s: a step is no motion.
    CHECK(stage.position(stage.door).y == 0.0);
    CHECK(world.registry().get<PreviousTransform>(stage.door)->teleports == teleports + 1);
    CHECK(world.registry().get<PreviousTransform>(stage.door)->value.position.y == 0.0);

    stage.run(28);
    CHECK(stage.sequence().playing == 1);
    CHECK(stage.value(stage.player, 1) == 0.0);
    stage.run(5);
    CHECK(stage.sequence().playing == 0);
    CHECK(stage.sequence().time == 2.0);
    CHECK(stage.value(stage.player, 1) == 1.0); // "ended", once.
    CHECK(stage.value(stage.door, 0) == 101.0); // The key at the end fired.
    CHECK(world.scriptErrors().empty());
}

TEST_CASE("P-sequence: playing to a time and seeking to it look the same") {
    Stage played;
    played.set(0.0, 1.0F);
    Stage sought;
    sought.set(0.0, 0.0F);
    sought.world.tick();
    std::uint32_t cuts = 0;
    for (int tick = 1; tick < 120; ++tick) {
        played.world.tick();
        if (tick == 1) {
            cuts = played.world.registry().resource<CameraView>().cuts;
        }
        if (tick % 7 != 0) {
            continue;
        }
        CAPTURE(tick);
        sought.set(played.sequence().time, 0.0F);
        sought.world.tick();
        const auto same = [&](Entity entity) {
            return played.world.registry().get<Transform>(entity)->position ==
                       sought.world.registry().get<Transform>(entity)->position &&
                   played.world.registry().get<Transform>(entity)->rotation ==
                       sought.world.registry().get<Transform>(entity)->rotation;
        };
        CHECK(same(played.door));
        CHECK(same(played.wide));
        const Camera& a = played.world.camera();
        const Camera& b = sought.world.camera();
        CHECK(a.position == b.position);
        CHECK(a.rotation == b.rotation);
        CHECK(a.verticalFov == b.verticalFov);
        CHECK(sought.world.registry().resource<CameraView>().entity ==
              played.world.registry().resource<CameraView>().entity);
        CHECK(sought.world.renderCamera().position == b.position); // A seek is a cut.
    }
    CHECK(sought.value(sought.door, 0) == 0.0); // No time passed, so no key fired.
    // The view blended in, from shot to shot, and out again: never a cut.
    CHECK(played.world.registry().resource<CameraView>().cuts == cuts);
    played.run(60);
    CHECK(played.world.registry().resource<CameraView>().cuts == cuts);
    CHECK(played.world.camera().position.z == 20.0);
}

TEST_CASE("a sequence reports what is missing once and plays the rest") {
    Stage stage;
    REQUIRE(stage.world.apply(RemoveEntity{.entity = stage.dancer}));
    REQUIRE(stage.world.apply(RemoveEntity{.entity = stage.close}));
    stage.set(0.0, 1.0F);
    stage.run(70);
    const auto& errors = stage.world.scriptErrors();
    REQUIRE(errors.size() == 2);
    CHECK(errors[0].entity == stage.player);
    CHECK(errors[0].message.contains("'close' is no entity with a VirtualCamera"));
    CHECK(errors[1].message.contains("'dancer' does not exist"));
    CHECK(stage.position(stage.door).y == 2.0);
    // Without its second camera, the view goes back to the game.
    CHECK_FALSE(stage.world.registry().resource<CameraView>().sequence.isValid());

    REQUIRE(stage.world.apply(RemoveEntity{.entity = stage.player}));
    stage.run(2);
}

TEST_CASE("scripts start, pause and seek a sequence, and a session replays it") {
    Stage stage;
    World& world = stage.world;
    Session session{.start = world.snapshot()};
    REQUIRE(world.apply(SetScript{.name = "counter", .source = std::string(kCounter) + R"(
        function tick(self)
            local sequence = kagami.get(self, "Sequence")
            if sequence == nil then return end
            local state = kagami.get(self, "ScriptState").values
            state[3] = state[3] + 1
            kagami.set(self, "ScriptState", {values = state})
            if state[3] == 5 then kagami.set(self, "Sequence", {playing = 1}) end
            if state[3] == 60 then kagami.set(self, "Sequence", {time = 1.9}) end
            assert(not pcall(kagami.set, self, "Sequence", {asset = "00000000-0000-0000-0000-000000000001"}))
        end)"}));
    for (int i = 0; i < 100; ++i) {
        world.tick();
        session.hashes.push_back(world.stateHash());
        if (i == 50) {
            CHECK(stage.sequence().time > 0.7);
        }
    }
    CHECK(world.scriptErrors().empty());
    CHECK(stage.sequence().playing == 0);
    CHECK(stage.value(stage.player, 1) == 1.0);
    session.journal = world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    const std::vector<std::uint64_t> none;
    CHECK(World::replay(read->start, read->journal, session.hashes.size(), nullptr,
                        stage.library.get())
              .value_or(none) == session.hashes);
}

TEST_CASE("sequence components need an asset, a library and values in range") {
    Stage stage;
    World& world = stage.world;
    const auto set = [&](const Sequence& sequence) {
        return world.apply(SetSequence{.entity = stage.door, .sequence = sequence}).has_value();
    };
    CHECK(set({.asset = kIntro, .playing = 0}));
    CHECK_FALSE(set({}));
    CHECK_FALSE(set({.asset = test::kLocomotion}));
    CHECK_FALSE(set({.asset = kIntro, .time = -1.0}));
    CHECK_FALSE(set({.asset = kIntro, .speed = -1.0F}));
    CHECK_FALSE(set({.asset = kIntro, .playing = 2}));
    auto bare = World::create(Registry{});
    REQUIRE(bare.has_value());
    CHECK_FALSE(bare->apply(SpawnEntity{.sequence = Sequence{.asset = kIntro}}).has_value());
}

TEST_CASE("sequence track names keep first entity order and resolve again after replacement") {
    Stage stage;
    const Entity duplicate =
        stage.spawn({.name = "door", .transform = {.position = {0.0, 9.0, 0.0}}});
    stage.set(1.0, 0.0F);
    stage.run(1);
    CHECK(stage.position(stage.door).y == 2.0);
    CHECK(stage.position(duplicate).y == 9.0);

    REQUIRE(stage.world.apply(RemoveEntity{.entity = stage.door}));
    stage.set(0.0, 0.0F);
    stage.run(1);
    CHECK(stage.position(duplicate).y == 0.0);

    const Entity replacement =
        stage.spawn({.name = "door", .transform = {.position = {0.0, 7.0, 0.0}}});
    REQUIRE(replacement.index() < duplicate.index());
    stage.set(1.0, 0.0F);
    stage.run(1);
    CHECK(stage.position(replacement).y == 2.0);
    CHECK(stage.position(duplicate).y == 0.0);
}

} // namespace kagami::runtime
