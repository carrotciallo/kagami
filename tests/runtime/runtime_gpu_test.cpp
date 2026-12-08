// SPDX-License-Identifier: Apache-2.0
// Mirror-0 room through the runtime: glTF + procedural assets, world simulation and the frame
// builder driving the renderer offscreen under validation.
#include "renderer_fixtures.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/mirror_scene.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ranges>

namespace kagami::test {
namespace {

using runtime::World;

constexpr platform::Extent kExtent{320, 180};
// Rounded up so every frame completes one tick (1/60 s is not a whole number of ns).
constexpr std::uint64_t kTickNs = (1'000'000'000ULL / World::kTicksPerSecond) + 1;

struct RoomFixture : RendererFixture {
    runtime::AssetLibrary assets;
    World world{value(
        runtime::loadMirrorScene(*renderer, assets, {.modelDirectory = KAGAMI_SAMPLE_MODEL_DIR}),
        "loadMirrorScene")};
    runtime::FrameBuilder builder{value(runtime::FrameBuilder::create(*renderer), "FrameBuilder")};

    /// Advances the world by one frame of wall time and renders it.
    renderer::FrameReadback frame(renderer::Readback readbacks, std::uint64_t elapsed = kTickNs) {
        world.advance(elapsed);
        unwrap(device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *renderer), "build");
        unwrap(renderer->renderFrame(desc, {.extent = kExtent,
                                            .readbacks = readbacks,
                                            .pickPixel = {kExtent.width / 2, kExtent.height / 2}}),
               "renderFrame");
        return value(renderer->readback(), "readback");
    }
};

} // namespace

TEST_CASE("Mirror-0 room loads, simulates and renders with motion and picks") {
    RoomFixture room;
    CHECK(room.assets.assets().size() == 6); // room, plinth, four sample models.
    CHECK(room.world.registry().size() == 11);

    renderer::FrameReadback last;
    for (int i = 0; i < 12; ++i) {
        last = room.frame(renderer::Readback::Radiance | renderer::Readback::Motion |
                          renderer::Readback::Pick);
    }
    CHECK(room.world.tickIndex() == 12);

    // Every pixel is lit and finite; the room is closed, so nothing samples the bare sky except
    // through the window.
    const std::size_t pixels = std::size_t{kExtent.width} * kExtent.height;
    REQUIRE(last.radiance.size() == pixels * 4);
    const bool finite =
        std::ranges::all_of(last.radiance, [](float v) { return std::isfinite(v); });
    CHECK(finite);

    // The spinning BoomBox produces motion; static geometry does not.
    const auto moving =
        std::ranges::count_if(std::views::iota(std::size_t{0}, pixels), [&last](std::size_t p) {
            return std::hypot(last.motion[p * 2], last.motion[(p * 2) + 1]) > 0.01F;
        });
    CHECK(moving > 0);
    CHECK(static_cast<std::size_t>(moving) < pixels / 10);

    REQUIRE(last.pick.has_value());
    const renderer::PickHit hit = last.pick.value_or(renderer::PickHit{});
    CHECK(hit.hit);
    CHECK(room.world.registry().entityAt(hit.entity).isValid());
}

} // namespace kagami::test
