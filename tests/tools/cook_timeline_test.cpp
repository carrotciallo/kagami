// SPDX-License-Identifier: Apache-2.0
// Sequence sources (docs/gameplay.md §7.2): what they mean, and what fails with its place.
#include "cook_timeline.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/json.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;
using runtime::Timeline;

constexpr std::string_view kSound = "00000000-0000-0009-0000-000000000001";

std::string source() {
    return std::format(R"({{
    "duration": 4,
    "cameras": [{{"time": 0, "camera": "Wide"}}, {{"time": 2, "camera": "Close", "blend": 0.5}}],
    "tracks": [
        {{"entity": "Hero",
         "transform": [{{"time": 0, "position": [100000.125, 0, 0], "rotation": [0, 2, 0, 0]}},
                       {{"time": 3, "position": [1, 0, 0], "rotation": [0, 0, 0, 1], "ease": "step"}}],
         "animation": [{{"time": 0, "clip": "Walk", "speed": 1.5, "loop": false}},
                       {{"time": 1, "state": "Hit", "fade": 0.2}}],
         "sound": [{{"time": 1, "sound": "{}", "gain": 0.5, "bus": "Ui", "spatial": false}}],
         "message": [{{"time": 4, "name": "open", "value": 0.1}}]}},
        {{"entity": "Close", "lens": [{{"time": 0, "verticalFov": 0.5, "ease": "smooth"}}]}}]}})",
                       kSound);
}

/// The message of the error that `source` cooks with, or "".
std::string errorOf(std::string_view text) {
    const auto doc = json::read(text);
    REQUIRE(doc.has_value());
    const auto timeline = cooker::parseTimeline(yyjson_doc_get_root(doc->get()));
    return timeline ? std::string{} : timeline.error().message;
}

} // namespace

TEST_CASE("a sequence cooks into the timeline that its file describes") {
    const auto doc = json::read(source());
    REQUIRE(doc.has_value());
    const auto parsed = cooker::parseTimeline(yyjson_doc_get_root(doc->get()));
    INFO((parsed ? std::string{} : parsed.error().message));
    REQUIRE(parsed.has_value());
    const std::vector<Guid> sounds = cooker::timelineDependencies(*parsed);
    REQUIRE(sounds.size() == 1);
    CHECK(sounds.front() == parseGuid(kSound));

    const auto read = runtime::readTimeline(runtime::writeTimeline(*parsed));
    REQUIRE(read.has_value());
    CHECK(runtime::writeTimeline(*read) == runtime::writeTimeline(*parsed));
    CHECK(read->duration == 4.0F);
    REQUIRE(read->shots.size() == 2);
    CHECK(read->shots[1].camera == "Close");
    CHECK(read->shots[1].blend == 0.5F);
    REQUIRE(read->tracks.size() == 2);
    const Timeline::Track& hero = read->tracks[0];
    REQUIRE(hero.placements.size() == 2);
    CHECK(hero.placements[0].position == Vec3d{100000.125, 0.0, 0.0});
    CHECK(hero.placements[0].rotation == Quat{0.0F, 1.0F, 0.0F, 0.0F});
    CHECK(hero.placements[1].ease == Timeline::Ease::Step);
    REQUIRE(hero.animations.size() == 2);
    const auto* play = std::get_if<runtime::TimelineClip>(&hero.animations[0].action);
    REQUIRE(play != nullptr);
    CHECK(play->speed == 1.5F);
    CHECK_FALSE(play->loop);
    const auto* enter = std::get_if<runtime::TimelineState>(&hero.animations[1].action);
    REQUIRE(enter != nullptr);
    CHECK(enter->fade == 0.2F);
    REQUIRE(hero.sounds.size() == 1);
    CHECK_FALSE(hero.sounds[0].spatial);
    CHECK(hero.sounds[0].bus == runtime::AudioBus::Ui);
    REQUIRE(hero.cues.size() == 1);
    CHECK(hero.cues[0].value == 0.1);
    REQUIRE(read->tracks[1].lenses.size() == 1);
    CHECK_FALSE(read->tracks[1].lenses[0].ev100.has_value());
}

TEST_CASE("a cooked sequence depends on its sounds, and a scene on its sequence") {
    const ScratchDir root("cooker-sequence");
    const std::filesystem::path from = root.path() / "source";
    std::filesystem::create_directories(from);
    const Guid guid = deriveGuid(Guid{}, "sequence");
    const Guid scene = deriveGuid(Guid{}, "sequence-scene");
    writeText(from / "intro.sequence.json",
              R"({"duration": 1, "tracks": [{"entity": "door",
                  "transform": [{"time": 0, "position": [0, 1, 0]}]}]})");
    writeText(from / "intro.sequence.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(guid)));
    writeText(from / "hall.scene.json",
              std::format(R"({{"schema_version": {}, "entities": [{{"id": 1, "components":
                              {{"Sequence": {{"asset": "{}"}}}}}}]}})",
                          runtime::kSchemaVersion, toString(guid)));
    writeText(from / "hall.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(scene)));
    REQUIRE(cook(from, root.path() / "out").failed == 0);
    auto library = runtime::SimulationLibrary::open(root.path() / "out");
    REQUIRE(library.has_value());
    REQUIRE(library->prefab(scene).has_value());
    const Timeline* timeline = library->findTimeline(guid);
    REQUIRE(timeline != nullptr);
    CHECK(timeline->tracks.front().entity == "door");
}

TEST_CASE("a malformed sequence names what is wrong") {
    const auto track = [](std::string_view keys) {
        return errorOf(
            std::format(R"({{"duration": 2, "tracks": [{{"entity": "a", {}}}]}})", keys));
    };
    CHECK(errorOf(R"({"cameras": []})").contains("duration"));
    CHECK(errorOf(R"({"duration": 1, "camera": []})").contains("unknown key 'camera'"));
    CHECK(errorOf(R"({"duration": 1, "cameras": [{"camera": "a"}]})")
              .contains(R"(cameras[0]: needs a "time")"));
    CHECK(errorOf(R"({"duration": 1, "tracks": [{"entity": "a"}, {"entity": "a"}]})")
              .contains("of its own"));
    CHECK(track(R"("transform": [{"time": 3, "position": [0, 0, 0]}])")
              .contains("track 'a': transform[0]"));
    CHECK(track(R"("transform": [{"time": 1, "position": [0, 0, 0]},
                                 {"time": 0, "position": [0, 0, 0]}])")
              .contains("transform[1]: the times ascend"));
    CHECK(track(R"("transform": [{"time": 0, "position": [0, 0, 0]},
                                 {"time": 1, "rotation": [0, 0, 0, 1]}])")
              .contains("transform[1]"));
    CHECK(track(R"("transform": [{"time": 0, "rotation": [0, 0, 0, 0]}])").contains("quaternion"));
    CHECK(track(R"("lens": [{"time": 0, "verticalFov": 4}])").contains("lens[0]"));
    CHECK(track(R"("lens": [{"time": 0, "ev100": 4, "ease": "fast"}])").contains("ease"));
    CHECK(track(R"("animation": [{"time": 0, "clip": "a", "state": "b"}])")
              .contains("unknown key 'clip'"));
    CHECK(track(R"("sound": [{"time": 0, "sound": "bell"}])").contains("GUID"));
    CHECK(track(R"("message": [{"time": 0}])").contains("message[0]"));
}
