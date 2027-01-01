// SPDX-License-Identifier: Apache-2.0
// A scene lit by a cooked environment map (docs/rendering.md §4.4), from the source files to the
// frame, and the map's re-cook.
#include "cooker_fixtures.hpp"
#include "hdr_file.hpp"
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cooker.hpp>
#include <doctest/doctest.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string_view>
#include <vector>

namespace kagami::test {

TEST_CASE("a cooked environment map lights the frame and follows its re-cook") {
    const ScratchDir scratch("environment-map-test");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    const Guid sky = deriveGuid(Guid{}, "environment-map-sky");
    const Guid scene = deriveGuid(Guid{}, "environment-map-scene");
    std::filesystem::create_directories(source);
    // Uniform but for the zenith, which the camera does not see. The cooked image ends at the
    // largest half, so only another ratio of the two makes another image.
    const auto writeSky = [&](float radiance, float zenith) {
        unwrap(
            platform::writeFileAtomic(
                source / "sky.hdr",
                hdrOf(64, 32, [=](int x, int y) { return x == 0 && y == 0 ? zenith : radiance; })),
            "writeFileAtomic");
    };
    writeSky(2.0F, 2.0F);
    writeText(source / "sky.hdr.meta.json",
              std::format(R"({{"guid": "{}", "role": "environment"}})", toString(sky)));
    writeText(source / "sky.scene.json",
              std::format(R"({{"schema_version": 29, "resources": {{"Environment": )"
                          R"({{"mode": "Map", "map": "{}", "strength": 3, "rotation": 0.5}}}}, )"
                          R"("entities": []}})",
                          toString(sky)));
    writeText(source / "sky.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(scene)));
    CHECK(cook(source, out).misses == 2);

    const RendererFixture fixture;
    renderer::Renderer& renderer = *fixture.renderer;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    runtime::World world{value(
        runtime::World::create(value(assets.loadScene(renderer, scene), "loadScene")), "World")};
    auto builder = value(runtime::FrameBuilder::create(renderer), "FrameBuilder");
    const auto background = [&] {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        renderer::FrameDesc desc = value(builder.build(world, assets, renderer), "build");
        desc.resetHistory = true; // Of a sky that changes at once.
        CHECK((desc.environment.mode == renderer::EnvironmentMode::Map));
        CHECK(desc.environment.rotation == 0.5F);
        unwrap(renderer.renderFrame(desc, {.extent = {.width = 16, .height = 16},
                                           .readbacks = renderer::Readback::Radiance}),
               "renderFrame");
        return value(renderer.readback(), "readback").radiance.front();
    };
    CHECK(background() == doctest::Approx(6.0).epsilon(0.02));

    writeSky(4.0F, 8.0F);
    CHECK(cook(source, out).misses == 1);
    const std::filesystem::path manifest = out / "manifest.bin";
    std::filesystem::last_write_time(manifest, std::filesystem::last_write_time(manifest) +
                                                   std::chrono::seconds(2));
    CHECK(value(assets.reload(renderer), "reload") == 1);
    CHECK(background() == doctest::Approx(12.0).epsilon(0.02));

    // Keep the table with its scene, then release both it and its standalone texture.
    const auto load = [&] {
        return value(assets.loadEnvironment(renderer, sky), "loadEnvironment");
    };
    const auto before = load();
    assets.unload(renderer, value(assets.reach(scene, world.registry(), {}), "reach"));
    const auto retained = load();
    CHECK(retained.table == before.table);
    CHECK(retained.image == before.image);
    assets.unload(renderer, {});
    const auto reloaded = load();
    CHECK(reloaded.table != before.table);
    CHECK(reloaded.image != before.image);
    CHECK(background() == doctest::Approx(12.0).epsilon(0.02));
}

} // namespace kagami::test
