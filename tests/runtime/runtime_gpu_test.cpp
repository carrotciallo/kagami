// SPDX-License-Identifier: Apache-2.0
// Mirror-0 room through the runtime: cooked assets, world simulation and the frame builder
// driving the renderer offscreen under validation.
#include "mirror0_assets.hpp"
#include "renderer_fixtures.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cooker.hpp>
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <ranges>
#include <span>
#include <string>

namespace kagami::test {
namespace {

using runtime::World;

constexpr platform::Extent kExtent{320, 180};
// Rounded up so every frame completes one tick (1/60 s is not a whole number of ns).
constexpr std::uint64_t kTickNs = (1'000'000'000ULL / World::kTicksPerSecond) + 1;

struct RoomFixture : RendererFixture {
    runtime::AssetLibrary assets;
    World world{value(World::create(loadMirror0(*renderer, assets)), "World::create")};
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

TEST_CASE("cooked models hot-reload at a frame boundary") {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "kagami-hot-reload-test";
    std::filesystem::remove_all(root);
    const std::filesystem::path source = root / "source";
    const std::filesystem::path out = root / "out";
    const Guid box = deriveGuid(Guid{}, "hot-reload-box");
    const auto write = [&source](const std::string& name, const std::string& text) {
        std::filesystem::create_directories(source);
        unwrap(platform::writeFileAtomic(source / name,
                                         std::as_bytes(std::span(text.data(), text.size()))),
               "writeFileAtomic");
    };
    const auto cook = [&] {
        auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
        return value(cooker.cookAll(), "cookAll");
    };
    write("box.procmesh.json", R"({"shape": "box"})");
    write("box.procmesh.json.meta.json", std::format(R"({{"guid": "{}"}})", toString(box)));
    write("scene.scene.json",
          std::format(
              R"({{"schema_version": 2, "resources": {{"Camera": {{"position": [0, 0, 3]}}}},)"
              R"( "entities": [{{"id": 1, "components": {{"Transform": {{}}, )"
              R"("Model": {{"asset": "{}"}}}}}}]}})",
              toString(box)));
    write("scene.scene.json.meta.json",
          std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "hot-reload-scene"))));
    CHECK(cook().misses == 2);

    RendererFixture fixture;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    World world{value(World::create(value(assets.loadScene(*fixture.renderer,
                                                           deriveGuid(Guid{}, "hot-reload-scene")),
                                          "loadScene")),
                      "World::create")};
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    const auto frame = [&] {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc =
            value(builder.build(world, assets, *fixture.renderer), "build");
        unwrap(fixture.renderer->renderFrame(
                   desc, {.extent = kExtent,
                          .readbacks = renderer::Readback::Pick,
                          .pickPixel = {kExtent.width / 2, kExtent.height / 2}}),
               "renderFrame");
        return value(fixture.renderer->readback(), "readback");
    };
    CHECK(frame().pick.value_or(renderer::PickHit{}).hit);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0); // Nothing changed.

    const std::uint32_t index = assets.find(box).value_or(0);
    const renderer::MeshId before = assets.at(index).parts.front().mesh;
    write("box.procmesh.json", R"({"shape": "box", "min": [-1, -1, -1], "max": [1, 1, 1]})");
    const cooker::CookStats stats = cook();
    CHECK(stats.misses == 1);
    CHECK(stats.hits == 1);
    // The edit lands between two frames: the next frame draws the re-uploaded mesh.
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 1);
    CHECK(assets.at(index).parts.front().mesh != before);
    CHECK(assets.at(index).boundsMax.x == doctest::Approx(1.0F));
    CHECK(frame().pick.value_or(renderer::PickHit{}).hit);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0);
    std::filesystem::remove_all(root);
}

} // namespace kagami::test
