// SPDX-License-Identifier: Apache-2.0
// Generic game host & kagami_player tests (RFC 0006 §3.2, §3.6, ED3, F9):
// *.game.json schema round-trip, ActionMap & ControlSlot derivation, generalized InputTrack,
// isolated PlaySession from an in-memory Registry (pause/step/resume, script error collection,
// entity snapshot extraction, untouched edit Registry on Stop) and deterministic state hashes.
#include "config.hpp"
#include "input_track.hpp"
#include "menu.hpp"
#include "package.hpp"
#include "play_session.hpp"
#ifdef KAGAMI_DIORAMA_ASSET_DIR
#include "diorama/input_track.hpp"
#endif

#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::player {
namespace {

template <typename T>
[[nodiscard]] T must(Result<T> result) {
    INFO((result ? std::string{} : result.error().message));
    REQUIRE(result.has_value());
    return std::move(*result);
}

[[nodiscard]] std::filesystem::path dioramaSourceDir() {
    return KAGAMI_DIORAMA_SOURCE_DIR;
}

[[nodiscard]] std::string readText(const std::filesystem::path& path) {
    const auto bytes = must(platform::readFile(path));
    std::string text;
    text.reserve(bytes.size());
    std::ranges::transform(bytes, std::back_inserter(text),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

[[nodiscard]] runtime::Name makeName(std::string_view text) {
    runtime::Name out;
    const std::size_t n = std::min(text.size(), out.value.size() - 1);
    std::memcpy(out.value.data(), text.data(), n);
    return out;
}

[[nodiscard]] runtime::Script makeScript(std::string_view name) {
    runtime::Script out;
    const std::size_t n = std::min(name.size(), out.name.size() - 1);
    std::memcpy(out.name.data(), name.data(), n);
    return out;
}

[[nodiscard]] exporter::GameDescription customGame() {
    return {.id = "dev.kagami.test",
            .title = "Test Game",
            .program = "test-game",
            .version = "0.1.0",
            .roots = {"main"},
            .start = "main",
            .bloom = 0.04F,
            .vignette = 0.2F,
            .actions = {
                {.name = "aim", .kind = "stick", .bindings = {"keys:i,k,j,l", "pad_stick:right"}},
                {.name = "zoom", .kind = "axis", .bindings = {"key_axis:z,x"}},
                {.name = "fire", .kind = "button", .bindings = {"mouse:left", "pad:south"}},
            }};
}

} // namespace

TEST_CASE("diorama.game.json parses with all player fields and round-trips through writeGameJson") {
    const std::string text = readText(dioramaSourceDir() / "diorama.game.json");
    const exporter::GameDescription game = must(exporter::parseGame(text));
    CHECK(game.id == "dev.kagami.diorama");
    CHECK(game.title == "Kagami Diorama");
    CHECK(game.program == "kagami-diorama");
    CHECK(game.version == "0.1.0");
    CHECK(game.roots == std::vector<std::string>{"garden", "study", "ui_fonts", "hud", "menu"});
    CHECK(game.start == "garden");
    CHECK(game.fonts == "ui_fonts");
    CHECK(game.hud == "hud");
    CHECK(game.menu == "menu");
    CHECK(game.executable.empty());
    CHECK(game.bloom == doctest::Approx(0.04F));
    CHECK(game.vignette == doctest::Approx(0.2F));
    REQUIRE(game.actions.size() == 7);
    CHECK(game.actions[0].name == "move");
    CHECK(game.actions[0].kind == "stick");
    CHECK(game.actions[1].name == "turn");
    CHECK(game.actions[1].kind == "axis");
    CHECK(game.actions[6].name == "restart");
    CHECK(game.actions[6].bindings.empty());

    // Round-trip through writeGameJson() preserves every field.
    const std::string written = exporter::writeGameJson(game);
    const exporter::GameDescription reparsed = must(exporter::parseGame(written));
    CHECK(reparsed == game);

    // Optional executable field also round-trips cleanly.
    exporter::GameDescription withExe = game;
    withExe.executable = "prism_atelier";
    withExe.bloom = 0.1F;
    withExe.vignette = 0.35F;
    CHECK(must(exporter::parseGame(exporter::writeGameJson(withExe))) == withExe);

    // Validation rejects unknown keys, invalid action kinds and out-of-range floats.
    CHECK_FALSE(exporter::parseGame(
                    R"({"id": "a.b", "title": "A", "program": "a", "version": "1.0",
                        "roots": ["x"], "unknown_key": true})")
                    .has_value());
    CHECK_FALSE(exporter::parseGame(
                    R"({"id": "a.b", "title": "A", "program": "a", "version": "1.0",
                        "roots": ["x"], "bloom": -0.1})")
                    .has_value());
    CHECK_FALSE(exporter::parseGame(
                    R"({"id": "a.b", "title": "A", "program": "a", "version": "1.0",
                        "roots": ["x"], "vignette": 1.5})")
                    .has_value());
    CHECK_FALSE(exporter::parseGame(
                    R"({"id": "a.b", "title": "A", "program": "a", "version": "1.0",
                        "roots": ["x"], "actions": [{"name": "a", "kind": "slider"}]})")
                    .has_value());
    CHECK_FALSE(exporter::parseGame(
                    R"({"id": "a.b", "title": "A", "program": "a", "version": "1.0",
                        "roots": ["x"], "actions": [{"name": "", "kind": "button"}]})")
                    .has_value());
}

TEST_CASE("player starts a named scene only when it is a root and a cooked scene") {
    auto game = customGame();
    game.roots = {"main", "second", "missing", "font"};
    runtime::Manifest manifest;
    const auto add = [&](std::string_view name, runtime::cooked::AssetType type) {
        runtime::cooked::ManifestEntry entry;
        entry.guid = deriveGuid(Guid{}, name);
        entry.type = type;
        std::ranges::copy(name, entry.name.begin());
        manifest.entries.push_back(entry);
        return entry.guid;
    };
    const auto main = add("main", runtime::cooked::AssetType::Scene);
    const auto second = add("second", runtime::cooked::AssetType::Scene);
    (void)add("font", runtime::cooked::AssetType::Font);
    (void)add("hidden", runtime::cooked::AssetType::Scene);
    std::ranges::sort(manifest.entries, {}, &runtime::cooked::ManifestEntry::guid);
    CHECK(must(startScene(game, manifest)) == main);
    CHECK(must(startScene(game, manifest, std::string("second"))) == second);
    CHECK_FALSE(startScene(game, manifest, std::string{}).has_value());
    CHECK_FALSE(startScene(game, manifest, std::string("missing")).has_value());
    CHECK_FALSE(startScene(game, manifest, std::string("font")).has_value());
    CHECK_FALSE(startScene(game, manifest, std::string("hidden")).has_value());
    game.start.clear();
    CHECK(must(startScene(game, manifest)) == main);
}

#ifdef KAGAMI_DIORAMA_ASSET_DIR
TEST_CASE("player menu dispatches default and explicit named starts") {
    const auto assets = must(runtime::AssetLibrary::open(KAGAMI_DIORAMA_ASSET_DIR));
    const auto* entry = assets.manifest().findByName("ui_fonts");
    REQUIRE(entry != nullptr);
    const auto fonts = must(runtime::UiFonts::load(assets, entry->guid));
    const auto game = must(exporter::parseGame(readText(dioramaSourceDir() / "diorama.game.json")));
    runtime::ActionMapper mapper{must(buildActionMap(game))};
    const auto world = must(runtime::World::create(runtime::Registry{}));
    for (const std::string_view action : {"new", "new.study", "new."}) {
        std::string document = readText(dioramaSourceDir() / "menu.ui.json");
        const auto at = document.find(R"("app": "new")");
        REQUIRE(at != std::string::npos);
        document.replace(at, std::string_view(R"("app": "new")").size(),
                         R"("app": ")" + std::string(action) + '"');
        auto menu = must(Menu::create({.document = std::move(document), .systemLocale = "en-US"},
                                      fonts, mapper));
        menu->show(MenuPage::Title);
        REQUIRE(menu->sync(world).has_value());
        menu->ui().layout({1280, 720, 1.0});
        REQUIRE(menu->ui().activate("title.new").has_value());
        const auto request = menu->takeRequest();
        REQUIRE(request.has_value());
        const auto selected = request.value_or(QuitGame{});
        const auto* start = std::get_if<NewGame>(&selected);
        REQUIRE(start != nullptr);
        if (action == "new") {
            CHECK_FALSE(start->scene.has_value());
        } else {
            REQUIRE(start->scene.has_value());
            CHECK(start->scene == std::string(action.substr(4)));
        }
        const auto scene = startScene(game, assets.manifest(), start->scene);
        if (action == "new.") {
            CHECK_FALSE(scene.has_value());
        } else {
            const auto* expected =
                assets.manifest().findByName(action == "new" ? "garden" : "study");
            REQUIRE(expected != nullptr);
            CHECK(must(scene) == expected->guid);
        }
        CHECK_FALSE(menu->takeRequest().has_value());
    }
}
#endif

TEST_CASE("buildActionMap and deriveControls work on diorama.game.json and custom games") {
    const exporter::GameDescription diorama =
        must(exporter::parseGame(readText(dioramaSourceDir() / "diorama.game.json")));
    const runtime::ActionMap map = must(buildActionMap(diorama));
    REQUIRE(map.actions().size() == 7);

    const auto checkSlot = [&](std::string_view name, runtime::ActionKind kind,
                               std::uint8_t index) {
        const auto found = map.find(name);
        REQUIRE(found.has_value());
        CHECK(map.slot(*found).kind == kind);
        CHECK(map.slot(*found).index == index);
    };
    checkSlot("move", runtime::ActionKind::Stick, 0);
    checkSlot("turn", runtime::ActionKind::Axis, 2);
    checkSlot("jump", runtime::ActionKind::Button, 0);
    checkSlot("run", runtime::ActionKind::Button, 1);
    checkSlot("use", runtime::ActionKind::Button, 2);
    checkSlot("view", runtime::ActionKind::Button, 3);
    checkSlot("restart", runtime::ActionKind::Button, 4);

    const std::vector<ControlSlot> controls = deriveControls(map);
    REQUIRE(controls.size() == 11);
    CHECK(controls[0].keyUiId == "key.forward");
    CHECK(controls[1].keyUiId == "key.back");
    CHECK(controls[2].keyUiId == "key.left");
    CHECK(controls[3].keyUiId == "key.right");
    CHECK(controls[4].keyUiId == "key.turn_left");
    CHECK(controls[5].keyUiId == "key.turn_right");
    CHECK(controls[6].keyUiId == "key.jump");
    CHECK(controls[6].padUiId == "pad.jump");

    // Non-diorama stick/axis/button action names derive predictable UI ids.
    const runtime::ActionMap customMap = must(buildActionMap(customGame()));
    const std::vector<ControlSlot> customControls = deriveControls(customMap);
    REQUIRE(customControls.size() == 7);
    CHECK(customControls[0].keyUiId == "key.aim_up");
    CHECK(customControls[1].keyUiId == "key.aim_down");
    CHECK(customControls[2].keyUiId == "key.aim_left");
    CHECK(customControls[3].keyUiId == "key.aim_right");
    CHECK(customControls[4].keyUiId == "key.zoom_left");
    CHECK(customControls[5].keyUiId == "key.zoom_right");
    CHECK(customControls[6].keyUiId == "key.fire");
    CHECK(customControls[6].padUiId == "pad.fire");

    // Invalid binding strings are rejected.
    exporter::GameDescription bad = customGame();
    bad.actions[2].bindings.emplace_back("not_a_binding:foo");
    CHECK_FALSE(buildActionMap(bad).has_value());
}

TEST_CASE("generalized InputTrack parses diorama playthrough.json and arbitrary game actions") {
    const exporter::GameDescription diorama =
        must(exporter::parseGame(readText(dioramaSourceDir() / "diorama.game.json")));
    const runtime::ActionMap dioramaMap = must(buildActionMap(diorama));
    const InputTrack playthrough =
        must(InputTrack::parse(readText(dioramaSourceDir() / "playthrough.json"), dioramaMap));
    CHECK(playthrough.ticks() >= 60U * runtime::World::kTicksPerSecond);
    CHECK(playthrough.at(0) == runtime::ActionState{});
    CHECK(playthrough.at(90).axes[0] == doctest::Approx(-0.152F));
    CHECK(playthrough.at(90).axes[1] == doctest::Approx(0.988F));

    // Custom action names (aim, zoom, fire).
    const runtime::ActionMap map = must(buildActionMap(customGame()));
    const InputTrack custom = must(InputTrack::parse(
        R"({"steps": [
            {"ticks": 2, "aim": [0.5, -0.25], "zoom": 0.75, "held": ["fire"]},
            {"ticks": 1, "zoom": -0.5}
        ]})",
        map));
    REQUIRE(custom.ticks() == 3);
    const runtime::ActionState t0 = custom.at(0);
    CHECK(t0.axes[0] == doctest::Approx(0.5F));
    CHECK(t0.axes[1] == doctest::Approx(-0.25F));
    CHECK(t0.axes[2] == doctest::Approx(0.75F));
    CHECK(t0.held == 1U);
    CHECK(t0.pressed == 1U);
    CHECK(t0.released == 0U);

    const runtime::ActionState t1 = custom.at(1);
    CHECK(t1.held == 1U);
    CHECK(t1.pressed == 0U);
    CHECK(t1.released == 0U);

    const runtime::ActionState t2 = custom.at(2);
    CHECK(t2.axes[2] == doctest::Approx(-0.5F));
    CHECK(t2.held == 0U);
    CHECK(t2.released == 1U);

    // Rejects unknown action names, out-of-range axes, and buttons used as analog keys.
    CHECK_FALSE(InputTrack::parse(R"({"steps": [{"ticks": 1, "unknown": 0.5}]})", map).has_value());
    CHECK_FALSE(InputTrack::parse(R"({"steps": [{"ticks": 1, "zoom": 1.5}]})", map).has_value());
    CHECK_FALSE(InputTrack::parse(R"({"steps": [{"ticks": 1, "fire": 1.0}]})", map).has_value());
}

TEST_CASE("PlaySession from Registry isolates play, supports pause/step/resume, collects script "
          "errors and extracts entity snapshots") {
    runtime::Registry original;
    const runtime::Entity spinner = original.create();
    original.set(spinner, makeName("spinner"));
    original.set(spinner, runtime::Transform{.position = {1.0, 2.0, 3.0}});
    original.set(spinner, runtime::Spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = 2.0F});

    const runtime::Entity broken = original.create();
    original.set(broken, makeName("broken"));
    original.set(broken, runtime::Transform{});
    original.set(broken, makeScript("fail_script"));

    const std::uint64_t originalHash = original.stateHash();
    const Quat originalRotation = original.get<runtime::Transform>(spinner)->rotation;

    {
        auto session = must(
            PlaySession::fromRegistry({.game = customGame(), .scene = original, .paused = true}));
        REQUIRE(session->world()
                    .apply(runtime::SetScript{.name = "fail_script",
                                              .source = "function tick(self)\n"
                                                        "  error('boom')\n"
                                                        "end"})
                    .has_value());

        // While paused, advance() runs zero ticks.
        CHECK(session->paused());
        CHECK_FALSE(session->advance(1'000'000'000ULL, 100'000'000ULL));
        CHECK(session->world().tickIndex() == 0);

        // Single step runs one tick even while paused and captures script errors.
        REQUIRE(session->stepOne().has_value());
        CHECK(session->world().tickIndex() == 1);
        REQUIRE(session->scriptErrors().size() == 1);
        CHECK(session->scriptErrors()[0].message.contains("boom"));
        CHECK(session->takeNewScriptErrors().size() == 1);
        CHECK(session->takeNewScriptErrors().empty());

        // Deterministic stepTick() advances one more tick.
        REQUIRE(session->stepTick(runtime::ActionState{}).has_value());
        CHECK(session->world().tickIndex() == 2);
        CHECK(session->takeNewScriptErrors().size() == 1);
        // The world keeps 64; more than that do not end the reports.
        for (int i = 0; i < 70; ++i) {
            REQUIRE(session->stepTick(runtime::ActionState{}).has_value());
            CHECK(session->takeNewScriptErrors().size() == 1);
        }
        CHECK(session->reloadScripts() == std::size_t{0}); // None is of an asset.

        // Resume lets advance() simulate 0.1 s = 6 ticks at 60 Hz.
        session->resume();
        CHECK_FALSE(session->paused());
        CHECK_FALSE(session->advance(2'000'000'000ULL, 100'000'000ULL));
        CHECK(session->world().tickIndex() == 78);

        // Spinner rotated inside play world.
        const Quat playRotation =
            session->world().registry().get<runtime::Transform>(spinner)->rotation;
        CHECK(playRotation.y != doctest::Approx(originalRotation.y));

        // Extract entity snapshot for takeover into an edit world (excludes PreviousTransform).
        const EntitySnapshot snapshot = must(session->extractEntitySnapshot(spinner));
        CHECK(snapshot.entity == spinner);
        CHECK(snapshot.components.size() == 3);
        for (const runtime::ComponentEdit& component : snapshot.components) {
            CHECK_FALSE(runtime::derivedComponent(component.component));
        }
        auto editWorld = must(runtime::World::create(original));
        REQUIRE(editWorld.apply(runtime::EditScene{.components = snapshot.components}).has_value());
        const Quat takenOver = editWorld.registry().get<runtime::Transform>(spinner)->rotation;
        CHECK(takenOver.y == doctest::Approx(playRotation.y));
    }

    // After Stop (session destroyed), the original Registry is completely unchanged.
    CHECK(original.stateHash() == originalHash);
    CHECK(original.get<runtime::Transform>(spinner)->rotation == originalRotation);
}

TEST_CASE("PlaySession produces identical deterministic state hashes across repeated runs") {
    const exporter::GameDescription game = customGame();
    const runtime::ActionMap map = must(buildActionMap(game));
    const InputTrack track = must(InputTrack::parse(
        R"({"steps": [
            {"ticks": 30, "aim": [0.5, 0.25], "zoom": 0.4, "held": ["fire"]},
            {"ticks": 30, "aim": [-0.3, 0.8], "zoom": -0.2},
            {"ticks": 30, "held": ["fire"]}
        ]})",
        map));

    constexpr std::string_view kDriverScript = R"(
function tick(self)
    local s = kagami.get(self, "ScriptState")
    s.values[1] = s.values[1] + kagami.axis(0) + kagami.axis(2)
    if kagami.held(0) then
        s.values[2] = s.values[2] + 1
    end
    kagami.set(self, "ScriptState", s)
    local t = kagami.get(self, "Transform")
    t.position[1] = t.position[1] + kagami.axis(0) * 0.05
    t.position[3] = t.position[3] + kagami.axis(1) * 0.05
    kagami.set(self, "Transform", { position = t.position })
end
)";

    runtime::Registry scene;
    const runtime::Entity actor = scene.create();
    scene.set(actor, makeName("actor"));
    scene.set(actor, runtime::Transform{});
    scene.set(actor, makeScript("driver"));
    scene.set(actor, runtime::ScriptState{});

    const auto runOnce = [&](JobSystem* jobs) {
        auto session = must(PlaySession::fromRegistry(
            {.game = game, .scene = scene, .jobs = jobs, .enableJournaling = true}));
        REQUIRE(
            session->world()
                .apply(runtime::SetScript{.name = "driver", .source = std::string(kDriverScript)})
                .has_value());
        std::vector<std::uint64_t> hashes;
        hashes.reserve(track.ticks());
        for (std::uint64_t tick = 0; tick < track.ticks(); ++tick) {
            REQUIRE(session->stepTick(track.at(tick)).has_value());
            hashes.push_back(session->world().stateHash());
        }
        CHECK(session->scriptErrors().empty());
        return hashes;
    };

    const auto jobs = must(JobSystem::create({.workerCount = 2}));
    const std::vector<std::uint64_t> first = runOnce(nullptr);
    const std::vector<std::uint64_t> second = runOnce(jobs.get());
    REQUIRE(first.size() == track.ticks());
    CHECK(first == second);
    CHECK(first.front() != first.back());
}

#ifdef KAGAMI_DIORAMA_ASSET_DIR
TEST_CASE("PlaySession plays the diorama from diorama.game.json alone, as its own program does") {
    const std::filesystem::path assetDir(KAGAMI_DIORAMA_ASSET_DIR);
    const exporter::GameDescription game =
        must(exporter::parseGame(readText(dioramaSourceDir() / "diorama.game.json")));
    const runtime::ActionMap map = must(buildActionMap(game));
    const InputTrack track =
        must(InputTrack::parse(readText(dioramaSourceDir() / "playthrough.json"), map));
    const runtime::AssetLibrary assets = must(runtime::AssetLibrary::open(assetDir));

    const auto runDiorama = [&](JobSystem* jobs) {
        auto library = must(runtime::SimulationLibrary::open(assetDir));
        auto session = must(PlaySession::fromAssets({.game = game,
                                                     .assets = &assets,
                                                     .jobs = jobs,
                                                     .library = &library,
                                                     .loadStartImmediately = true}));
        std::vector<std::uint64_t> hashes;
        hashes.reserve(track.ticks());
        std::size_t transitions = 0;
        for (std::uint64_t tick = 0; tick < track.ticks(); ++tick) {
            REQUIRE(session->stepTick(track.at(tick)).has_value());
            hashes.push_back(session->world().stateHash());
            if (const auto request = session->world().takeLevelRequest()) {
                REQUIRE(session->world().apply(*request).has_value());
                ++transitions;
            }
        }
        CHECK(session->scriptErrors().empty());
        CHECK(transitions == 2); // garden -> study -> garden
        return hashes;
    };

    const auto jobs = must(JobSystem::create({.workerCount = 4}));
    const std::vector<std::uint64_t> first = runDiorama(nullptr);
    const std::vector<std::uint64_t> second = runDiorama(jobs.get());
    CHECK(first == second);

    // The loop of apps/diorama, with the actions that it has in C++.
    const auto own = must(diorama::InputTrack::parse(
        readText(dioramaSourceDir() / "playthrough.json"), must(diorama::actionMap())));
    auto library = must(runtime::SimulationLibrary::open(assetDir));
    auto world = must(runtime::World::create(runtime::Registry{}, nullptr, &library));
    const auto* garden = assets.manifest().findByName("garden");
    REQUIRE(garden != nullptr);
    REQUIRE(world.apply(runtime::LoadLevel{.scene = garden->guid, .keep = {}}).has_value());
    std::vector<std::uint64_t> expected;
    expected.reserve(own.ticks());
    for (std::uint64_t tick = 0; tick < own.ticks(); ++tick) {
        REQUIRE(world.apply(runtime::SetActionState{own.at(tick)}).has_value());
        world.tick();
        expected.push_back(world.stateHash());
        if (const auto request = world.takeLevelRequest()) {
            REQUIRE(world.apply(*request).has_value());
        }
    }
    CHECK(first == expected);
}

TEST_CASE("PlaySession starts in the same state however long the loading screen hides it") {
    const std::filesystem::path assetDir(KAGAMI_DIORAMA_ASSET_DIR);
    const exporter::GameDescription game =
        must(exporter::parseGame(readText(dioramaSourceDir() / "diorama.game.json")));
    const runtime::AssetLibrary assets = must(runtime::AssetLibrary::open(assetDir));
    auto library = must(runtime::SimulationLibrary::open(assetDir));
    const auto session = [&] {
        return must(PlaySession::fromAssets(
            {.game = game, .assets = &assets, .library = &library, .loadStartImmediately = true}));
    };
    const auto earlier = session();
    for (int i = 0; i < 30; ++i) {
        REQUIRE(earlier->stepOne().has_value());
    }
    const runtime::SavedState saved = must(earlier->world().saveState());

    for (const bool restores : {false, true}) {
        CAPTURE(restores);
        struct Start {
            std::uint64_t ticks = 0;
            std::uint64_t hash = 0; // Of every component, the transforms included.
            double playSeconds = 0.0;
            Vec3d camera;
            bool operator==(const Start&) const = default;
        };
        // The first visible frame, after 16 hidden ones of `frameNs`.
        const auto start = [&](std::uint64_t frameNs) {
            const auto play = session();
            if (restores) {
                REQUIRE(play->world().apply(runtime::RestoreState{saved}).has_value());
                play->setPlaySeconds(42.0);
            }
            const std::uint64_t before = play->world().tickIndex();
            for (std::uint64_t i = 1; i <= 16; ++i) {
                CHECK_FALSE(play->advance(i * frameNs, frameNs, true));
            }
            CHECK_FALSE(play->advance(17 * frameNs, frameNs, false));
            const Start visible{play->world().tickIndex() - before, play->world().stateHash(),
                                play->playSeconds(), play->world().camera().position};
            CHECK_FALSE(play->advance((17 * frameNs) + 17'000'000, 17'000'000, false));
            CHECK(play->world().tickIndex() == before + 2);
            return visible;
        };
        const Start fast = start(2'000'000);
        CHECK(fast.ticks == 1);
        CHECK(fast.playSeconds == doctest::Approx((restores ? 42.0 : 0.0) + (1.0 / 60.0)));
        CHECK((fast == start(250'000'000)));
    }
}
#endif

} // namespace kagami::player
