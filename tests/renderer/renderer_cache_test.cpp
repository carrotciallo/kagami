// SPDX-License-Identifier: Apache-2.0
// Radiance cache gates (docs/rendering.md §5.1): light that reaches the camera only after several
// bounces off one small, very bright patch.

#include "denoise_gate.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {

TEST_CASE("R-GI: a small bright patch lights its room in full") {
    // A spot's 0.2 m patch at about 500 times the exposed white is the room's only light, like the
    // sun through a narrow window. Capping cache deposits at 64 lost 10 % of it.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 1.0F});
    const Vec3 x{1.0F, 0.0F, 0.0F};
    const Vec3 y{0.0F, 1.0F, 0.0F};
    constexpr Vec3 kWall{2.02F, 2.02F, 1.0F};
    const std::array walls{placeAt({0.0, -1.0, 0.0}, kWall, quatFromAxisAngle(x, -0.5F * kPi)),
                           placeAt({0.0, 1.0, 0.0}, kWall, quatFromAxisAngle(x, 0.5F * kPi)),
                           placeAt({0.0, 0.0, -1.0}, kWall),
                           placeAt({-1.0, 0.0, 0.0}, kWall, quatFromAxisAngle(y, 0.5F * kPi)),
                           placeAt({1.0, 0.0, 0.0}, kWall, quatFromAxisAngle(y, -0.5F * kPi)),
                           placeAt({0.0, 0.0, 1.0}, kWall, quatFromAxisAngle(y, kPi))};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(walls.size());
    for (const renderer::Placement& p : walls) {
        instances.push_back({.mesh = quad, .material = white, .current = p, .previous = p});
    }
    const renderer::LightDesc spot{.type = renderer::LightType::Spot,
                                   .placement = placeAt({0.6, 0.9, 0.6}, {1.0F, 1.0F, 1.0F},
                                                        quatFromAxisAngle(x, -0.5F * kPi)),
                                   .intensity = 8000.0F,
                                   .innerConeAngle = 0.05F,
                                   .outerConeAngle = 0.055F};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.9});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = std::span(&spot, 1),
                                    .environment = {.radiance = {0.0F, 0.0F, 0.0F}}};
    const renderer::FrameTarget target{.extent = kGateExtent,
                                       .readbacks = renderer::Readback::Radiance};
    const std::vector<double> truth =
        radianceLuminance(renderConverge(*f.device, *f.renderer, frame, target, 4096));
    constexpr std::uint32_t kFrames = 128;
    constexpr std::uint32_t kTail = 32;
    double sum = 0.0;
    runTemporal(
        *f.device, *f.renderer, target, kFrames, [&](std::uint32_t) { return frame; },
        [&](std::uint32_t i) {
            return i >= kFrames - kTail ? renderer::Readback::Radiance : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            for (const double l : radianceLuminance(r)) {
                sum += l / kTail;
            }
        });
    double reference = 0.0;
    for (const double l : truth) {
        reference += l;
    }
    MESSAGE("patch-lit room: mean ratio " << sum / reference);
    CHECK(sum / reference >= 0.96);
    CHECK(sum / reference <= 1.04);
}

} // namespace kagami::test
