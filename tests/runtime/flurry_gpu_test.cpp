// SPDX-License-Identifier: Apache-2.0
// The Flurry component (docs/rendering.md §9.6) in the frame. Where its copies are is tested in
// flurry_test.cpp.
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/frame_builder.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <numbers>
#include <string_view>

namespace kagami::test {

using runtime::World;

TEST_CASE("the copies of a Flurry throw shadows and move while the simulation runs" *
          doctest::test_suite("gpu-smoke")) {
    const ScratchDir scratch("flurry");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const auto box = [&](std::string_view name, std::string_view corners) {
        const Guid guid = deriveGuid(Guid{}, name);
        const auto path = source / std::format("{}.procmesh.json", name);
        writeText(path, std::format(R"({{"shape": "box", {}}})", corners));
        writeText(path.string() + ".meta.json", std::format(R"({{"guid": "{}"}})", toString(guid)));
        return guid;
    };
    const Guid flake = box("flake", R"("min": [-0.05, -0.01, -0.05], "max": [0.05, 0.01, 0.05])");
    const Guid floor = box("floor", R"("min": [-5, -0.1, -5], "max": [5, 0, 5])");
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    World world{value(World::create(runtime::Registry{}), "World::create")};
    const auto down = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    unwrap(world.apply(
               runtime::SpawnEntity{.light = runtime::Light{.kind = runtime::LightKind::Directional,
                                                            .intensity = 1000.0F,
                                                            .angularRadius = 0.0F},
                                    .transform = {.rotation = down}}),
           "sun");
    unwrap(world.apply(runtime::SpawnEntity{.model = floor}), "floor");
    // The camera hangs below the box of the copies: it sees the floor and their shadows alone.
    const auto look = [&](const runtime::Camera& camera) {
        unwrap(world.apply(runtime::SetCamera{.camera = camera}), "camera");
    };
    look({.position = {0.0, 1.0, 0.0}, .rotation = down});
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    constexpr platform::Extent kExtent{128, 128};
    constexpr double kPixels = 128.0 * 128.0;
    const auto shaded = [&] {
        const renderer::FrameReadback view =
            f.render(value(builder.build(world, assets, *f.renderer), "build"),
                     {.extent = kExtent, .readbacks = renderer::Readback::Radiance}, 32);
        std::size_t dark = 0;
        for (std::size_t i = 0; i < view.radiance.size(); i += 4) {
            dark +=
                view.radiance[i + 1] < 0.5F * 1000.0F * 0.5F / std::numbers::pi_v<float> ? 1U : 0U;
        }
        return static_cast<double>(dark) / kPixels;
    };
    CHECK(shaded() == 0.0);
    unwrap(world.apply(runtime::SpawnEntity{
               .flurry = runtime::Flurry{.asset = flake, .count = 200},
               .transform = {.position = {0.0, 2.5, 0.0}, .scale = {2.0F, 1.0F, 2.0F}}}),
           "flurry");
    const double shade = shaded();
    MESSAGE("shadows on " << shade << " of the floor");
    // 200 plates of 0.1 m x 0.1 m over 4 m², half of that on average as they tumble.
    CHECK(shade > 0.1);
    CHECK(shade < 0.4);

    // How many pixels moved in a frame, after a frame of the same view.
    look({.position = {0.0, 2.5, 3.0}});
    const auto moved = [&](bool edited) {
        renderer::FrameReadback view;
        for (int i = 0; i < 2; ++i) {
            world.tick();
            if (edited) {
                look({.position = {0.0, 2.5, 3.0}});
                builder.keepHistory();
            }
            unwrap(f.device->beginFrame(), "beginFrame");
            unwrap(f.renderer->renderFrame(
                       value(builder.build(world, assets, *f.renderer), "build"),
                       {.extent = kExtent, .readbacks = renderer::Readback::Motion}),
                   "renderFrame");
            view = value(f.renderer->readback(), "readback");
        }
        std::size_t count = 0;
        for (std::size_t i = 0; i < view.motion.size(); i += 2) {
            count += std::hypot(view.motion[i], view.motion[i + 1]) > 0.05F ? 1U : 0U;
        }
        return count;
    };
    CHECK(moved(false) > 200);
    CHECK(moved(true) > 200); // As while an editor drags something else.
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
