// SPDX-License-Identifier: Apache-2.0
// Gate A-door (docs/audio.md §9) on the sample scene assets/acoustics: from the cooked sound and
// the door to the samples that an output would play.
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"
#include "sound_fixture.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <cooker.hpp>
#include <doctest/doctest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using runtime::Entity;
using runtime::Registry;
using runtime::World;

/// Radians: the door along the line from the listener to the speaker.
constexpr float kOpen = -1.39F;
/// At least a tick.
constexpr std::uint64_t kFrameNanoseconds = 16'666'667;

[[nodiscard]] Entity find(const Registry& registry, std::string_view name) {
    for (const Entity entity : registry.entities()) {
        if (runtime::nameOf(registry, entity) == name) {
            return entity;
        }
    }
    FAIL("no entity called ", name);
    return {};
}

} // namespace

TEST_CASE("audio gate A-door: the sample scene falls silent when its door closes" *
          doctest::test_suite("gpu-smoke")) {
    const ScratchDir scratch("acoustics");
    auto cooker = value(
        cooker::Cooker::open({.sourceRoot = KAGAMI_ACOUSTICS_SOURCE_DIR, .outDir = scratch.path()}),
        "Cooker::open");
    REQUIRE(value(cooker.cookAll(), "cookAll").failed == 0);
    const RendererFixture fixture;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(scratch.path()), "open");
    const Guid scene = parseGuid(KAGAMI_ACOUSTICS_SCENE).value_or(Guid{});
    Registry registry = value(assets.loadScene(*fixture.renderer, scene), "loadScene");
    const Entity door = find(registry, "door");
    registry.get<runtime::Spin>(door)->radiansPerSecond = 0.0F;
    World world = value(World::create(std::move(registry)), "World::create");
    auto builder = value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    runtime::AudioPlayer player = makePlayer();

    /// Runs `count` frames and returns the loudness of what they play.
    const auto frames = [&](int count) {
        std::vector<float> block(std::size_t{2} * 800);
        double sum = 0.0;
        for (int i = 0; i < count; ++i) {
            world.advance(kFrameNanoseconds);
            unwrap(fixture.device->beginFrame(), "beginFrame");
            renderer::FrameDesc frame =
                value(builder.build(world, assets, *fixture.renderer), "build");
            player.update(world, assets, {frame.camera.position, frame.camera.rotation},
                          kFrameNanoseconds, &fixture.renderer->acoustics());
            frame.acousticSources = player.acousticSources();
            frame.deltaSeconds = 1.0F / 60.0F;
            unwrap(fixture.renderer->renderFrame(frame, {.extent = {.width = 64, .height = 64}}),
                   "renderFrame");
            player.render(block);
            for (const float sample : block) {
                sum += static_cast<double>(sample) * sample;
            }
        }
        return std::sqrt(sum / (static_cast<double>(count) * static_cast<double>(block.size())));
    };
    const auto turnDoor = [&](float angle) {
        runtime::Transform transform = *world.registry().get<runtime::Transform>(door);
        transform.rotation = {0.0F, std::sin(0.5F * angle), 0.0F, std::cos(0.5F * angle)};
        REQUIRE(
            world.apply(runtime::SetTransform{.entity = door, .transform = transform}).has_value());
    };
    const auto gain = [&player] {
        REQUIRE(player.audible().size() == 1);
        return player.audible().front().params.bandGains[1];
    };

    turnDoor(kOpen);
    frames(30);
    CHECK(gain() > 0.9F);
    const double open = frames(120);
    turnDoor(0.0F);
    frames(3);
    CHECK(gain() < 0.05F);
    frames(60); // what the room still returns
    const double closed = frames(120);
    MESSAGE("loudness: open ", open, ", closed ", closed);
    CHECK(closed < 0.35 * open);
    CHECK(closed > 0.0);
    turnDoor(kOpen);
    frames(3);
    CHECK(gain() > 0.9F);
}

} // namespace kagami::test
