// SPDX-License-Identifier: Apache-2.0
// M7 gate of the froxel fog (docs/rendering.md §4.5, §13): a sunlit height-fog view with a pillar
// casting light shafts towards the camera, rendered by the real-time path (Temporal) and by the
// reference path tracer (Converge). Mean FLIP must stay within 0.03 (0.024 on RADV; the same view
// without fog scores 0.025).

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kViewExtent{.width = 128, .height = 96};
constexpr renderer::FogDesc kFog{
    .density = 0.06F, .heightFalloff = 0.15F, .albedo = {0.7F, 0.7F, 0.7F}, .g = 0.4F};

/// Mean FLIP between Temporal (64 frames) and Converge (512 frames) for the fog view.
[[nodiscard]] float fogViewFlip(const RendererFixture& f, std::vector<std::uint8_t>& reference) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId clay = f.addMaterial(
        {.baseColorFactor = {0.7F, 0.45F, 0.3F, 1.0F}, .metallic = 0.0F, .roughness = 0.5F});
    const renderer::Placement ground = placeAt({0.0, 0.0, -10.0}, {40.0F, 40.0F, 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const renderer::Placement pillar = placeAt({-1.5, 2.0, -6.0}, {1.0F, 4.0F, 1.0F});
    const renderer::Placement ball = placeAt({1.2, 0.6, -4.0}, {0.6F, 0.6F, 0.6F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = ground, .previous = ground},
        renderer::InstanceDesc{
            .mesh = box, .material = gray, .current = pillar, .previous = pillar},
        renderer::InstanceDesc{
            .mesh = sphere, .material = clay, .current = ball, .previous = ball}};
    // The sun shines down and towards the camera, past the pillar: shafts in forward scattering.
    const renderer::LightDesc sun{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -2.676F)),
        .intensity = 3.0F};
    renderer::CameraDesc camera = cameraAt({0.0, 1.6, 0.0});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.08F);
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = std::span(&sun, 1),
                              .environment = {.radiance = {0.3F, 0.3F, 0.3F}},
                              .fog = kFog};
    const renderer::FrameTarget target{.extent = kViewExtent, .readbacks = Readback::Display};
    if (reference.empty()) {
        frame.accumulation = Accumulation::Converge;
        reference = displayBytes(f.render(frame, target, 512));
    }
    frame.accumulation = Accumulation::Temporal;
    const auto realtime = displayBytes(f.render(frame, target, 64));
    return static_cast<float>(meanFlip(reference, realtime, kViewExtent.width, kViewExtent.height));
}

struct FlashStats {
    int flashes = 0;
    double worstRatio = 0.0;
    double worstExcursion = 0.0;
    std::uint32_t longestRun = 0;
};

[[nodiscard]] FlashStats measureDarkRoomFlashes(const RendererFixture& f,
                                                renderer::FrameDesc frame) {
    constexpr std::uint32_t kRuns = 8;
    constexpr platform::Extent kExtent{.width = 480, .height = 270};
    constexpr std::uint32_t kWarmUp = 64;
    constexpr std::uint32_t kFrames = 264;
    constexpr std::uint32_t kObserved = kFrames - kWarmUp;
    constexpr std::size_t kBlock = 3;
    constexpr std::size_t kColumns = kExtent.width / kBlock;
    constexpr std::size_t kBlocks = kColumns * (kExtent.height / kBlock);
    FlashStats stats;
    for (std::uint32_t run = 0; run < kRuns; ++run) {
        std::vector<double> highest(kBlocks);
        std::vector<double> total(kBlocks);
        std::vector<std::vector<double>> series(kObserved, std::vector<double>(kBlocks));
        runTemporal(
            *f.device, *f.renderer, {.extent = kExtent}, kFrames,
            [&](std::uint32_t) { return frame; },
            [](std::uint32_t i) { return i < kWarmUp ? Readback::None : Readback::Radiance; },
            [&](std::uint32_t i, const renderer::FrameReadback& r) {
                const std::vector<double> l = radianceLuminance(r);
                auto& sum = series.at(i - kWarmUp);
                for (std::size_t p = 0; p < l.size(); ++p) {
                    sum.at((((p / kExtent.width) / kBlock) * kColumns) +
                           ((p % kExtent.width) / kBlock)) += l[p];
                }
                for (std::size_t b = 0; b < kBlocks; ++b) {
                    highest.at(b) = std::max(highest.at(b), sum.at(b));
                    total.at(b) += sum.at(b);
                }
            },
            run * kFrames);
        for (std::size_t b = 0; b < kBlocks; ++b) {
            const double mean = total.at(b) / kObserved;
            if (mean <= 0.0) {
                continue;
            }
            stats.worstRatio = std::max(stats.worstRatio, highest.at(b) / mean);
            if (highest.at(b) * kObserved <= 1.1 * total.at(b)) {
                continue;
            }
            ++stats.flashes;
            stats.worstExcursion =
                std::max(stats.worstExcursion, (highest.at(b) - mean) / (kBlock * kBlock));
            std::uint32_t streak = 0;
            for (std::uint32_t t = 0; t < kObserved; ++t) {
                streak = series.at(t).at(b) > 1.1 * mean ? streak + 1 : 0;
                stats.longestRun = std::max(stats.longestRun, streak);
            }
        }
    }
    return stats;
}

} // namespace

TEST_CASE("M7 froxel fog: sunlit height fog with light shafts against the reference") {
    std::vector<std::uint8_t> reference;
    {
        const RendererFixture f;
        const float flip = fogViewFlip(f, reference);
        MESSAGE("High fog view mean FLIP " << flip);
        CHECK(flip <= 0.03F);
    }
    {
        const RendererFixture f(
            {}, {.shaderDirectory = KAGAMI_SHADER_DIR, .fogGrid = renderer::FogGrid::Medium});
        const float flip = fogViewFlip(f, reference);
        MESSAGE("Medium fog view mean FLIP " << flip);
        CHECK(flip <= 0.03F);
    }
    {
        const RendererFixture f(
            {}, {.shaderDirectory = KAGAMI_SHADER_DIR, .fogGrid = renderer::FogGrid::Ultra});
        const float flip = fogViewFlip(f, reference);
        MESSAGE("Ultra fog view mean FLIP " << flip);
        CHECK(flip <= 0.03F);
    }
}

// Fog and walls light each other. The cells that the first frame trains must hold the fog's share:
// they and the histories keep that frame's error for dozens of frames. Later, the light of the
// denser fog comes mostly from air the camera does not see.
TEST_CASE("M7 froxel fog: a closed room has the reference's light, soon after a reset and later") {
    const RendererFixture f;
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 0.9F});
    const renderer::MeshId quad = f.addMesh(makeQuad());
    std::vector<renderer::InstanceDesc> instances;
    const auto wall = [&](Vec3d center, Vec3 axis, float angle) {
        const auto p = placeAt(center, {6.0F, 6.0F, 1.0F}, quatFromAxisAngle(axis, angle));
        instances.push_back({.mesh = quad, .material = white, .current = p, .previous = p});
    };
    wall({0.0, 0.0, -3.0}, {0.0F, 1.0F, 0.0F}, 0.0F);
    wall({0.0, 0.0, 3.0}, {0.0F, 1.0F, 0.0F}, kPi);
    wall({-3.0, 0.0, 0.0}, {0.0F, 1.0F, 0.0F}, 0.5F * kPi);
    wall({3.0, 0.0, 0.0}, {0.0F, 1.0F, 0.0F}, -0.5F * kPi);
    wall({0.0, -3.0, 0.0}, {1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    wall({0.0, 3.0, 0.0}, {1.0F, 0.0F, 0.0F}, 0.5F * kPi);
    const renderer::LightDesc lamp{.type = renderer::LightType::Spot,
                                   .placement = placeAt({0.0, 1.5, 0.0}),
                                   .intensity = 20.0F,
                                   .radius = 0.05F};
    const auto camera = cameraAt({0.0, 0.0, 2.5});
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = camera,
        .instances = instances,
        .lights = std::span(&lamp, 1),
        .fog = {
            .density = 0.05F, .heightFalloff = 0.0F, .albedo = {0.95F, 0.95F, 0.95F}, .g = 0.4F}};
    const renderer::FrameTarget target{.extent = kViewExtent, .readbacks = Readback::Radiance};
    const auto mean = [&](Accumulation accumulation, std::uint32_t frames) {
        frame.accumulation = accumulation;
        const std::vector<double> l = radianceLuminance(f.render(frame, target, frames));
        return std::accumulate(l.begin(), l.end(), 0.0) / static_cast<double>(l.size());
    };
    const double young = mean(Accumulation::Temporal, 4) / mean(Accumulation::Converge, 256);
    MESSAGE("Closed fog room: frame 4 has " << young << " of the reference's light");
    // Measured 0.955; 0.849 while the cache trained before the first fog volume.
    CHECK(std::abs(young - 1.0) <= 0.07);

    frame.fog.density = 0.3F;
    frame.fog.albedo = {0.5F, 0.5F, 0.5F};
    const double settled = mean(Accumulation::Temporal, 64) / mean(Accumulation::Converge, 256);
    MESSAGE("Closed fog room, dense: frame 64 has " << settled << " of the reference's light");
    // Measured 1.008; 1.117 while points outside the froxel volume read its edge.
    CHECK(std::abs(settled - 1.0) <= 0.05);

    frame.fog.albedo = {1.0F, 1.0F, 1.0F};
    const double dense = mean(Accumulation::Temporal, 768) / mean(Accumulation::Converge, 256);
    MESSAGE("Closed fog room, dense albedo 1: frame 768 has " << dense
                                                              << " of the reference's light");
    // 0.918. Before the network 0.933 to 0.937 over four seeds of the fog's random numbers (#308).
    CHECK(std::abs(dense - 1.0) <= 0.1);
}

// The sunlit air at this room's window is outside the view: only the radiance cache's fog cells
// hold its light, and after a cut they are empty.
TEST_CASE("M7 froxel fog: a room lit from beside the view soon has the reference's light") {
    const RendererFixture f;
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 0.9F});
    const renderer::MeshId box = f.addMesh(makeBox());
    std::vector<renderer::InstanceDesc> instances;
    const auto wall = [&](Vec3d center, Vec3 size) {
        const auto p = placeAt(center, size);
        instances.push_back({.mesh = box, .material = white, .current = p, .previous = p});
    };
    wall({0.0, 0.0, -3.1}, {6.4F, 6.4F, 0.2F});
    wall({0.0, 0.0, 3.1}, {6.4F, 6.4F, 0.2F});
    wall({-3.1, 0.0, 0.0}, {0.2F, 6.4F, 6.4F});
    wall({0.0, -3.1, 0.0}, {6.4F, 0.2F, 6.4F});
    wall({0.0, 3.1, 0.0}, {6.4F, 0.2F, 6.4F});
    // A window of 2 m x 2 m in the wall to the right.
    wall({3.1, 0.0, -2.1}, {0.2F, 6.4F, 2.2F});
    wall({3.1, 0.0, 2.1}, {0.2F, 6.4F, 2.2F});
    wall({3.1, -2.1, 0.0}, {0.2F, 2.2F, 2.0F});
    wall({3.1, 2.1, 0.0}, {0.2F, 2.2F, 2.0F});
    const Quat down = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.6F);
    const renderer::LightDesc sun{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                             quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * kPi) * down),
        .intensity = 20.0F};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0});
    camera.rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.6F); // Away from the window.
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = camera,
        .instances = instances,
        .lights = std::span(&sun, 1),
        .environment = {.radiance = {3.0F, 3.0F, 3.0F}},
        .fog = {
            .density = 0.02F, .heightFalloff = 0.05F, .albedo = {0.95F, 0.95F, 0.95F}, .g = 0.6F}};
    const renderer::FrameTarget target{.extent = {480, 270}, .readbacks = Readback::Radiance};
    const auto mean = [](const renderer::FrameReadback& r) {
        const std::vector<double> l = radianceLuminance(r);
        return std::accumulate(l.begin(), l.end(), 0.0) / static_cast<double>(l.size());
    };
    // A single frame 32 varies by 5 % with its random numbers: the mean of many cuts.
    constexpr std::uint32_t kFrames = 32;
    constexpr std::uint32_t kCuts = 32;
    double light = 0.0;
    for (std::uint32_t cut = 0; cut < kCuts; ++cut) {
        runTemporal(
            *f.device, *f.renderer, target, kFrames, [&](std::uint32_t) { return frame; },
            [](std::uint32_t i) { return i + 1 == kFrames ? Readback::Radiance : Readback::None; },
            [&](std::uint32_t, const renderer::FrameReadback& r) { light += mean(r) / kCuts; },
            cut * kFrames);
    }
    frame.accumulation = Accumulation::Converge;
    const double ratio = light / mean(f.render(frame, target, 1024));
    MESSAGE("Fog room, window beside the view: frame 32 has " << ratio << " of the light");
    CHECK(std::abs(ratio - 1.0) <= 0.03);
}

// A still, dark room with a lamp and a small sunlit patch on the floor. Few of the fog's indirect
// rays that hit the patch also sample the sun, and each one left a dot for dozens of frames.
TEST_CASE("M7 froxel fog: no dots flash up in a dark room") {
    const RendererFixture f;
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 0.9F});
    const renderer::MaterialId black = f.addMaterial(
        {.baseColorFactor = {0.01F, 0.01F, 0.01F, 1.0F}, .metallic = 0.0F, .roughness = 0.9F});
    const renderer::MeshId box = f.addMesh(makeBox());
    std::vector<renderer::InstanceDesc> instances;
    const auto wall = [&](Vec3d center, Vec3 size) {
        const auto p = placeAt(center, size);
        instances.push_back({.mesh = box,
                             .material = center.y < -3.0 ? white : black,
                             .current = p,
                             .previous = p});
    };
    wall({0.0, 0.0, -3.1}, {6.4F, 6.4F, 0.2F});
    wall({0.0, 0.0, 3.1}, {6.4F, 6.4F, 0.2F});
    wall({-3.1, 0.0, 0.0}, {0.2F, 6.4F, 6.4F});
    wall({3.1, 0.0, 0.0}, {0.2F, 6.4F, 6.4F});
    wall({0.0, -3.1, 0.0}, {6.4F, 0.2F, 6.4F});
    // A hole of 0.4 m x 0.4 m in the ceiling, behind the camera.
    wall({-1.7, 3.1, 0.0}, {3.0F, 0.2F, 6.4F});
    wall({1.7, 3.1, 0.0}, {3.0F, 0.2F, 6.4F});
    wall({0.0, 3.1, -0.7}, {0.4F, 0.2F, 5.0F});
    wall({0.0, 3.1, 2.9}, {0.4F, 0.2F, 1.4F});
    const std::array lights{
        renderer::LightDesc{
            .type = renderer::LightType::Directional,
            .placement =
                placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi)),
            .intensity = 100.0F},
        renderer::LightDesc{.type = renderer::LightType::Spot,
                            .placement = placeAt({2.0, 2.0, 2.0}),
                            .intensity = 100.0F,
                            .radius = 0.05F}};
    const auto camera = cameraAt({0.0, 0.0, 1.0});
    const renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = camera,
        .instances = instances,
        .lights = lights,
        .fog = {
            .density = 0.05F, .heightFalloff = 0.25F, .albedo = {0.95F, 0.95F, 0.95F}, .g = 0.4F}};
    // Blocks of 3 x 3 pixels that are ever 10 % brighter than their mean over time, in several
    // runs: the brightest one alone depends on the random numbers more than on the fog.
    for (const std::uint32_t giBlock : {1U, 2U}) {
        CAPTURE(giBlock);
        renderer::FrameDesc runFrame = frame;
        runFrame.giBlock = giBlock;
        const FlashStats stats = measureDarkRoomFlashes(f, runFrame);
        MESSAGE("Fog in a dark room (GI block "
                << giBlock << "): " << stats.flashes << " blocks flash, max peak/mean "
                << stats.worstRatio << ", max luminance delta " << stats.worstExcursion
                << ", max duration " << stats.longestRun << " frames");
        CHECK(stats.flashes <= 100);
    }
}

// The history of a moving camera is read between the cells. Air behind a wall must not get into the
// cells in front of it that way: the wall is oblique, so neighboring columns meet it in other
// slices.
TEST_CASE("M7 froxel fog: sunlit air behind a wall stays there when the camera moves") {
    const RendererFixture f;
    const auto placement = placeAt({0.0, 0.0, -6.0}, {40.0F, 40.0F, 0.2F},
                                   quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.7F));
    const renderer::InstanceDesc wall{.mesh = f.addMesh(makeBox()),
                                      .material = f.addMaterial({}),
                                      .current = placement,
                                      .previous = placement};
    // From behind the wall, down towards the camera.
    const renderer::LightDesc sun{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -2.676F)),
        .intensity = 3.0F};
    // Sideways at 1 m/s and 60 Hz.
    const auto mean = [&](std::span<const renderer::InstanceDesc> instances) {
        const auto frameAt = [&](std::uint32_t i) {
            const auto cameraOf = [](std::uint32_t k) {
                return cameraAt({static_cast<double>(k) / -60.0, 0.0, 0.0});
            };
            return renderer::FrameDesc{.camera = cameraOf(i),
                                       .previousCamera = cameraOf(i == 0 ? 0 : i - 1),
                                       .instances = instances,
                                       .lights = std::span(&sun, 1),
                                       .fog = kFog,
                                       .indirectLighting = false};
        };
        constexpr std::uint32_t kFrames = 60;
        std::vector<double> l;
        runTemporal(
            *f.device, *f.renderer, {.extent = kViewExtent}, kFrames, frameAt,
            [](std::uint32_t i) { return i + 1 == kFrames ? Readback::Radiance : Readback::None; },
            [&](std::uint32_t, const renderer::FrameReadback& r) { l = radianceLuminance(r); });
        return std::accumulate(l.begin(), l.end(), 0.0) / static_cast<double>(l.size());
    };
    const double leak = mean(std::span(&wall, 1)) / mean({});
    MESSAGE("Fog in the shade of a wall has " << leak << " of the sunlit fog's light");
    CHECK(leak <= 2e-4); // Measured 7e-5; 5.7e-4 with a trilinear history.
}

TEST_CASE("M7 froxel fog: pass scheduling and history reset in each grid" *
          doctest::test_suite("gpu-smoke")) {
    for (const auto grid :
         {renderer::FogGrid::High, renderer::FogGrid::Medium, renderer::FogGrid::Ultra}) {
        CAPTURE(static_cast<int>(grid));
        const RendererFixture f({}, {.shaderDirectory = KAGAMI_SHADER_DIR, .fogGrid = grid});
        const auto camera = cameraAt({0.0, 1.6, 0.0});
        const auto placement = placeAt({0.0, 1.6, -4.0});
        const renderer::InstanceDesc box{.mesh = f.addMesh(makeBox()),
                                         .material = f.addMaterial({}),
                                         .current = placement,
                                         .previous = placement};
        renderer::FrameDesc frame{.camera = camera,
                                  .previousCamera = camera,
                                  .instances = std::span(&box, 1),
                                  .environment = {.radiance = {0.3F, 0.3F, 0.3F}}};
        const renderer::FrameTarget target{.extent = {80, 45}};
        // No fog, reset and populate history, reuse it, reset again, then Converge.
        constexpr std::array kExpectedFog{false, true, true, true, false};
        for (std::uint32_t i = 0; i < kExpectedFog.size() + rhi::kFramesInFlight; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.fog = i == 0 ? renderer::FogDesc{} : kFog;
            frame.resetHistory = i == 1 || i == 3;
            frame.accumulation = i < 4 ? Accumulation::Temporal : Accumulation::Converge;
            unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
            if (i < rhi::kFramesInFlight) {
                continue;
            }
            const auto rendered = i - rhi::kFramesInFlight;
            CAPTURE(rendered);
            const auto stats = f.renderer->stats();
            const auto ran = [&stats](std::string_view name) {
                return std::ranges::any_of(
                    stats.passes, [name](const rg::PassTiming& pass) { return pass.name == name; });
            };
            const bool fogPasses = kExpectedFog.at(rendered);
            CHECK(ran("encode"));
            CHECK(ran("fog_inject") == fogPasses);
            CHECK(ran("fog_integrate") == fogPasses);
            CHECK(ran("reference_pt") == (rendered == 4));
        }
    }
}

} // namespace kagami::test
