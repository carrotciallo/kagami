// SPDX-License-Identifier: Apache-2.0
// Sounds over MCP (docs/audio.md §6): scene_describe, audio_source_set and audio_voices.
#include "sound_fixture.hpp"

#include <kagami/agent_mcp/session.hpp>

#include <doctest/doctest.h>

#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>

namespace kagami::agent_mcp {

TEST_CASE("sounds are listed, set on an entity and reported while they are heard") {
    test::SoundAssets sounds;
    runtime::AudioPlayer player = test::makePlayer();
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    const auto spawned = world->apply(
        runtime::SpawnEntity{.name = "radio", .transform = {.position = {0.0, 0.0, -2.0}}});
    REQUIRE(spawned.has_value());
    Session session({.world = &*world, .assets = &sounds.library(), .audio = &player}, Policy{});
    const std::string ramp = toString(test::kRamp);
    CHECK(session.callTool("scene_describe", "{}").json.contains(ramp));

    const auto set = [&](const std::string& sound) {
        return session.callTool("audio_source_set",
                                std::format(R"({{"id":{},"value":{{"sound":"{}","gain":0.5}}}})",
                                            spawned->entity.packed(), sound));
    };
    CHECK(set("00000000-0000-0000-0000-0000000000ff").isError);
    CHECK(session.callTool("audio_voices", "{}").json.contains(R"("voices":[])"));
    CHECK_FALSE(set(ramp).isError);
    player.update(*world, sounds.library(), {}, 0);
    const std::string voices = session.callTool("audio_voices", "{}").json;
    CAPTURE(voices);
    CHECK(voices.contains(R"("name":"radio")"));
    CHECK(
        voices.contains(std::format(R"("sound":"{}.bin","bus":"Effects")", toString(test::kRamp))));
    CHECK(voices.contains(R"("loudness":0.25)"));
}

TEST_CASE("music plays in a state by name and the mix takes single fields") {
    test::SoundAssets sounds;
    runtime::World world = test::makeWorld();
    Session session({.world = &world, .assets = &sounds.library()}, Policy{});
    const std::string score = toString(test::kScore);
    const std::string scene = session.callTool("scene_describe", "{}").json;
    CHECK(scene.contains(std::format(R"("music":[{{"name":"{}.bin")", score)));
    CHECK(scene.contains(std::format(R"("sound_cues":[{{"name":"{}.bin")", toString(test::kCue))));
    const auto play = [&](std::string_view state) {
        return session.callTool("music_play",
                                std::format(R"({{"music":"{}","state":"{}"}})", score, state));
    };
    CHECK(play("wild").json.contains("calm"));
    CHECK_FALSE(play("tense").isError);
    const auto& music = world.registry().resource<runtime::Music>();
    CHECK(music.asset == test::kScore);
    CHECK(runtime::textOf(music.state) == "tense");
    CHECK_FALSE(session.callTool("music_play", "{}").isError);
    CHECK(music.asset.isNull());

    CHECK_FALSE(session.callTool("audio_mix_set", R"({"value":{"music":0.25}})").isError);
    CHECK(world.registry().resource<runtime::AudioMix>().music == 0.25F);
    CHECK(world.registry().resource<runtime::AudioMix>().voice == 1.0F);
    CHECK(session.callTool("audio_mix_set", R"({"value":{"duck":2}})").isError);
}

TEST_CASE("audio_voices says so when the host plays no sound") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    Session session({.world = &*world}, Policy{});
    CHECK(session.callTool("audio_voices", "{}").json.contains("no sound"));
}

} // namespace kagami::agent_mcp
