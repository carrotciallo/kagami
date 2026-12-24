// SPDX-License-Identifier: Apache-2.0
// Buses, sound cues and music (docs/gameplay.md §8), gate P-music among them.
#include "sound_fixture.hpp"

#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {
namespace {

using test::kCue;
using test::kFrameNanoseconds;
using test::kHigh;
using test::kHighLevel;
using test::kLow;
using test::kLowLevel;
using test::kRamp;
using test::kScore;
using test::makePlayer;
using test::makeWorld;
using test::run;
using test::SoundAssets;

constexpr float kTolerance = 2.0e-3F;

template <typename C>
void apply(World& world, const C& command) {
    const auto applied = world.apply(command);
    INFO((applied ? std::string{} : applied.error().message));
    REQUIRE(applied.has_value());
}

Entity spawn(World& world, const AudioSource& source) {
    const auto spawned = world.apply(SpawnEntity{.name = "speaker", .audioSource = source});
    REQUIRE(spawned.has_value());
    return spawned->entity;
}

/// An entity whose script runs `body` in every tick.
void addScript(World& world, std::string_view body) {
    apply(world,
          SetScript{.name = "dj", .source = std::format("function tick(self)\n{}\nend", body)});
    Script script;
    std::ranges::copy(std::string_view("dj"), script.name.begin());
    apply(world, SpawnEntity{.name = "dj", .script = script});
}

/// What is heard after each of `frames` frames, as the GUID and pitch of the first sound.
std::vector<std::pair<Guid, float>> listen(World& world, AudioPlayer& player, SoundAssets& assets,
                                           int frames) {
    std::vector<std::pair<Guid, float>> out;
    for (int i = 0; i < frames; ++i) {
        run(world, player, assets, 1);
        REQUIRE_FALSE(player.audible().empty());
        out.emplace_back(player.audible().front().sound, player.audible().front().params.pitch);
    }
    return out;
}

} // namespace

TEST_CASE("the gain of its bus applies to a sound, and speech ducks music and ambience") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    spawn(world, {.sound = kHigh, .spatial = 0, .bus = AudioBus::Ambience});
    CHECK(run(world, player, assets, 30) == doctest::Approx(kHighLevel).epsilon(kTolerance));
    apply(world, SetAudioMix{.mix = {.ambience = 0.5F, .duck = 0.8F}});
    CHECK(run(world, player, assets, 30) == doctest::Approx(0.5F * kHighLevel).epsilon(kTolerance));

    const Entity speech = spawn(world, {.sound = kLow, .spatial = 0, .bus = AudioBus::Voice});
    CHECK(run(world, player, assets, 30) ==
          doctest::Approx((0.5F * 0.2F * kHighLevel) + kLowLevel).epsilon(kTolerance));
    CHECK(player.audible().front().bus == AudioBus::Voice); // By loudness.
    apply(world, RemoveEntity{.entity = speech});
    CHECK(run(world, player, assets, 60) == doctest::Approx(0.5F * kHighLevel).epsilon(kTolerance));

    CHECK_FALSE(world.apply(SetAudioMix{.mix = {.music = 5.0F}}).has_value());
    CHECK_FALSE(world.apply(SetAudioMix{.mix = {.duck = NAN}}).has_value());
}

TEST_CASE("started cues vary, alike in every run, and take over bus and distance") {
    SoundAssets assets({.variants = {{.sound = kLow}, {.sound = kHigh, .weight = 3.0F}},
                        .gain = {.low = 0.5F, .high = 1.0F},
                        .pitch = {.low = 0.9F, .high = 1.1F},
                        .bus = AudioBus::Ui,
                        .maxInstances = 1});
    const auto play = [&] {
        AudioPlayer player = makePlayer();
        World world = makeWorld();
        addScript(world, std::format(R"(kagami.play_sound("{}"))", toString(kCue)));
        const auto out = listen(world, player, assets, 60);
        CHECK(player.audible().front().bus == AudioBus::Ui);
        return out;
    };
    const auto first = play();
    CHECK(play() == first);
    const auto high = std::ranges::count(first, kHigh, &std::pair<Guid, float>::first);
    CHECK(high > 30);
    CHECK(high < 58);
    const auto [low, top] = std::ranges::minmax(first, {}, &std::pair<Guid, float>::second);
    CHECK(low.second >= 0.9F);
    CHECK(top.second <= 1.1F);
    CHECK(top.second - low.second > 0.1F);
}

TEST_CASE("a cue limits how many of it play, and how soon again") {
    SoundAssets assets({.variants = {{.sound = kLow}}, .maxInstances = 3, .cooldownTicks = 10});
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    addScript(world,
              std::format(R"(kagami.play_sound("{0}") kagami.play_sound("{0}"))", toString(kCue)));
    run(world, player, assets, 10);
    CHECK(player.audible().size() == 1);
    run(world, player, assets, 10);
    CHECK(player.audible().size() == 2);
    run(world, player, assets, 60);
    CHECK(player.audible().size() == 3);
}

TEST_CASE("a source keeps the variant of its cue until it starts again") {
    SoundAssets assets(
        {.variants = {{.sound = kRamp}, {.sound = kHigh}}, .pitch = {.low = 0.5F, .high = 2.0F}});
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    const Entity entity = spawn(world, {.sound = kCue, .spatial = 0, .playback = Playback::Loop});
    const auto heard = listen(world, player, assets, 120);
    CHECK(std::ranges::adjacent_find(heard, std::ranges::not_equal_to{}) == heard.end());
    // Its time runs at the pitch of the variant.
    CHECK(player.audible().front().time ==
          doctest::Approx(2.0 * static_cast<double>(heard.front().second)).epsilon(0.01));
    AudioSource source = *world.registry().get<AudioSource>(entity);
    source.pitch = 1.5F; // It stays, although the start is now computed differently.
    apply(world, SetAudioSource{.entity = entity, .source = source});
    CHECK(listen(world, player, assets, 1).front().first == heard.front().first);
    bool changed = false;
    for (int i = 0; i < 8; ++i) {
        source = *world.registry().get<AudioSource>(entity);
        source.time = 0.0;
        apply(world, SetAudioSource{.entity = entity, .source = source});
        changed |= listen(world, player, assets, 20).back() != heard.front();
    }
    CHECK(changed);
}

TEST_CASE("gate P-music: a change of state fades from the next bar line") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    run(world, player, assets, 7);
    apply(world, SetMusic{.asset = kScore});
    CHECK(run(world, player, assets, 30) == doctest::Approx(kLowLevel).epsilon(kTolerance));
    const auto& music = world.registry().resource<Music>();
    apply(world, SetMusic{.asset = kScore, .state = "tense"});
    // Changing one's mind before the bar line leaves what plays alone.
    run(world, player, assets, 10);
    apply(world, SetMusic{.asset = kScore, .state = "calm"});
    apply(world, SetMusic{.asset = kScore, .state = "tense"});

    const auto beat = [&] { return world.tickIndex() - music.startTick; };
    std::uint64_t began = 0;
    float level = 0.0F;
    while (beat() < 200) {
        level = run(world, player, assets, 1);
        if (began == 0 && std::abs(level - kLowLevel) > kTolerance) {
            began = beat();
        }
    }
    CHECK(began >= 120); // 2 s
    CHECK(began <= 122);
    CHECK(level == doctest::Approx(kHighLevel).epsilon(kTolerance));
    CHECK(player.audible().size() == 1);

    // Paused, then on in the same state. Another state on the bar line itself fades at once.
    world.setPaused(true);
    CHECK(run(world, player, assets, 10) == 0.0F);
    world.setPaused(false);
    CHECK(run(world, player, assets, 20) == doctest::Approx(kHighLevel).epsilon(kTolerance));
    while (beat() < 240) {
        run(world, player, assets, 1);
    }
    apply(world, SetMusic{.asset = kScore, .state = "calm"});
    CHECK(run(world, player, assets, 15) < 0.8F * kHighLevel);

    apply(world, SetMusic{});
    CHECK(run(world, player, assets, 10) > 0.1F * kLowLevel); // It fades out too.
    CHECK(run(world, player, assets, 30) == 0.0F);
    CHECK(player.audible().empty());
}

TEST_CASE("a player that starts late shows the music as it should be by then") {
    SoundAssets assets;
    World world = makeWorld();
    apply(world, SetMusic{.asset = kScore, .state = "calm"});
    const auto until = [&world](std::uint64_t tick) {
        while (world.tickIndex() < tick) {
            world.advance(kFrameNanoseconds);
        }
    };
    until(60);
    apply(world, SetMusic{.asset = kScore, .state = "tense"});
    AudioPlayer waiting = makePlayer();
    CHECK(run(world, waiting, assets, 10) == doctest::Approx(kLowLevel).epsilon(kTolerance));
    until(135); // Half of the fade.
    AudioPlayer fading = makePlayer();
    run(world, fading, assets, 1);
    CHECK(fading.audible().size() == 2);
    CHECK(fading.audible().front().loudness == doctest::Approx(0.5F).epsilon(0.1));
    until(200);
    AudioPlayer after = makePlayer();
    CHECK(run(world, after, assets, 10) == doctest::Approx(kHighLevel).epsilon(kTolerance));
}

TEST_CASE("scripts set the mix and the music") {
    World world = makeWorld();
    addScript(world, std::format(R"(
    if kagami.tick() == 3 then
        kagami.mix({{music = 0.25}})
        kagami.mix({{duck = 1}})
        kagami.music("{0}", "tense")
    elseif kagami.tick() == 5 then
        kagami.music("{0}", "calm")
        kagami.mix({{ui = 0}})
        error("undone")
    elseif kagami.tick() == 7 then
        kagami.mix({{Music = 1}})
    end)",
                                 toString(kScore)));
    for (int i = 0; i < 9; ++i) {
        world.tick();
    }
    const auto& mix = world.registry().resource<AudioMix>();
    CHECK(mix.music == 0.25F);
    CHECK(mix.duck == 1.0F);
    CHECK(mix.ui == 1.0F);
    const auto& music = world.registry().resource<Music>();
    CHECK(music.asset == kScore);
    CHECK(textOf(music.state) == "tense");
    CHECK(music.startTick == 3);
    REQUIRE(world.scriptErrors().size() == 2);
    CHECK(world.scriptErrors().back().message.contains("ambience"));
    CHECK_FALSE(world.apply(SetMusic{.asset = kScore, .state = std::string(64, 'a')}).has_value());
}

} // namespace kagami::runtime
