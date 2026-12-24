// SPDX-License-Identifier: Apache-2.0
// AudioSource, kagami.play_sound and the player that turns them into voices (docs/audio.md §6),
// gate A-replay among them.
#include "sound_fixture.hpp"

#include <kagami/core/jobs.hpp>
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

using test::kFrameNanoseconds;
using test::kRamp;
using test::kRampSeconds;
using test::kRampTop;
using test::makePlayer;
using test::makeWorld;
using test::run;
using test::SoundAssets;

Entity spawn(World& world, const AudioSource& source, Vec3d position = {}) {
    const auto spawned = world.apply(
        SpawnEntity{.name = "speaker", .audioSource = source, .transform = {.position = position}});
    REQUIRE(spawned.has_value());
    return spawned->entity;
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

TEST_CASE("a sound that is unloaded while it plays goes on, and is read again when it is needed") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    const Entity entity = spawn(world, {.sound = kRamp, .spatial = 0, .playback = Playback::Once});
    CHECK(std::abs(heard(run(world, player, assets, 30)) - timeOf(world, entity)) < 0.1);
    player.unload({});
    CHECK(std::abs(heard(run(world, player, assets, 30)) - timeOf(world, entity)) < 0.1);
    player.unload({});
    AudioSource source = *world.registry().get<AudioSource>(entity);
    source.time = 0.5;
    REQUIRE(world.apply(SetAudioSource{.entity = entity, .source = source}).has_value());
    CHECK(std::abs(heard(run(world, player, assets, 10)) - timeOf(world, entity)) < 0.1);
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

TEST_CASE("the volumes of the player multiply the mix, and the world does not know them") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    for (const AudioBus bus :
         {AudioBus::Music, AudioBus::Ambience, AudioBus::Effects, AudioBus::Voice, AudioBus::Ui}) {
        spawn(world, {.sound = kRamp, .spatial = 0, .bus = bus});
    }
    const std::uint64_t hash = world.stateHash();
    player.setVolumes({.master = 0.5F, .music = 0.25F, .effects = 0.5F, .voice = 1.0F});
    player.update(world, assets.library(), {}, kFrameNanoseconds);
    CHECK(world.stateHash() == hash);
    REQUIRE(player.audible().size() == 5);
    constexpr std::array kExpected{0.125, 0.25, 0.25, 0.5, 0.25}; // In the order of AudioBus.
    for (const AudibleSound& sound : player.audible()) {
        CHECK(sound.loudness == doctest::Approx(kExpected.at(static_cast<std::size_t>(sound.bus))));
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

TEST_CASE("a spatial sound starts with the acoustics of its place") {
    SoundAssets assets;
    AudioPlayer player = makePlayer();
    World world = makeWorld();
    const Entity entity = spawn(world, {.sound = kRamp, .gain = 0.5F}, {0.0, 0.0, -3.0});
    renderer::Acoustics acoustics;
    std::vector<float> block(std::size_t{2} * 800);
    const auto frame = [&] {
        world.advance(kFrameNanoseconds);
        player.update(world, assets.library(), {}, kFrameNanoseconds, &acoustics);
        player.render(block);
        return player.audible().size();
    };

    CHECK(frame() == 0);
    REQUIRE(player.acousticSources().size() == 1);
    const renderer::AcousticSourceDesc traced = player.acousticSources().front();
    CHECK(traced.entity == entity.index());
    CHECK(traced.position.z == -3.0);
    CHECK(traced.gain == 0.5F);
    CHECK(frame() == 0);
    acoustics.sources = {
        {.key = traced.key, .bandGains = {0.1F, 0.02F, 0.0F}, .reverbSend = 0.25F}};
    CHECK(frame() == 1);
    CHECK(player.audible().front().params.bandGains[1] == 0.02F);
    // A reset in between: the last ones stay.
    acoustics.sources.clear();
    CHECK(frame() == 1);
    CHECK(player.audible().front().params.reverbSend == 0.25F);

    // Without any result it starts after a few frames, in the open.
    REQUIRE(world.apply(RemoveEntity{.entity = entity}).has_value());
    spawn(world, {.sound = kRamp}, {0.0, 0.0, -3.0});
    int waited = 0;
    while (frame() == 0) {
        REQUIRE(++waited < 5);
    }
    CHECK(waited == 3);
    CHECK(player.audible().front().params.bandGains[1] == 1.0F);
}

TEST_CASE("the room answers through the reverb once the renderer knows it") {
    SoundAssets assets;
    auto jobs = JobSystem::create({.workerCount = 1});
    REQUIRE(jobs.has_value());
    // Frames until a source that is heard only by way of the room is loud; at most `limit`.
    const auto framesUntilHeard = [&](JobSystem* worker, float send, bool room, int limit) {
        AudioPlayer player = makePlayer(worker);
        World world = makeWorld();
        spawn(world, {.sound = kRamp, .time = 1.0}, {0.0, 0.0, -1.0});
        world.advance(kFrameNanoseconds);
        renderer::Acoustics acoustics;
        player.update(world, assets.library(), {}, kFrameNanoseconds, &acoustics);
        acoustics.sources = {{.key = player.acousticSources().front().key,
                              .bandGains = {0.0F, 0.0F, 0.0F},
                              .reverbSend = send}};
        auto& reflections = acoustics.reflections.emplace();
        if (room) {
            reflections[2].fill(1.0F);
        }
        std::vector<float> block(std::size_t{2} * 800);
        for (int frame = 0; frame < limit; ++frame) {
            world.advance(kFrameNanoseconds);
            player.update(world, assets.library(), {}, kFrameNanoseconds, &acoustics);
            player.render(block);
            if (std::ranges::any_of(block, [](float s) { return std::abs(s) > 1.0e-3F; })) {
                return frame;
            }
        }
        return limit;
    };
    CHECK(framesUntilHeard(nullptr, 1.0F, true, 30) < 10);
    CHECK(framesUntilHeard(nullptr, 0.0F, true, 30) == 30);
    CHECK(framesUntilHeard(nullptr, 1.0F, false, 30) == 30);
    // Its response is made beside the frames, however long that takes.
    CHECK(framesUntilHeard(jobs->get(), 1.0F, true, 100'000) < 100'000);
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
