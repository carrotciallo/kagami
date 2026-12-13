// SPDX-License-Identifier: Apache-2.0
// M7 gate of the froxel fog (docs/rendering.md §4.5, §13): a sunlit height-fog view with a pillar
// casting light shafts towards the camera, rendered by the real-time path (Temporal) and by the
// reference path tracer (Converge). Mean FLIP must stay within 0.06 (0.057 on RADV; the same view
// without fog scores 0.025).

#include "denoise_gate.hpp"
#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <span>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kViewExtent{.width = 128, .height = 96};

/// Mean FLIP between Temporal (64 frames) and Converge (512 frames) for the fog view.
[[nodiscard]] float fogViewFlip(const RendererFixture& f, const renderer::FogDesc& fog) {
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
                              .fog = fog,
                              .accumulation = renderer::Accumulation::Converge};
    const auto reference =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 512));
    frame.accumulation = renderer::Accumulation::Temporal;
    const auto realtime =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 64));
    return static_cast<float>(meanFlip(reference, realtime, kViewExtent.width, kViewExtent.height));
}

} // namespace

TEST_CASE("M7 froxel fog: sunlit height fog with light shafts against the reference") {
    const RendererFixture f;
    const float flip = fogViewFlip(
        f, {.density = 0.06F, .heightFalloff = 0.15F, .albedo = {0.7F, 0.7F, 0.7F}, .g = 0.4F});
    MESSAGE("fog view mean FLIP " << flip);
    CHECK(flip <= 0.06F);
}

} // namespace kagami::test
