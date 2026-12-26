// SPDX-License-Identifier: Apache-2.0
// The view of a VirtualCamera in the frame (docs/gameplay.md §7).
#include "renderer_fixtures.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace kagami::test {

TEST_CASE("a camera cut drops the history, a blend keeps it") {
    const RendererFixture f;
    runtime::AssetLibrary assets;
    runtime::World world{value(runtime::World::create(runtime::Registry{}), "World::create")};
    const auto spawn = [&world](const runtime::SpawnEntity& command) {
        unwrap(world.apply(command), "spawn");
    };
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    constexpr std::uint64_t kTick = 1'000'000'000 / runtime::World::kTicksPerSecond;
    // A frame after one tick; its cameras count.
    const auto draw = [&] {
        CHECK(world.advance(kTick + 1) == 1);
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        unwrap(f.renderer->renderFrame(desc, {.extent = {64, 64}}), "renderFrame");
        return desc;
    };
    // The third camera takes the view in its fourth tick, without an edit.
    unwrap(world.apply(runtime::SetScript{.name = "director", .source = R"(function tick(self)
        local count = kagami.get(self, "ScriptState").values[1] + 1
        kagami.set(self, "ScriptState", {values = {count, 0, 0, 0, 0, 0, 0, 0}})
        if count == 4 then kagami.set(self, "VirtualCamera", {active = 1}) end
    end)"}),
           "script");
    runtime::Script director;
    std::ranges::copy(std::string_view("director"), director.name.begin());
    spawn({.virtualCamera = runtime::VirtualCamera{}, .transform = {.position = {1.0, 0.0, 0.0}}});
    CHECK(draw().resetHistory); // The edit.
    CHECK_FALSE(draw().resetHistory);
    spawn({.virtualCamera = runtime::VirtualCamera{.priority = 1},
           .transform = {.position = {2.0, 0.0, 0.0}}});
    spawn(
        {.script = director,
         .scriptState = runtime::ScriptState{},
         .virtualCamera = runtime::VirtualCamera{.priority = 2, .active = 0, .blendSeconds = 0.0F},
         .transform = {.position = {9.0, 0.0, 0.0}}});
    CHECK(draw().resetHistory); // The edit.
    for (int i = 0; i < 2; ++i) {
        const renderer::FrameDesc blending = draw();
        CHECK_FALSE(blending.resetHistory);
        CHECK(blending.previousCamera.position.x < blending.camera.position.x);
        CHECK(blending.camera.position.x < 2.0);
    }
    const renderer::FrameDesc cut = draw();
    CHECK(cut.resetHistory);
    CHECK(cut.camera.position.x == 9.0);
    CHECK(cut.previousCamera.position.x == 9.0);
    CHECK_FALSE(draw().resetHistory);
    unwrap(f.device->waitIdle(), "waitIdle");
}

TEST_CASE("an edit that keeps the history shows as motion") {
    const RendererFixture f;
    runtime::AssetLibrary assets;
    runtime::World world{value(runtime::World::create(runtime::Registry{}), "World::create")};
    world.setPaused(true);
    unwrap(world.apply(runtime::SpawnEntity{
               .light = runtime::Light{.kind = runtime::LightKind::Rect, .intensity = 1.0F},
               .transform = {}}),
           "spawn");
    const runtime::Entity lamp = *world.registry().entities().begin();
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    struct Seen {
        bool reset = false;
        double previous = 0.0;
        double current = 0.0;
    };
    const auto draw = [&] {
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        unwrap(f.renderer->renderFrame(desc, {.extent = {64, 64}}), "renderFrame");
        REQUIRE(desc.instances.size() == 1); // The proxy panel of the light.
        return Seen{desc.resetHistory, desc.instances[0].previous.position.x,
                    desc.instances[0].current.position.x};
    };
    const auto place = [&](double x) {
        unwrap(world.apply(runtime::SetTransform{lamp, {.position = {x, 0.0, 0.0}}}), "move");
    };
    builder.keepHistory(); // There is none yet.
    CHECK(draw().reset);
    place(1.0);
    builder.keepHistory();
    const Seen dragged = draw();
    CHECK_FALSE(dragged.reset);
    CHECK(dragged.previous == 0.0);
    CHECK(dragged.current == 1.0);
    place(2.0);
    const Seen placed = draw();
    CHECK(placed.reset);
    CHECK(placed.previous == 2.0);
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
