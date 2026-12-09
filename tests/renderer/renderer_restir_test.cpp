// SPDX-License-Identifier: Apache-2.0
// Gate R-DI (docs/rendering.md §4.2) on a 1000-emissive-triangle scene: ReSTIR DI averaged over
// frames 64-1087 against Converge at 4096 frames, at 480x270 with indirect lighting off on both
// sides so that only direct lighting is compared. The A4 half runs in the runtime suite on the
// cooked Mirror-0 room.

#include "renderer_fixtures.hpp"
#include "restir_gate.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>

namespace kagami::test {
namespace {

/// Deterministic uniform value in [0, 1) for `index` (PCG hash; no platform-dependent
/// distributions).
float unit(std::uint32_t index) {
    std::uint32_t state = (index * 747796405U) + 2891336453U;
    std::uint32_t word = ((state >> ((state >> 28U) + 4U)) ^ state) * 277803737U;
    word = (word >> 22U) ^ word;
    return static_cast<float>(word >> 8U) * (1.0F / 16777216.0F);
}

/// `count` small triangles, 4-12 cm across, scattered under a 5 x 4 m ceiling between 2.2 and
/// 2.6 m and facing down with up to ~25 degrees of tilt.
MeshBuffers makeEmitterField(std::uint32_t count, std::uint32_t seed) {
    MeshBuffers m;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t k = (seed + i) * 8U;
        const Vec3 center{(unit(k) - 0.5F) * 5.0F, ((unit(k + 1) - 0.5F) * 4.0F) + 0.5F,
                          2.2F + (0.4F * unit(k + 2))};
        const float size = 0.04F + (0.08F * unit(k + 3));
        const float angle = 2.0F * kPi * unit(k + 4);
        const Vec3 tilt{0.45F * (unit(k + 5) - 0.5F), 0.45F * (unit(k + 6) - 0.5F), -1.0F};
        const Vec3 n = normalize(tilt);
        const Vec3 t = normalize(cross(n, Vec3{std::cos(angle), std::sin(angle), 0.0F}));
        const Vec3 b = cross(n, t);
        // Counter-clockwise seen from below, so the emitting front face points down.
        const std::array corners{center + (t * size), center + (b * size),
                                 center - ((t + b) * (0.5F * size))};
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        for (const Vec3& p : corners) {
            m.vertices.push_back(gpu::MeshVertex{.position = {p.x, p.y, p.z},
                                                 .normal = {n.x, n.y, n.z},
                                                 .tangent = {t.x, t.y, t.z, 1.0F},
                                                 .uv = {0.0F, 0.0F}});
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2});
    }
    return m;
}

} // namespace

TEST_CASE("R-DI: ReSTIR DI on 1000 emissive triangles against the reference") {
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
    const renderer::MeshId warmField = f.addMesh(makeEmitterField(500, 0));
    const renderer::MeshId coolField = f.addMesh(makeEmitterField(500, 500));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F});
    const renderer::MaterialId glossy = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.5F, 0.3F, 1.0F}, .metallic = 1.0F, .roughness = 0.25F});
    const renderer::MaterialId warm = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {400.0F, 320.0F, 240.0F}});
    const renderer::MaterialId cool = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {200.0F, 280.0F, 400.0F}});
    const renderer::Placement floor = placeAt({}, {10.0F, 10.0F, 1.0F});
    const renderer::Placement wall = placeAt({0.0, 2.5, 2.0}, {10.0F, 4.0F, 1.0F},
                                             quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi));
    // Resting on the floor: the contact shadow is what the p95 check exists for.
    const renderer::Placement ball = placeAt({-0.6, 0.6, 0.5}, {0.5F, 0.5F, 0.5F});
    const renderer::Placement identity = placeAt({});
    const std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = gray, .current = floor, .previous = floor},
        renderer::InstanceDesc{.mesh = quad, .material = gray, .current = wall, .previous = wall},
        renderer::InstanceDesc{
            .mesh = sphere, .material = glossy, .current = ball, .previous = ball},
        renderer::InstanceDesc{
            .mesh = warmField, .material = warm, .current = identity, .previous = identity},
        renderer::InstanceDesc{
            .mesh = coolField, .material = cool, .current = identity, .previous = identity}};
    renderer::CameraDesc camera = cameraAt({0.0, -3.2, 1.4});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 70.0F * kPi / 180.0F);
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .indirectLighting = false};
    const renderer::FrameTarget target{.extent = kGateExtent};

    const renderer::FrameReadback reference =
        renderReference(*f.device, *f.renderer, frame, target);
    const renderer::FrameReadback realtime = renderRealtime(*f.device, *f.renderer, frame, target);
    const GateMetrics m = compareToReference(reference, realtime);
    MESSAGE("R-DI emissive triangles: mean luminance error "
            << m.meanError << ", p95 " << m.p95Error << ", mean FLIP " << m.flip);
    CHECK(m.nonFinite == 0);
    CHECK(m.meanError <= 0.03);
    CHECK(m.p95Error <= 0.15);
    CHECK(m.flip <= 0.04F);
}

} // namespace kagami::test
