// SPDX-License-Identifier: Apache-2.0
// Gate P-teleport (docs/gameplay.md §10), on a model that a script spawns, and the loading of a
// level a few assets at a time.
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::test {
namespace {

using runtime::World;

constexpr platform::Extent kExtent{320, 180};

} // namespace

TEST_CASE("a spawned prefab is drawn, and a teleport leaves no motion") {
    const kagami::test::ScratchDir scratch("prefab");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const Guid crate = deriveGuid(Guid{}, "prefab-crate");
    const Guid prefab = deriveGuid(Guid{}, "prefab-scene");
    writeText(source / "crate.procmesh.json", R"({"shape": "box"})");
    writeText(source / "crate.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(crate)));
    writeText(source / "crate.scene.json",
              std::format(R"({{"schema_version": {}, "entities": [{{"id": 1, "components": {{)"
                          R"("Transform": {{}}, "Model": {{"asset": "{}"}}}}}}]}})",
                          runtime::kSchemaVersion, toString(crate)));
    writeText(source / "crate.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(prefab)));
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    runtime::SimulationLibrary library = value(runtime::SimulationLibrary::open(out), "open");
    World world{value(World::create(runtime::Registry{}, nullptr, &library), "World::create")};
    unwrap(world.apply(runtime::SetCamera{.camera = {.position = {0.0, 0.0, 4.0}}}), "camera");
    unwrap(world.apply(runtime::SetScript{.name = "mover",
                                          .source = std::format(R"(
function tick(self)
    if kagami.tick() == 0 then kagami.spawn("{}", {{ name = "crate" }}) end
    local crate = kagami.find("crate")
    if kagami.tick() == 1 then kagami.set(crate, "Transform", {{ position = {{0.2, 0, 0}} }}) end
    if kagami.tick() == 2 then kagami.teleport(crate, {{ position = {{-0.5, 0, 0}} }}) end
end)",
                                                                toString(prefab))}),
           "script");
    runtime::Script script;
    std::ranges::copy(std::string_view("mover"), script.name.begin());
    unwrap(world.apply(runtime::SpawnEntity{.script = script}), "spawn");
    const std::uint64_t revision = world.revision();
    world.setPaused(true); // Frames show the last tick, not a time between two.
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    // The placement of the crate after a tick, and how many pixels moved.
    const auto frame = [&] {
        world.tick();
        unwrap(assets.loadPrefabs(*f.renderer, library), "loadPrefabs");
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        REQUIRE(desc.instances.size() == 1);
        unwrap(f.renderer->renderFrame(
                   desc, {.extent = kExtent, .readbacks = renderer::Readback::Motion}),
               "renderFrame");
        const renderer::FrameReadback last = value(f.renderer->readback(), "readback");
        std::size_t moved = 0;
        for (std::size_t i = 0; i < last.motion.size(); i += 2) {
            moved += std::hypot(last.motion[i], last.motion[i + 1]) > 0.05F ? 1U : 0U;
        }
        return std::pair(desc.instances[0].current.position.x, moved);
    };
    CHECK(frame() == std::pair(0.0, std::size_t{0}));
    const auto pushed = frame();
    CHECK(pushed.first == doctest::Approx(0.2));
    CHECK(pushed.second > 50);
    const auto teleported = frame();
    CHECK(teleported.first == doctest::Approx(-0.5));
    CHECK(teleported.second == 0);
    CHECK(world.scriptErrors().empty());
    CHECK(world.revision() == revision); // Nothing reset the history of the frame.
    unwrap(f.device->waitIdle(), "waitIdle");
}

TEST_CASE("a level preloads the models of its prefabs one after another") {
    const kagami::test::ScratchDir scratch("preload");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const auto scene = [&](std::string_view name, std::string_view preload) {
        const Guid model = deriveGuid(Guid{}, std::format("{}-model", name));
        const Guid guid = deriveGuid(Guid{}, name);
        writeText(source / std::format("{}.procmesh.json", name), R"({"shape": "box"})");
        writeText(source / std::format("{}.procmesh.json.meta.json", name),
                  std::format(R"({{"guid": "{}"}})", toString(model)));
        writeText(source / std::format("{}.scene.json", name),
                  std::format(R"({{"schema_version": {}, "entities": [{{"id": 1, "components": {{)"
                              R"("Transform": {{}}, "Model": {{"asset": "{}"}}}}}}]}})",
                              runtime::kSchemaVersion, toString(model)));
        writeText(source / std::format("{}.scene.json.meta.json", name),
                  std::format(R"({{"guid": "{}", "preload": ["{}"]}})", toString(guid),
                              toString(deriveGuid(Guid{}, preload))));
        return guid;
    };
    const Guid hall = scene("hall", "coin");
    const Guid coin = scene("coin", "hall"); // A cycle ends.
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    const auto step = [&](const Guid& level) {
        const runtime::LoadProgress progress =
            value(assets.preload(*f.renderer, level, 0.0), "preload");
        return std::pair(progress.loaded, progress.total);
    };
    CHECK(step(hall) == std::pair(std::size_t{1}, std::size_t{2}));
    CHECK(step(hall) == std::pair(std::size_t{2}, std::size_t{2}));
    CHECK(step(coin) == std::pair(std::size_t{2}, std::size_t{2}));
    CHECK_FALSE(assets.preload(*f.renderer, deriveGuid(Guid{}, "hall-model"), 0.0).has_value());
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
