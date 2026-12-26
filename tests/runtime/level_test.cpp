// SPDX-License-Identifier: Apache-2.0
// Levels and saved games (docs/gameplay.md §5), with the gate P-level.
#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr Guid kHall{.high = 5, .low = 1};  ///< Boxes on a floor, a door and two saved coins.
constexpr Guid kYard{.high = 5, .low = 2};  ///< Preloads kHall and kCoin.
constexpr Guid kCoin{.high = 5, .low = 3};  ///< A prefab without a key.
constexpr Guid kSunny{.high = 5, .low = 4}; ///< A Sun without a key.
constexpr Guid kVault{.high = 5,
                      .low = 5}; ///< A coin of its own with the key 1, that a rig follows.
constexpr Guid kCounter{.high = 6, .low = 1}; ///< Counts its ticks.

void writeScenes(const std::filesystem::path& directory) {
    test::CookOutput output(directory);
    const auto scene = [&](const Guid& guid, const std::string& resources,
                           const std::string& entities, std::vector<Guid> dependencies = {}) {
        const auto registry = parseSceneJson(
            std::format(R"({{"schema_version": {}, "resources": {{{}}}, "entities": [{}]}})",
                        kSchemaVersion, resources, entities));
        INFO((registry ? std::string{} : registry.error().message));
        REQUIRE(registry.has_value());
        output.add(guid, cooked::AssetType::Scene, writeCookedScene(*registry), dependencies);
    };
    std::string boxes;
    for (int i = 0; i < 6; ++i) {
        boxes += std::format(R"(,{{"id": {}, "components": {{"Name": {{"value": "box{}"}},
            "Transform": {{"position": [0.2, {}, 0]}}, "RigidBody": {{"motion": "Dynamic"}}}}}})",
                             10 + i, i, 1.0 + (1.1 * i));
    }
    scene(kHall, R"("Camera": {"position": [0, 2, 9]}, "Environment": {"radiance": [1, 2, 3]},
            "Music": {"asset": "00000000-0000-0008-0000-000000000001", "startTick": 9})",
          std::format(R"({{"id": 1, "components": {{"Name": {{"value": "floor"}},
                  "Transform": {{}},
                  "RigidBody": {{"motion": "Static", "halfExtents": [9, 0.5, 9]}}}}}},
              {{"id": 2, "components": {{"Name": {{"value": "clock"}},
                  "Script": {{"name": "{}"}}, "ScriptState": {{}}, "Persistent": {{"key": 7}}}}}},
              {{"id": 3, "components": {{"Name": {{"value": "coin1"}},
                  "Transform": {{"position": [5, 1, 0]}}, "Persistent": {{"key": 1}}}}}},
              {{"id": 4, "components": {{"Name": {{"value": "coin2"}},
                  "Transform": {{"position": [6, 1, 0]}}, "Persistent": {{"key": 2}}}}}}{})",
                      toString(kCounter), boxes),
          {kCounter});
    scene(kYard, R"("Music": {"asset": "00000000-0000-0008-0000-000000000001", "state": "night"},
            "AudioMix": {"music": 0.5})",
          R"({"id": 1, "components": {"Name": {"value": "gate"}, "Transform": {}}})",
          {kHall, kCoin});
    scene(kCoin, "", R"({"id": 1, "components": {"Name": {"value": "coin"}, "Transform": {}}})");
    scene(kSunny, "", R"({"id": 1, "components": {"Transform": {}, "Light": {"kind": "Sun"}}})");
    scene(kVault, "",
          R"({"id": 1, "components": {"Name": {"value": "rig"}, "Transform": {},
                  "VirtualCamera": {}, "CameraRig": {"target": 2}}},
              {"id": 2, "components": {"Name": {"value": "its coin"},
                  "Transform": {"position": [1, 1, 1]}, "Persistent": {"key": 1}}},
              {"id": 3, "components": {"Name": {"value": "wall"}, "Transform": {}}})");
    constexpr std::string_view kSource = R"(
function tick(self)
    local values = kagami.get(self, "ScriptState").values
    values[1] += 1
    kagami.set(self, "ScriptState", { values = values })
end
)";
    output.add(kCounter, cooked::AssetType::Script, std::as_bytes(std::span(kSource)));
    output.finish();
}

struct Levels {
    test::ScratchDir directory{"levels"};
    std::unique_ptr<SimulationLibrary> library = open();
    World world = make();

    [[nodiscard]] std::unique_ptr<SimulationLibrary> open() const {
        writeScenes(directory.path());
        return test::CookOutput(directory.path()).open();
    }

    [[nodiscard]] World make() const {
        auto created = World::create(Registry{}, nullptr, library.get());
        REQUIRE(created.has_value());
        created->setJournaling(true);
        return std::move(*created);
    }

    void run(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.tick();
        }
    }

    [[nodiscard]] Entity find(std::string_view name) const {
        for (const Entity entity : world.registry().entities()) {
            if (nameOf(world.registry(), entity) == name) {
                return entity;
            }
        }
        return {};
    }

    template <typename C>
    void apply(const C& command) {
        const auto applied = world.apply(command);
        INFO((applied ? std::string{} : applied.error().message));
        REQUIRE(applied.has_value());
    }

    template <typename C>
    [[nodiscard]] std::string errorOf(const C& command) {
        const std::uint64_t before = world.stateHash();
        const auto applied = world.apply(command);
        REQUIRE_FALSE(applied.has_value());
        CHECK(world.stateHash() == before);
        return applied.error().message;
    }
};

/// The bytes of every component, entity after entity.
std::vector<std::vector<std::byte>> contents(const Registry& registry) {
    std::vector<std::vector<std::byte>> out;
    for (const Entity entity : registry.entities()) {
        std::vector<std::byte>& bytes = out.emplace_back();
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (const void* component = registry.component(entity, id); component != nullptr) {
                const std::span data(static_cast<const std::byte*>(component),
                                     kComponents[id].info->size);
                bytes.insert(bytes.end(), data.begin(), data.end());
            }
        }
    }
    return out;
}

TEST_CASE_FIXTURE(Levels, "the music of a level goes on in a level with the same") {
    run(4);
    apply(LoadLevel{.scene = kHall});
    const auto& music = world.registry().resource<Music>();
    CHECK(music.startTick == 4);
    run(6);
    apply(LoadLevel{.scene = kYard});
    CHECK(music.startTick == 4);
    CHECK(music.changeTick == 10);
    CHECK(textOf(music.state) == "night");
    CHECK(textOf(music.previousState).empty());
    CHECK(world.registry().resource<AudioMix>().music == 0.5F);
    apply(LoadLevel{.scene = kCoin});
    CHECK(music.asset.isNull());
}

TEST_CASE_FIXTURE(Levels, "UI name resolution follows a level replacement") {
    const auto name = [this](std::string_view entity) {
        return world.readUiValue(UiBindingSource::Ecs, entity, "Name.value");
    };
    apply(LoadLevel{.scene = kHall});
    CHECK(name("clock").value() == UiValue{std::string("clock")});
    REQUIRE_FALSE(name("gate").has_value());
    apply(LoadLevel{.scene = kYard});
    CHECK(name("gate").value() == UiValue{std::string("gate")});
    REQUIRE_FALSE(name("clock").has_value());
    apply(LoadLevel{.scene = kHall});
    CHECK(name("clock").value() == UiValue{std::string("clock")});
    REQUIRE_FALSE(name("gate").has_value());
}

TEST_CASE_FIXTURE(Levels, "P-level: a loaded level equals a world made from its scene") {
    // Slots with holes, bodies and a pending message from before.
    for (int i = 0; i < 20; ++i) {
        apply(SpawnEntity{.name = std::format("old{}", i),
                          .rigidBody = RigidBody{.motion = MotionType::Dynamic},
                          .transform = {.position = {0.0, 2.0 * i, 0.0}}});
    }
    apply(RemoveEntity{find("old3")});
    apply(RemoveEntity{find("old9")});
    run(10);
    apply(LoadLevel{.scene = kHall});
    CHECK(world.registry().resource<Level>().scene == kHall);
    CHECK(world.camera().position == Vec3d{0.0, 2.0, 9.0});
    CHECK(world.environment().radiance == Vec3{1.0F, 2.0F, 3.0F});

    const auto scene = library->prefab(kHall);
    REQUIRE(scene.has_value());
    auto fresh = World::create(**scene, nullptr, library.get());
    REQUIRE(fresh.has_value());
    CHECK(contents(world.registry()) == contents(fresh->registry()));
    for (int i = 0; i < 120; ++i) {
        world.tick();
        fresh->tick();
    }
    CHECK(contents(world.registry()) == contents(fresh->registry()));
    CHECK(world.registry().get<ScriptState>(find("clock"))->values[0] == 120.0);
}

TEST_CASE_FIXTURE(Levels,
                  "P-level: kept entities stay as they are, a load that fails changes nothing") {
    apply(LoadLevel{.scene = kHall});
    run(30);
    const Entity clock = find("clock");
    const Entity box = find("box5");
    const Transform placed = *world.registry().get<Transform>(box);
    apply(SendMessage{.entity = clock, .name = "gone", .delay = 9.0});

    CHECK(errorOf(LoadLevel{.scene = kCounter}).contains("type"));
    CHECK(errorOf(LoadLevel{.scene = {.high = 9, .low = 9}}).contains("manifest"));
    CHECK(errorOf(LoadLevel{.scene = kYard, .keep = {Entity{}}}).contains("keep"));

    apply(LoadLevel{.scene = kYard, .keep = {box, box}});
    CHECK(world.registry().size() == 2);
    CHECK(world.registry().alive(box));
    CHECK(world.registry().get<Transform>(box)->position == placed.position);
    CHECK(world.messages().empty());
    world.tick(); // It goes on falling: the floor is gone.
    CHECK(world.registry().get<Transform>(box)->position.y < placed.position.y);
    // The yard preloaded the hall and the coin.
    CHECK(library->prefabCount() == 3);
    // A second Sun does not fit, two loads one after the other do.
    apply(LoadLevel{.scene = kSunny});
    CHECK(errorOf(LoadLevel{.scene = kSunny, .keep = {find("")}}).contains("Sun"));
    apply(LoadLevel{.scene = kSunny});
}

TEST_CASE_FIXTURE(Levels, "kept references clear only when their old target is removed") {
    apply(LoadLevel{.scene = kHall});
    const Entity keptBody = find("box1");
    const Entity removedBody = find("box2");
    apply(SpawnEntity{.name = "kept joint", .joint = Joint{.a = keptBody, .b = removedBody}});
    const auto joint = find("kept joint");
    apply(SpawnEntity{.name = "old target",
                      .ikTarget = IkTarget{.model = removedBody},
                      .virtualCamera = VirtualCamera{},
                      .cameraRig = CameraRig{.target = removedBody}});
    const auto lostTarget = find("old target");
    apply(SpawnEntity{.name = "live target",
                      .ikTarget = IkTarget{.model = keptBody},
                      .virtualCamera = VirtualCamera{},
                      .cameraRig = CameraRig{.target = keptBody}});
    const auto keptTarget = find("live target");
    apply(LoadLevel{.scene = kYard, .keep = {keptBody, joint, lostTarget, keptTarget}});

    const Registry& registry = world.registry();
    CHECK_FALSE(registry.alive(removedBody));
    REQUIRE(registry.get<Joint>(joint) != nullptr);
    CHECK_FALSE(registry.get<Joint>(joint)->a.isValid());
    CHECK_FALSE(registry.get<Joint>(joint)->b.isValid());
    REQUIRE(registry.get<CameraRig>(lostTarget) != nullptr);
    REQUIRE(registry.get<IkTarget>(lostTarget) != nullptr);
    REQUIRE(registry.get<CameraRig>(keptTarget) != nullptr);
    REQUIRE(registry.get<IkTarget>(keptTarget) != nullptr);
    CHECK_FALSE(registry.get<CameraRig>(lostTarget)->target.isValid());
    CHECK_FALSE(registry.get<IkTarget>(lostTarget)->model.isValid());
    CHECK(registry.get<CameraRig>(keptTarget)->target == keptBody);
    CHECK(registry.get<IkTarget>(keptTarget)->model == keptBody);
}

TEST_CASE_FIXTURE(Levels, "a kept entity takes the place of the one with its key") {
    apply(LoadLevel{.scene = kVault}); // On its own it has all that it needs.
    CHECK(world.registry().size() == 3);
    CHECK(world.registry().get<CameraRig>(find("rig"))->target == find("its coin"));

    apply(LoadLevel{.scene = kHall});
    const Entity coin = find("coin1");
    apply(LoadLevel{.scene = kVault, .keep = {coin, find("coin2")}});
    CHECK(world.registry().size() == 4);
    CHECK_FALSE(find("its coin").isValid());
    CHECK(world.registry().get<Transform>(coin)->position == Vec3d{5.0, 1.0, 0.0});
    CHECK(world.registry().get<CameraRig>(find("rig"))->target == coin);
    CHECK(find("wall").isValid());
}

TEST_CASE_FIXTURE(Levels, "a script asks for a level, which the application loads") {
    const auto spawnScript = [&](const std::string& source) {
        apply(SetScript{.name = "exit", .source = source});
        Script script;
        std::memcpy(script.name.data(), "exit", 4);
        apply(SpawnEntity{.name = "exit", .script = script});
    };
    spawnScript(std::format(R"(
function tick(self)
    if kagami.tick() == 3 then kagami.load_level("{}", {{ keep = {{ self }} }}) end
end)",
                            toString(kYard)));
    // The due ticks end with the one that asks.
    CHECK(world.advance(10'000'000'000ULL) == 4);
    const LoadLevel request = world.takeLevelRequest().value_or(LoadLevel{});
    CHECK(request.scene == kYard);
    CHECK(request.keep == std::vector{find("exit")});
    CHECK_FALSE(world.takeLevelRequest().has_value());
    apply(request);
    CHECK(find("exit").isValid());
    CHECK(find("gate").isValid());

    // An error of the handler drops the request; an entity to keep that is gone does not matter.
    spawnScript(std::format("function tick(self) kagami.load_level('{}') error('no') end",
                            toString(kHall)));
    world.tick();
    CHECK_FALSE(world.takeLevelRequest().has_value());
    spawnScript("function tick(self) kagami.load_level('hall') end");
    world.tick();
    CHECK(world.scriptErrors().back().message.contains("GUID"));
    spawnScript(
        std::format("function tick(self) kagami.load_level('{}', {{ keep = {{ self }} }}) end",
                    toString(kHall)));
    world.tick();
    apply(RemoveEntity{find("exit")});
    const LoadLevel late = world.takeLevelRequest().value_or(LoadLevel{});
    CHECK(late.scene == kHall);
    CHECK(late.keep.size() < 3);
    CHECK(std::ranges::all_of(late.keep,
                              [&](Entity entity) { return world.registry().alive(entity); }));
}

TEST_CASE_FIXTURE(Levels, "a saved game restores places, states and what was gone") {
    CHECK_FALSE(world.saveState().has_value());
    apply(LoadLevel{.scene = kHall});
    run(5);
    apply(RemoveEntity{find("coin1")});
    apply(SetTransform{.entity = find("coin2"), .transform = {.position = {0.0, 8.0, 0.0}}});
    auto saved = world.saveState();
    REQUIRE(saved.has_value());
    CHECK(saved->level == kHall);
    CHECK(saved->removed == std::vector<std::uint32_t>{1});
    REQUIRE(saved->entities.size() == 2);
    CHECK(saved->entities[0].key == 2);
    CHECK(saved->entities[1].key == 7);
    CHECK_FALSE(saved->entities[1].transform.has_value());

    CHECK(errorOf(LoadLevel{.scene = kSunny, .keep = {find("coin1")}}).contains("keep"));
    apply(LoadLevel{.scene = kYard});
    CHECK(errorOf(RestoreState{*saved}).contains("level"));
    apply(LoadLevel{.scene = kHall});
    saved->entities.push_back({.key = 99}); // Of another version of the level.
    apply(RestoreState{*saved});
    CHECK_FALSE(find("coin1").isValid());
    CHECK(world.registry().get<Transform>(find("coin2"))->position == Vec3d{0.0, 8.0, 0.0});
    CHECK(world.registry().get<ScriptState>(find("clock"))->values[0] == 5.0);
    saved->entities.push_back({.key = 99});
    CHECK(errorOf(RestoreState{*saved}).contains("key 99"));
}

TEST_CASE_FIXTURE(Levels, "keys are unique, and a prefab has none") {
    apply(LoadLevel{.scene = kHall});
    CHECK(errorOf(SpawnEntity{.persistent = Persistent{.key = 7}}).contains("key 7"));
    CHECK(errorOf(SpawnEntity{.persistent = Persistent{}}).contains("not 0"));
    apply(SpawnEntity{.persistent = Persistent{.key = 8}});
    CHECK(errorOf(SpawnPrefab{.prefab = kVault}).contains("Persistent"));
    // A script that does not load leaves no entity behind.
    Script script;
    const std::string missing = toString(Guid{.high = 6, .low = 9});
    std::memcpy(script.name.data(), missing.data(), missing.size());
    CHECK(errorOf(SpawnEntity{.script = script}).contains("manifest"));
}

TEST_CASE_FIXTURE(Levels, "P-state: level changes and saved games roll back and replay") {
    apply(LoadLevel{.scene = kHall});
    run(10);
    const std::uint64_t before = world.stateHash();
    REQUIRE(world.begin());
    apply(LoadLevel{.scene = kYard, .keep = {find("box2")}});
    REQUIRE(world.rollback());
    CHECK(world.stateHash() == before);

    Session session{.start = world.snapshot()};
    const auto play = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.tick();
            session.hashes.push_back(world.stateHash());
        }
    };
    play(20);
    const auto saved = world.saveState();
    REQUIRE(saved.has_value());
    apply(LoadLevel{.scene = kYard, .keep = {find("box2"), find("floor")}});
    play(20);
    apply(LoadLevel{.scene = kHall});
    apply(RestoreState{*saved});
    play(20);
    session.journal = world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    const Levels other;
    const auto replayed = World::replay(read->start, read->journal, session.hashes.size(), nullptr,
                                        other.library.get());
    INFO((replayed ? std::string{} : replayed.error().message));
    REQUIRE(replayed.has_value());
    CHECK(*replayed == session.hashes);
}

} // namespace
} // namespace kagami::runtime
