// SPDX-License-Identifier: Apache-2.0
// Sources of sound cues and music (docs/gameplay.md §8): what they mean, and what fails.
#include "cook_sound_assets.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/manifest.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;

constexpr std::string_view kA = "00000000-0000-0009-0000-000000000001";
constexpr std::string_view kB = "00000000-0000-0009-0000-000000000002";

/// What `parse` makes of `text`.
auto parsed(std::string_view text, const auto& parse) {
    const auto doc = json::read(text);
    REQUIRE(doc.has_value());
    return parse(yyjson_doc_get_root(doc->get()));
}

std::string cueError(std::string_view members) {
    const auto cue = parsed(std::format("{{{}}}", members), cooker::parseCue);
    return cue ? std::string{} : cue.error().message;
}

std::string musicError(std::string_view members) {
    const auto piece = parsed(std::format("{{{}}}", members), cooker::parseMusicPiece);
    return piece ? std::string{} : piece.error().message;
}

} // namespace

TEST_CASE("a sound cue cooks into what its file describes") {
    const auto cue = parsed(std::format(R"({{
        "variants": [{{"sound": "{0}", "weight": 2}}, {{"sound": "{1}"}}, {{"sound": "{0}"}}],
        "gain": [0.5, 1], "pitch": [0.9, 1.25], "bus": "Voice", "minDistance": 3,
        "maxInstances": 4, "cooldown": 0.1}})",
                                        kB, kA),
                            cooker::parseCue);
    INFO((cue ? std::string{} : cue.error().message));
    REQUIRE(cue.has_value());
    const std::vector<Guid> sounds = cooker::dependenciesOf(*cue);
    REQUIRE(sounds.size() == 2);
    CHECK(toString(sounds.front()) == kA);
    const auto read = runtime::readCue(runtime::writeCue(*cue));
    REQUIRE(read.has_value());
    CHECK(runtime::writeCue(*read) == runtime::writeCue(*cue));
    CHECK(read->variants.front().weight == 2.0F);
    CHECK(read->pitch.high == 1.25F);
    CHECK(read->bus == runtime::AudioBus::Voice);
    CHECK(read->maxInstances == 4);
    CHECK(read->cooldownTicks == 6);
}

TEST_CASE("music cooks into what its file describes, and a scene depends on it") {
    const std::string source = std::format(R"({{"tempo": 90, "beatsPerBar": 3, "fade": 0.25,
        "states": [{{"name": "calm", "sound": "{}"}},
                   {{"name": "tense", "sound": "{}", "gain": 0.5}}]}})",
                                           kA, kB);
    const auto piece = parsed(source, cooker::parseMusicPiece);
    INFO((piece ? std::string{} : piece.error().message));
    REQUIRE(piece.has_value());
    const auto read = runtime::readMusicPiece(runtime::writeMusicPiece(*piece));
    REQUIRE(read.has_value());
    CHECK(runtime::writeMusicPiece(*read) == runtime::writeMusicPiece(*piece));
    CHECK(read->barSeconds() == doctest::Approx(2.0));
    CHECK(read->find("") == &read->states.front());
    REQUIRE(read->find("tense") != nullptr);
    CHECK(read->find("tense")->gain == 0.5F);
    CHECK(read->find("wild") == nullptr);

    const ScratchDir root("cooker-music");
    const std::filesystem::path from = root.path() / "source";
    std::filesystem::create_directories(from);
    const Guid guid = deriveGuid(Guid{}, "music");
    const Guid scene = deriveGuid(Guid{}, "music-scene");
    writeText(from / "theme.music.json", source);
    writeText(from / "theme.music.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(guid)));
    writeText(from / "hall.scene.json",
              std::format(R"({{"schema_version": {}, "entities": [], "resources":
                              {{"Music": {{"asset": "{}", "state": "tense"}}}}}})",
                          runtime::kSchemaVersion, toString(guid)));
    writeText(from / "hall.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(scene)));
    REQUIRE(cook(from, root.path() / "out").failed == 0);
    const auto bytes = platform::readFile(root.path() / "out" / "manifest.bin");
    REQUIRE(bytes.has_value());
    const auto manifest = runtime::readManifest(*bytes);
    REQUIRE(manifest.has_value());
    const auto* music = manifest->find(guid);
    REQUIRE(music != nullptr);
    CHECK(manifest->dependenciesOf(*music).size() == 2);
    CHECK(manifest->dependenciesOf(*manifest->find(scene)).front() == guid);
}

TEST_CASE("malformed cues and music name what is wrong") {
    const std::string one = std::format(R"("variants": [{{"sound": "{}"}}])", kA);
    CHECK(cueError(one).empty());
    CHECK(cueError("").contains("variants"));
    CHECK(cueError(R"("variants": [{"sound": "bell"}])").contains("variants[0].sound"));
    CHECK(cueError(one + R"(, "bus": "Radio")").contains("no bus 'Radio'"));
    CHECK(cueError(one + R"(, "gain": [1, 0.5])").contains("[low, high]"));
    CHECK(cueError(one + R"(, "gain": 1)").contains("an array of 2 numbers"));
    CHECK(cueError(one + R"(, "maxInstances": -1)").contains("maxInstances"));
    CHECK(cueError(one + R"(, "cooldown": 7200)").contains("cooldown"));
    CHECK(cueError(one + R"(, "volume": 1)").contains("unknown key 'volume'"));

    const std::string states = std::format(R"("states": [{{"name": "a", "sound": "{}"}}])", kA);
    CHECK(musicError(states).empty());
    CHECK(musicError("").contains("states"));
    CHECK(musicError(states + R"(, "tempo": 0)").contains("tempo"));
    CHECK(musicError(states + R"(, "beatsPerBar": 0)").contains("beatsPerBar"));
    CHECK(musicError(
              std::format(
                  R"("states": [{{"name": "a", "sound": "{0}"}}, {{"name": "a", "sound": "{0}"}}])",
                  kA))
              .contains("two states are named 'a'"));
    CHECK(musicError(R"("states": [{"name": "a"}])").contains("states[0].sound"));
}
