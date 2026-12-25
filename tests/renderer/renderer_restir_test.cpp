// SPDX-License-Identifier: Apache-2.0
// Gates R-DI (docs/rendering.md §4.2) and R-GI (§5.3): the real-time path averaged over frames
// 64-1087 against Converge at 4096 frames, at 480x270. R-DI runs on a 1000-emissive-triangle scene
// with indirect lighting off on both sides, so that only direct lighting is compared; R-GI runs on
// a Cornell box with a 5 cm dividing wall and full lighting, at every GI rate (§5.2.1). The A4
// halves run in the runtime suite on the cooked Mirror-0 room.

#include "renderer_fixtures.hpp"
#include "restir_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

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

/// Mean reference luminance over the pixels whose VisBuffer instance is in `mask`.
double maskedLuminance(const renderer::FrameReadback& frame,
                       const std::vector<std::uint32_t>& instances,
                       std::span<const std::uint32_t> mask) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < instances.size(); ++i) {
        if (std::ranges::find(mask, instances[i]) == mask.end()) {
            continue;
        }
        sum += (0.2627 * frame.radiance[i * 4]) + (0.6780 * frame.radiance[(i * 4) + 1]) +
               (0.0593 * frame.radiance[(i * 4) + 2]);
        ++count;
    }
    REQUIRE(count > 0);
    return sum / static_cast<double>(count);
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

TEST_CASE("R-GI: indirect lighting in a Cornell box with a thin dividing wall") {
    // A 2 m box (+Y up, open towards +Z) lit by a ceiling rect light over its left part. A 5 cm
    // wall from the back to z = 0.2 shades the right part, which receives light only through the
    // opening in front of the wall: cache or reuse leaks through the wall would brighten it.
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId red = f.addMaterial(
        {.baseColorFactor = {0.7F, 0.08F, 0.06F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId green = f.addMaterial(
        {.baseColorFactor = {0.1F, 0.6F, 0.08F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId glossy = f.addMaterial(
        {.baseColorFactor = {0.9F, 0.8F, 0.6F, 1.0F}, .metallic = 1.0F, .roughness = 0.3F});
    const Vec3 x{1.0F, 0.0F, 0.0F};
    const Vec3 y{0.0F, 1.0F, 0.0F};
    // makeQuad() faces +Z; these turn it to face +Y, -Y, +X and -X.
    const Quat up = quatFromAxisAngle(x, -0.5F * kPi);
    const Quat down = quatFromAxisAngle(x, 0.5F * kPi);
    const Quat right = quatFromAxisAngle(y, 0.5F * kPi);
    const Quat left = quatFromAxisAngle(y, -0.5F * kPi);
    // Rotated quads map local (X, Y) to: up/down (X, -Z or Z), right/left (-Z or Z, Y). Edges that
    // meet another face run 1 cm past it, so rasterization leaves no crack along the corners.
    const std::array placements{
        placeAt({-0.3425, 0.0, -0.005}, {1.335F, 2.01F, 1.0F}, up), // 0 floor, lit part
        placeAt({0.6675, 0.0, -0.405}, {0.685F, 1.21F, 1.0F}, up),  // 1 floor behind the wall
        placeAt({0.6675, 0.0, 0.6}, {0.685F, 0.8F, 1.0F}, up),      // 2 floor in front of it
        placeAt({0.0, 2.0, -0.005}, {2.02F, 2.01F, 1.0F}, down),    // 3 ceiling
        placeAt({-0.3425, 1.0, -1.0}, {1.335F, 2.02F, 1.0F}, {}),   // 4 back wall, lit part
        placeAt({0.6675, 1.0, -1.0}, {0.685F, 2.02F, 1.0F}, {}),    // 5 back wall behind the wall
        placeAt({-1.0, 1.0, -0.005}, {2.01F, 2.02F, 1.0F}, right),  // 6 red wall
        placeAt({1.0, 1.0, -0.005}, {2.01F, 2.02F, 1.0F}, left),    // 7 green wall
        placeAt({0.275, 1.0, -0.405}, {1.21F, 2.02F, 1.0F}, left),  // 8 divider, lit face
        placeAt({0.325, 1.0, -0.405}, {1.21F, 2.02F, 1.0F}, right), // 9 divider, shaded face
        placeAt({0.3, 1.0, 0.2}, {0.05F, 2.02F, 1.0F}, {}),         // 10 divider, front edge
        placeAt({-0.45, 0.25, -0.2}, {0.25F, 0.25F, 0.25F}, {})};   // 11 glossy ball
    const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(placements.size());
    for (const renderer::Placement& p : placements) {
        instances.push_back(
            renderer::InstanceDesc{.mesh = quad, .material = white, .current = p, .previous = p});
    }
    instances[6].material = red;
    instances[7].material = green;
    instances[11].mesh = sphere;
    instances[11].material = glossy;
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Rect,
        .placement = placeAt({-0.35, 1.99, -0.3}, {}, quatFromAxisAngle(x, -0.5F * kPi)),
        .intensity = 400.0F,
        .size = {0.5F, 0.5F}}};
    const renderer::CameraDesc camera = cameraAt({0.0, 1.0, 3.4});
    const renderer::FrameDesc frame{
        .camera = camera, .previousCamera = camera, .instances = instances, .lights = lights};
    const renderer::FrameTarget target{.extent = kGateExtent};

    const renderer::FrameReadback reference =
        renderReference(*f.device, *f.renderer, frame, target);
    renderer::FrameTarget ids = target;
    ids.readbacks = renderer::Readback::Visibility;
    const renderer::FrameReadback vis = f.render(frame, ids);
    std::vector<std::uint32_t> pixelInstances(vis.visibility.size() / 2);
    for (std::size_t i = 0; i < pixelInstances.size(); ++i) {
        pixelInstances[i] = vis.visibility[i * 2];
    }
    // The floor, back wall and wall face behind the divider.
    const std::array<std::uint32_t, 3> shaded{1, 5, 9};
    const double shadedReference = maskedLuminance(reference, pixelInstances, shaded);

    // Every GI rate (§5.2.1) against the same reference: the sparse tiers trade noise and
    // softness, never bias or leaks through the wall.
    struct Rate {
        renderer::GiRate rate;
        const char* name;
    };
    constexpr std::array kRates{Rate{renderer::GiRate::Full, "full"},
                                Rate{renderer::GiRate::Checkerboard, "checkerboard"},
                                Rate{renderer::GiRate::Quarter, "quarter"}};
    for (const Rate& rate : kRates) {
        // doctest prints a const char* as a pointer.
        const std::string rateName(rate.name);
        CAPTURE(rateName);
        renderer::FrameDesc tier = frame;
        tier.giRate = rate.rate;
        const renderer::FrameReadback realtime =
            renderRealtime(*f.device, *f.renderer, tier, target);
        const GateMetrics m = compareToReference(reference, realtime);
        const double shadedRealtime = maskedLuminance(realtime, pixelInstances, shaded);
        MESSAGE("R-GI Cornell box (" << rateName << "): mean luminance error " << m.meanError
                                     << ", p95 " << m.p95Error << ", mean FLIP " << m.flip
                                     << ", shaded side " << shadedRealtime << " vs reference "
                                     << shadedReference);
        CHECK(m.nonFinite == 0);
        CHECK(m.meanError <= 0.05);
        CHECK(m.p95Error <= 0.20);
        CHECK(m.flip <= 0.06F);
        CHECK(shadedRealtime <= shadedReference * 1.02);
    }
}

TEST_CASE("a lamp close to a surface lights it when the camera is far away") {
    // Shadow rays start off the surface by an amount that grows with the camera's distance. Those
    // of unchanged length ran into the lamp, and the floor below it was black.
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId sphere = f.addMesh(makeSphere(24, 48));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F});
    const renderer::MaterialId glow = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {40.0F, 40.0F, 40.0F}});
    const renderer::Placement floor = placeAt({0.0, -0.25, 0.0}, {9.0F, 0.5F, 9.0F});
    const renderer::Placement lamp = placeAt({0.0, 0.3, 0.0}, {0.15F, 0.15F, 0.15F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = box, .material = gray, .current = floor, .previous = floor},
        renderer::InstanceDesc{
            .mesh = sphere, .material = glow, .current = lamp, .previous = lamp}};
    // The view axis meets the floor below the lamp, which stands 14 pixels above that.
    renderer::CameraDesc camera = cameraAt({20.0, 24.0, 20.0}, 0.06F);
    camera.rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.25F * kPi) *
                      quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -std::atan(24.0F / std::sqrt(800.0F)));
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = {.width = 128, .height = 128},
                                       .readbacks = renderer::Readback::Radiance};
    const auto below = [](const renderer::FrameReadback& r) {
        double sum = 0.0;
        for (std::size_t y = 62; y < 70; ++y) {
            for (std::size_t x = 60; x < 68; ++x) {
                sum += r.radiance[((y * 128) + x) * 4];
            }
        }
        return sum / 64.0;
    };
    const double reference = below(f.render(frame, target, 256));
    frame.accumulation = renderer::Accumulation::Temporal;
    const double realtime = below(f.render(frame, target, 64));
    MESSAGE("below the lamp: real-time " << realtime << ", reference " << reference);
    CHECK(reference > 0.5);
    CHECK(realtime == doctest::Approx(reference).epsilon(0.05));
}

TEST_CASE("the sun lights an open wall without noise") {
    // One sample of the disk brings the light of all of it. Uniform directions, weighed by the limb
    // darkening, left 20 % of noise per frame, which the denoiser turned into a slow, coarse
    // pattern.
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 1.0F});
    const renderer::Placement wall = placeAt({0.0, 0.0, -10.5}, {40.0F, 40.0F, 1.0F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = box, .material = gray, .current = wall, .previous = wall}};
    const renderer::LightDesc sun{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.25F * kPi)),
        .intensity = 10.0F,
        .angularRadius = 0.004654F};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0}, 0.1F);
    const auto r = f.render(
        {.camera = camera,
         .previousCamera = camera,
         .instances = instances,
         .lights = std::span(&sun, 1),
         .indirectLighting = false,
         .accumulation = renderer::Accumulation::Temporal},
        {.extent = {.width = 128, .height = 128}, .readbacks = renderer::Readback::Radiance}, 4);
    double sum = 0.0;
    double squares = 0.0;
    double count = 0.0;
    for (std::size_t y = 16; y < 112; ++y) {
        for (std::size_t x = 16; x < 112; ++x) {
            const double v = r.radiance[((y * 128) + x) * 4];
            sum += v;
            squares += v * v;
            count += 1.0;
        }
    }
    const double mean = sum / count;
    const double noise = std::sqrt(std::max((squares / count) - (mean * mean), 0.0)) / mean;
    MESSAGE("sunlit wall: mean " << mean << ", noise " << noise);
    CHECK(mean > 0.5);
    CHECK(noise < 0.002);
}

} // namespace kagami::test
