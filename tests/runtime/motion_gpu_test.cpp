// SPDX-License-Identifier: Apache-2.0
// An animation graph on the way from its source files to the frame (docs/gameplay.md §6.2),
// and the feet and limbs of a drawn model (§6.3).
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "rig_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string_view>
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

TEST_CASE("P-ik: the feet of a drawn model stand on a slope and its limbs follow a target") {
    const kagami::test::ScratchDir scratch("ik-model");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const Guid legs = deriveGuid(Guid{}, "ik-legs");
    unwrap(platform::writeFileAtomic(source / "legs.glb", legsGlb()), "write");
    writeText(source / "legs.glb.meta.json",
              std::format(R"({{"guid": "{}"{}}})", toString(legs), kLegs));
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    static_cast<void>(value(assets.load(*f.renderer, legs), "load"));
    runtime::World world{value(runtime::World::create(runtime::Registry{}, nullptr), "create")};
    const auto spawn = [&world](const runtime::SpawnEntity& command) {
        return value(world.apply(command), "spawn").entity;
    };
    // The top of the slope goes through (100, 0, 0) and rises by 20 degrees to +X.
    const float angle = 20.0F * kPi / 180.0F;
    const Vec3 normal{-std::sin(angle), std::cos(angle), 0.0F};
    const auto height = [&](double x) {
        return (x - 100.0) * std::tan(static_cast<double>(angle));
    };
    const runtime::Entity slope =
        spawn({.rigidBody = runtime::RigidBody{.motion = runtime::MotionType::Static,
                                               .halfExtents = {5.0F, 0.5F, 5.0F}},
               .transform = {.position = {100.0 - (0.5 * static_cast<double>(normal.x)),
                                          -0.5 * static_cast<double>(normal.y), 0.0},
                             .rotation = quatFromAxisAngle({0.0F, 0.0F, 1.0F}, angle)}});
    // A loose ball under the left foot does not carry it.
    static_cast<void>(spawn(
        {.rigidBody = runtime::RigidBody{.shape = runtime::ShapeKind::Sphere, .radius = 0.05F},
         .transform = {.position = {100.24, height(100.24) + 0.055, 0.0}}}));
    // Turned about, so its left is at +X, and twice as large.
    const runtime::Entity body =
        spawn({.model = legs,
               .footIk = runtime::FootIk{},
               .transform = {.position = {100.0, 0.0, 0.0},
                             .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi),
                             .scale = {2.0F, 2.0F, 2.0F}}});
    world.setPaused(true);
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    // The joints of a frame, in the world: those of legsGlb().
    struct Joint {
        Vec3d origin;
        Vec3 up;
    };
    const auto draw = [&] {
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        std::vector<Joint> joints;
        for (const gpu::Float3x4& m : desc.poses[0].current) {
            const Vec3 o = animation::originOf(m);
            joints.push_back(
                {.origin = {100.0 - (2.0 * static_cast<double>(o.x)),
                            2.0 * static_cast<double>(o.y), -2.0 * static_cast<double>(o.z)},
                 .up = {-m.rows[0].y, m.rows[1].y, -m.rows[2].y}});
        }
        unwrap(f.renderer->renderFrame(desc, {.extent = {64, 64}}), "renderFrame");
        return joints;
    };
    const auto set = [&world](const auto& command) { unwrap(world.apply(command), "set"); };

    std::vector<Joint> joints = draw();
    REQUIRE(joints.size() == 7);
    for (const std::size_t foot : {std::size_t{3}, std::size_t{6}}) {
        CAPTURE(foot);
        const Joint& ankle = joints[foot];
        CHECK(length(ankle.up - normal) < 1e-3F);
        const Vec3 up = ankle.up * 0.16F;
        const Vec3d sole = ankle.origin - Vec3d{up.x, up.y, up.z};
        CHECK(std::abs(sole.y - height(sole.x)) < 5e-3);
        CHECK(std::abs(sole.x - (foot == 3 ? 100.24 : 99.76)) < 5e-3);
    }
    CHECK(joints[0].origin.y < 1.95); // The hips follow the lower foot.

    // Half the way, then a slope that is out of reach, then none.
    const double full = joints[0].origin.y;
    set(runtime::SetFootIk{.entity = body, .feet = {.weight = 0.5F}});
    CHECK(draw()[0].origin.y == doctest::Approx((full + 2.0) / 2.0).epsilon(1e-3));
    set(runtime::SetFootIk{.entity = body, .feet = {.reach = 0.05F}});
    CHECK(draw()[0].origin.y == doctest::Approx(2.0));
    set(runtime::SetFootIk{.entity = body, .feet = {}});
    set(runtime::RemoveEntity{.entity = slope});
    CHECK(draw()[0].origin.y == doctest::Approx(2.0));

    // A target pulls the right foot, also over the ground that the feet found.
    runtime::IkTarget target{.model = body};
    std::ranges::copy(std::string_view("right"), target.chain.begin());
    const Vec3d place{99.6, 0.9, 0.5};
    const runtime::Entity handle = spawn({.ikTarget = target, .transform = {.position = place}});
    joints = draw();
    CHECK(std::hypot(joints[6].origin.x - place.x, joints[6].origin.y - place.y,
                     joints[6].origin.z - place.z) < 1e-3);
    CHECK(joints[3].origin.y == doctest::Approx(0.16));
    target.chain = {"tail"}; // Reported once, and the frame goes on.
    set(runtime::SetIkTarget{.entity = handle, .target = target});
    CHECK(draw()[6].origin.y == doctest::Approx(0.16));
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test
