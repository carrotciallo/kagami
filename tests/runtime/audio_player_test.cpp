// SPDX-License-Identifier: Apache-2.0
// AudioSource, kagami.play_sound and the player that turns them into voices (docs/audio.md §6),
// gate A-replay among them.
#include "sound_fixture.hpp"

#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

using test::kRamp;
using test::kRampSeconds;
using test::kRampTop;
using test::makePlayer;
using test::SoundAssets;

/// At least a tick: every frame runs one.
constexpr std::uint64_t kFrameNanoseconds = 16'666'667;

World makeWorld() {
    auto world = World::create(Registry{});
    REQUIRE(world.has_value());
    return std::move(*world);
}

Entity spawn(World& world, const AudioSource& source, Vec3d position = {}) {
    const auto spawned = world.apply(
        SpawnEntity{.name = "speaker", .audioSource = source, .transform = {.position = position}});
    REQUIRE(spawned.has_value());
    return spawned->entity;
}

/// Runs `frames` frames of 1/60 s and returns the last sample of the left ear.
float run(World& world, AudioPlayer& player, SoundAssets& assets, int frames) {
    std::vector<float> block(std::size_t{2} * 800);
    for (int i = 0; i < frames; ++i) {
        world.advance(kFrameNanoseconds);
        player.update(world, assets.library(), {}, kFrameNanoseconds);
        player.render(block);
    }
    return block[block.size() - 2];
}

/// The time that a sample of the ramp stands for.
double heard(float sample) {
    return static_cast<double>(sample / kRampTop) * kRampSeconds;
}

double timeOf(const World& world, Entity entity) {
    return world.registry().get<AudioSource>(entity)->time;
}

/// An entity whose script plays the ramp on the ticks that `condition` accepts.
void addScript(World& world, std::string_view condition) {
    REQUIRE(world
                .apply(SetScript{.name = "bell",
                                 .source = std::format(R"(
function tick(self)
    if {} then kagami.play_sound("{}", {{ gain = 0.5 }}) end
end)",
                                                       condition, toString(kRamp))})
                .has_value());
}

void spawnScripted(World& world) {
    Script script;
    std::ranges::copy(std::string_view("bell"), script.name.begin());
    REQUIRE(world.apply(SpawnEntity{.name = "bell", .script = script}).has_value());
}

} // namespace

TEST_CASE("a source plays at its time through seeks and pauses, and ends") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    const Entity entity = spawn(world, {.sound = kRamp, .spatial = 0, .playback = Playback::Once});
    const auto follows = [&](float sample) {
        CHECK(std::abs(heard(sample) - timeOf(world, entity)) < 0.1);
        REQUIRE(player.audible().size() == 1);
        CHECK(player.audible().front().source == entity);
    };
    follows(run(world, player, assets, 60));

    AudioSource source = *world.registry().get<AudioSource>(entity);
    source.time = 3.0;
    REQUIRE(world.apply(SetAudioSource{.entity = entity, .source = source}).has_value());
    follows(run(world, player, assets, 10));
    source.time = 0.5;
    REQUIRE(world.apply(SetAudioSource{.entity = entity, .source = source}).has_value());
    follows(run(world, player, assets, 10));

    world.setPaused(true);
    CHECK(run(world, player, assets, 10) == 0.0F);
    CHECK(player.audible().empty());
    world.setPaused(false);
    follows(run(world, player, assets, 20));

    source.time = 3.8;
    REQUIRE(world.apply(SetAudioSource{.entity = entity, .source = source}).has_value());
    CHECK(run(world, player, assets, 30) == 0.0F);
    CHECK(player.audible().empty());
}

TEST_CASE("a source that keeps its pace keeps its voice") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    spawn(world, {.sound = kRamp, .pitch = 1.5F, .spatial = 0});
    // A new voice would fade in from silence.
    float last = run(world, player, assets, 6);
    for (int i = 0; i < 120; ++i) { // over the end of the first loop at 2.7 s
        const float next = run(world, player, assets, 1);
        if (next < last) {
            CHECK(next < 0.02F);
            CHECK(last > 0.45F);
        } else {
            CHECK(next - last < 0.01F);
        }
        last = next;
    }
}

TEST_CASE("the loudest sources are heard, relative to the listener") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    for (int i = 0; i < 80; ++i) {
        spawn(world, {.sound = kRamp}, {0.0, 0.0, -2.0 - i});
    }
    run(world, player, assets, 2);
    REQUIRE(player.audible().size() == audio::kMaxVoices);
    CHECK(player.audible().front().loudness == doctest::Approx(0.5));
    CHECK(player.audible().back().loudness == doctest::Approx(1.0 / 65.0));
    CHECK(player.audible().front().params.position.z == doctest::Approx(-2.0));

    // The listener turns to the left and stands far from the origin of the world.
    World far = makeWorld();
    spawn(far, {.sound = kRamp}, {1.0e6 + 1.0, 0.0, 0.0});
    far.advance(kFrameNanoseconds);
    player.update(
        far, assets.library(),
        {.position = {1.0e6, 0.0, 0.0},
         .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, std::numbers::pi_v<float> / 2)},
        kFrameNanoseconds);
    std::vector<float> block(1600);
    player.render(block); // the voices of the old world end
    player.update(far, assets.library(), {.position = {1.0e6, 0.0, 0.0}}, kFrameNanoseconds);
    REQUIRE(player.audible().size() == 1);
    CHECK(player.audible().front().params.position.x == doctest::Approx(1.0));
}

TEST_CASE("A-replay: a rollback stops the sounds it undoes; other ticks play theirs") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    spawn(world, {.sound = kRamp, .gain = 0.25F, .spatial = 0});
    spawnScripted(world);
    addScript(world, "kagami.tick() == 5 or kagami.tick() == 20");
    const auto started = [&player] {
        return std::ranges::count_if(player.audible(),
                                     [](const AudibleSound& s) { return !s.source.isValid(); });
    };
    run(world, player, assets, 12);
    CHECK(started() == 1);
    const Snapshot snapshot = world.snapshot();
    const std::uint64_t before = world.stateHash();
    run(world, player, assets, 20);
    CHECK(started() == 2);
    const std::uint64_t after = world.stateHash();

    auto restored = World::create(snapshot);
    REQUIRE(restored.has_value());
    CHECK(restored->stateHash() == before);
    player.update(*restored, assets.library(), {}, kFrameNanoseconds);
    CHECK(started() == 1);
    REQUIRE(player.audible().size() == 2);
    CHECK(player.audible().back().source.isValid());
    CHECK(player.audible().back().time == doctest::Approx(12.0 / 60.0).epsilon(0.1));

    // The same ticks play and hash the same; ticks that differ play their own sounds.
    run(*restored, player, assets, 20);
    CHECK(started() == 2);
    CHECK(restored->stateHash() == after);
    auto other = World::create(snapshot);
    REQUIRE(other.has_value());
    addScript(*other, "kagami.tick() % 4 == 0");
    run(*other, player, assets, 20);
    CHECK(started() == 1 + 5);
}

TEST_CASE("play_sound: events of handlers that succeed, undone by a rollback") {
    World world = makeWorld();
    spawnScripted(world);
    const auto starts = [&world] {
        const auto events = world.takeSoundEvents();
        return std::ranges::count_if(
            events, [](const SoundEvent& e) { return std::holds_alternative<SoundStart>(e); });
    };
    addScript(world, "true");
    world.tick();
    CHECK(starts() == 1);
    CHECK(starts() == 0);
    const std::string call = std::format("kagami.play_sound(\"{}\"", toString(kRamp));
    for (const std::string& body :
         {call + ") error('late')", std::string("kagami.play_sound('ramp')"),
          call + ", { gain = 17 })", call + ", { pitch = 0 })", call + ", { volume = 1 })",
          call + ", { position = { 1, 2 } })", "for i = 1, 17 do " + call + ") end"}) {
        CAPTURE(body);
        const std::size_t errors = world.scriptErrors().size();
        REQUIRE(
            world.apply(SetScript{.name = "bell", .source = "function tick(self) " + body + " end"})
                .has_value());
        world.tick();
        CHECK(starts() == 0);
        CHECK(world.scriptErrors().size() == errors + 1);
    }

    addScript(world, "true");
    world.tick();
    REQUIRE(world.begin().has_value());
    const Entity bell = *world.registry().entities().begin();
    REQUIRE(world.apply(CallUiScript{.entity = bell, .function = "tick"}).has_value());
    REQUIRE(world.rollback().has_value());
    const auto events = world.takeSoundEvents();
    REQUIRE(events.size() == 2); // The one of the tick stays.
    CHECK(std::get<SoundStart>(events[0]).tick + 1 == world.tickIndex());
    CHECK(std::get<SoundRewind>(events[1]).tick == world.tickIndex());
}

TEST_CASE("AudioSource: limits") {
    World world = makeWorld();
    const Entity entity = spawn(world, {});
    for (const AudioSource& bad :
         {AudioSource{.time = -1.0}, AudioSource{.gain = 17.0F}, AudioSource{.gain = NAN},
          AudioSource{.pitch = 0.0F}, AudioSource{.minDistance = 0.0F}, AudioSource{.playing = 2},
          AudioSource{.spatial = 2}}) {
        CHECK_FALSE(world.apply(SetAudioSource{.entity = entity, .source = bad}).has_value());
        CHECK_FALSE(world.apply(SpawnEntity{.audioSource = bad}).has_value());
    }
}

} // namespace kagami::runtime
