// SPDX-License-Identifier: Apache-2.0
// Gate P-diorama (docs/gameplay.md §10): a minute of recorded input plays both levels of
// assets/diorama to the end, twice with equal hashes, across a rollback and from the journal.
#include "input_track.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/save_files.hpp>
#include <kagami/runtime/ui_document.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::runtime {
namespace {

std::string sourceText(std::string_view name) {
    const auto bytes = platform::readFile(std::filesystem::path(KAGAMI_DIORAMA_SOURCE_DIR) / name);
    REQUIRE(bytes.has_value());
    std::string text;
    std::ranges::transform(*bytes, std::back_inserter(text),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

ActionMap actionMap() {
    auto actions = diorama::actionMap();
    REQUIRE(actions.has_value());
    return std::move(*actions);
}

diorama::InputTrack playthrough() {
    auto track = diorama::InputTrack::parse(sourceText("playthrough.json"), actionMap());
    INFO((track ? std::string{} : track.error().message));
    REQUIRE(track.has_value());
    return std::move(*track);
}

std::unique_ptr<SimulationLibrary> openLibrary() {
    auto library = SimulationLibrary::open(KAGAMI_DIORAMA_ASSET_DIR);
    REQUIRE(library.has_value());
    return std::make_unique<SimulationLibrary>(std::move(*library));
}

Guid sceneNamed(std::string_view name) {
    const auto assets = AssetLibrary::open(KAGAMI_DIORAMA_ASSET_DIR);
    REQUIRE(assets.has_value());
    const auto* entry = assets->manifest().findByName(name);
    REQUIRE(entry != nullptr);
    return entry->guid;
}

/// The application without its window: it applies the input and loads the levels asked for.
struct Game {
    explicit Game(JobSystem* jobs = nullptr)
        : library(openLibrary()), track(playthrough()), world([&] {
              auto created = World::create(Registry{}, jobs, library.get());
              REQUIRE(created.has_value());
              created->setJournaling(true);
              return std::move(*created);
          }()) {
        load({.scene = sceneNamed("garden"), .keep = {}});
    }

    void load(const LoadLevel& level) {
        const auto loaded = world.apply(level);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        levels.push_back(level.scene);
    }

    void step() {
        REQUIRE(world.apply(SetActionState{track.at(world.tickIndex())}).has_value());
        world.tick();
        hashes.push_back(world.stateHash());
        if (const auto request = world.takeLevelRequest()) {
            load(*request);
        }
    }

    [[nodiscard]] Entity named(std::string_view name) const {
        Entity found;
        world.registry().each<const Name>([&](Entity entity, const Name& other) {
            if (std::string_view(other.value.data()) == name) {
                found = entity;
            }
        });
        return found;
    }

    /// Horizontal meters from the companion to the hero.
    [[nodiscard]] double lag() const {
        const Vec3d hero = world.registry().get<Transform>(named("hero"))->position;
        const Vec3d companion = world.registry().get<Transform>(named("companion"))->position;
        return std::hypot(hero.x - companion.x, hero.z - companion.z);
    }

    [[nodiscard]] double value(std::size_t slot) const {
        const auto read =
            world.readUiValue(UiBindingSource::Luau, "director", std::to_string(slot));
        REQUIRE(read.has_value());
        return static_cast<double>(std::get<float>(*read));
    }

    std::unique_ptr<SimulationLibrary> library;
    diorama::InputTrack track;
    World world;
    std::vector<std::uint64_t> hashes;
    std::vector<Guid> levels;
};

} // namespace

TEST_CASE("P-diorama: a minute of recorded input plays the game to its end") {
    auto jobs = JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    Game game;
    REQUIRE(game.track.ticks() >= 60U * World::kTicksPerSecond);
    bool doorOpened = false;
    bool finished = false;
    const auto playTo = [&](std::uint64_t tick) {
        while (game.world.tickIndex() < tick) {
            game.step();
            doorOpened = doorOpened || game.value(1) == game.value(2);
            if (!finished && game.value(5) == 1.0) {
                finished = true;
                CHECK(game.lag() < 2.0); // Through the door and to the bell.
            }
        }
    };
    playTo(game.track.ticks() / 2);
    const Snapshot middle = game.world.snapshot();
    playTo(game.track.ticks());
    for (const ScriptError& error : game.world.scriptErrors()) {
        FAIL_CHECK(error.tick << ": " << error.message);
    }
    CHECK(doorOpened);
    CHECK(finished);
    // The closing card leads back to the start.
    CHECK(game.levels ==
          std::vector{sceneNamed("garden"), sceneNamed("study"), sceneNamed("garden")});

    Game again(jobs->get());
    for (std::uint64_t tick = 0; tick < again.track.ticks(); ++tick) {
        again.step();
    }
    CHECK(again.hashes == game.hashes);

    const auto replayed =
        World::replay(middle, game.world.journal(), game.track.ticks() - middle.tick, nullptr,
                      game.library.get());
    INFO((replayed ? std::string{} : replayed.error().message));
    REQUIRE(replayed.has_value());
    CHECK(std::ranges::equal(*replayed, game.hashes | std::views::drop(middle.tick)));
}

TEST_CASE("the diorama saves and restores a level in play") {
    Game game;
    for (int i = 0; i < 600; ++i) {
        game.step();
    }
    const double found = game.value(1);
    CHECK(found > 0.0);
    const auto saved = game.world.saveState();
    REQUIRE(saved.has_value());
    REQUIRE(game.world.apply(LoadLevel{.scene = sceneNamed("garden"), .keep = {}}).has_value());
    CHECK(game.value(1) == 0.0);
    REQUIRE(game.world.apply(RestoreState{*saved}).has_value());
    CHECK(game.value(1) == found);
    CHECK(saved->removed.size() == static_cast<std::size_t>(found));
}

TEST_CASE("G-save: both levels of the diorama load from a file into a new world") {
    const test::ScratchDir scratch("diorama-save");
    const SaveSlots slots(scratch.path(), "dev.kagami.diorama");
    Game game;
    const auto saveAndLoad = [&](std::string_view level) {
        CAPTURE(level);
        const auto saved = game.world.saveState();
        REQUIRE(saved.has_value());
        CHECK(saved->level == sceneNamed(level));
        REQUIRE(slots.write("auto", {.about = {.level = std::string(level)}, .state = *saved})
                    .has_value());
        const auto slot = slots.read("auto");
        REQUIRE(slot.has_value());
        REQUIRE(slot->save.has_value());

        const Game fresh;
        World world = [&] {
            auto created = World::create(Registry{}, nullptr, fresh.library.get());
            REQUIRE(created.has_value());
            return std::move(*created);
        }();
        REQUIRE(world.apply(LoadLevel{.scene = slot->save->state.level, .keep = {}}).has_value());
        REQUIRE(world.apply(RestoreState{slot->save->state}).has_value());
        const auto again = world.saveState();
        REQUIRE(again.has_value());
        CHECK(saveJson("", {.about = {}, .state = *again}) ==
              saveJson("", {.about = {}, .state = *saved}));
        // It goes on from there.
        for (int i = 0; i < 120; ++i) {
            world.tick();
        }
        CHECK(world.scriptErrors().empty());
    };
    for (int i = 0; i < 600; ++i) {
        game.step();
    }
    saveAndLoad("garden");
    while (game.levels.size() < 2) {
        REQUIRE(game.world.tickIndex() < game.track.ticks());
        game.step();
    }
    for (int i = 0; i < 120; ++i) {
        game.step();
    }
    saveAndLoad("study");
}

TEST_CASE("a saved game goes on where the scripts had shown something") {
    Game game;
    const auto restore = [&] {
        const auto saved = game.world.saveState();
        REQUIRE(saved.has_value());
        REQUIRE(game.world.apply(LoadLevel{.scene = saved->level, .keep = {}}).has_value());
        REQUIRE(game.world.apply(RestoreState{*saved}).has_value());
        for (std::uint64_t i = 0; i < std::uint64_t{8} * World::kTicksPerSecond; ++i) {
            game.world.tick();
        }
        CHECK(game.world.scriptErrors().empty());
    };
    while (game.value(4) == 0.0) { // Until the door begins to open.
        REQUIRE(game.world.tickIndex() < game.track.ticks());
        game.step();
    }
    const auto doorHeight = [&] {
        return game.world.registry().get<Transform>(game.named("door"))->position.y;
    };
    restore(); // In the middle of it.
    CHECK(doorHeight() < 0.0);
    CHECK(game.value(4) == 0.0);
    CHECK(game.value(7) == 1.0);
    restore(); // Afterwards.
    CHECK(doorHeight() < 0.0);
    CHECK(game.value(7) == 1.0);
    CHECK(game.world.registry().get<NavBlocker>(game.named("doorway"))->active == 0);

    Game other;
    while (other.levels.size() < 2 || other.value(5) == 0.0) { // To the closing card.
        REQUIRE(other.world.tickIndex() < other.track.ticks());
        other.step();
    }
    std::swap(game, other);
    restore();
    CHECK(game.value(5) == 1.0);
    CHECK(game.world.registry().get<Light>(game.named("lamp 1"))->intensity == 420.0F);
}

TEST_CASE("the interface of the diorama fits its actions") {
    const auto document = parseUiDocument(sourceText("hud.ui.json"));
    INFO((document ? std::string{} : document.error().message));
    REQUIRE(document.has_value());
    for (const UiDispatch& dispatch : document->dispatch) {
        CHECK(actionMap().find(dispatch.target).has_value());
    }
}

TEST_CASE("loading screen drops presses and pointer input but keeps releases and focus loss") {
    using namespace platform;
    const auto pushLoading = [](ActionMapper& mapper, const auto& event) {
        if (diorama::keepWhileLoading(event)) {
            mapper.push(event);
        }
    };

    ActionMapper mapper(actionMap());
    const auto move = mapper.map().find("move");
    const auto jump = mapper.map().find("jump");
    const auto run = mapper.map().find("run");
    REQUIRE(move.has_value());
    REQUIRE(jump.has_value());
    REQUIRE(run.has_value());
    const auto moveSlot = mapper.map().slot(move.value_or(0));
    const auto jumpSlot = mapper.map().slot(jump.value_or(0));
    const auto runSlot = mapper.map().slot(run.value_or(0));

    // Hold W before loading starts.
    mapper.push(WindowEvent{1, KeyEvent{.key = KeyCode::W, .pressed = true}});
    auto state = mapper.sample(10);
    CHECK(state.axes.at(moveSlot.index + 1U) == doctest::Approx(1.0F));

    // Behind the loading screen: release W, try pressing Shift/mouse/gamepad buttons, move mouse.
    pushLoading(mapper, WindowEvent{11, KeyEvent{.key = KeyCode::W, .pressed = false}});
    pushLoading(mapper, WindowEvent{12, KeyEvent{.key = KeyCode::LeftShift, .pressed = true}});
    pushLoading(mapper,
                WindowEvent{13, MouseButtonEvent{.button = MouseButton::Left, .pressed = true}});
    pushLoading(mapper, WindowEvent{14, MouseMoveEvent{.x = 100.0, .y = 50.0}});
    pushLoading(mapper, GamepadEvent{15, GamepadConnectedEvent{.id = 1, .info = {}}});
    pushLoading(mapper,
                GamepadEvent{16, GamepadButtonEvent{
                                     .id = 1, .button = GamepadButton::South, .pressed = true}});
    state = mapper.sample(20);
    CHECK(state.axes.at(moveSlot.index + 1U) == doctest::Approx(0.0F));
    CHECK_FALSE(held(state, runSlot));
    CHECK_FALSE(pressed(state, runSlot));
    CHECK_FALSE(held(state, jumpSlot));
    CHECK_FALSE(pressed(state, jumpSlot));

    // Focus loss during loading also clears keys held before the load.
    mapper.push(WindowEvent{21, KeyEvent{.key = KeyCode::LeftShift, .pressed = true}});
    state = mapper.sample(30);
    CHECK(held(state, runSlot));
    pushLoading(mapper, WindowEvent{31, FocusEvent{.focused = false}});
    state = mapper.sample(40);
    CHECK_FALSE(held(state, runSlot));

    // Releasing a held gamepad button during loading clears it too.
    mapper.push(GamepadEvent{
        41, GamepadButtonEvent{.id = 1, .button = GamepadButton::South, .pressed = true}});
    state = mapper.sample(50);
    CHECK(held(state, jumpSlot));
    pushLoading(mapper,
                GamepadEvent{42, GamepadButtonEvent{
                                     .id = 1, .button = GamepadButton::South, .pressed = false}});
    state = mapper.sample(60);
    CHECK_FALSE(held(state, jumpSlot));
}

} // namespace kagami::runtime
