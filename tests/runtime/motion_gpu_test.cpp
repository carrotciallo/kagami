// SPDX-License-Identifier: Apache-2.0
// An animation graph on the way from its source files to the frame (docs/gameplay.md §6.2).
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "rig_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <vector>

namespace kagami::test {

TEST_CASE("an animation graph poses a model with the clips of its fading states") {
    const kagami::test::ScratchDir scratch("graph-model");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const Guid rig = deriveGuid(Guid{}, "graph-rig");
    const Guid motion = deriveGuid(Guid{}, "graph-motion");
    unwrap(platform::writeFileAtomic(source / "rig.glb", rigGlb()), "write");
    writeText(source / "rig.glb.meta.json", std::format(R"({{"guid": "{}"}})", toString(rig)));
    writeText(source / "rig.animgraph.json", R"({"parameters": ["hurry"],
        "states": [{"name": "Bend", "clip": "bend"}, {"name": "Quick", "clip": "bend", "speed": 12}],
        "transitions": [{"from": "Bend", "to": "Quick", "seconds": 0.2,
                         "when": [{"parameter": "hurry", "above": 0}]}]})");
    writeText(source / "rig.animgraph.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(motion)));
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    runtime::SimulationLibrary library = value(runtime::SimulationLibrary::open(out), "open");
    const std::uint32_t index = value(assets.load(*f.renderer, rig), "load");
    const animation::AnimationSet& set = *assets.at(index).animation;
    runtime::World world{
        value(runtime::World::create(runtime::Registry{}, nullptr, &library), "World::create")};
    unwrap(world.apply(runtime::SetCamera{.camera = {.position = {0.0, 1.5, 2.5}}}), "camera");
    unwrap(world.apply(runtime::SpawnEntity{
               .model = rig,
               .animationGraph = runtime::AnimationGraph{.graph = motion, .parameters = {1.0F}}}),
           "spawn");
    world.setPaused(true); // Frames show the last tick, not a time between two.
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    std::size_t moved = 0;
    // Draws a frame, whose first skin must have the pose of `samples`.
    const auto shows = [&](const std::vector<animation::ClipSample>& samples) {
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        animation::Pose pose;
        if (samples.empty()) {
            set.rest(pose);
        } else {
            set.blend(samples, pose);
        }
        std::vector<gpu::Float3x4> expected(set.skins()[0].joints.size());
        set.skinMatrices(0, pose, expected);
        REQUIRE(desc.poses[0].current.size() == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            for (std::size_t row = 0; row < 3; ++row) {
                const gpu::Float4& a = desc.poses[0].current[i].rows[row];
                const gpu::Float4& b = expected[i].rows[row];
                for (const float error : {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w}) {
                    CHECK(std::abs(error) < 1e-4F);
                }
            }
        }
        unwrap(f.renderer->renderFrame(
                   desc, {.extent = {320, 180}, .readbacks = renderer::Readback::Motion}),
               "renderFrame");
        const renderer::FrameReadback last = value(f.renderer->readback(), "readback");
        moved = 0;
        for (std::size_t i = 0; i < last.motion.size(); i += 2) {
            moved += std::hypot(last.motion[i], last.motion[i + 1]) > 0.05F ? 1U : 0U;
        }
    };
    shows({}); // Before the first tick: the rest pose.
    CHECK(moved == 0);
    for (int i = 0; i < 6; ++i) {
        world.tick();
    }
    // Both states play since the first tick: after 6 ticks the fade of 0.2 s is half over.
    shows({{.clip = 0, .seconds = 0.1, .loop = true, .weight = 0.5F},
           {.clip = 0, .seconds = 1.2, .loop = true, .weight = 0.5F}});
    CHECK(moved > 50);
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
