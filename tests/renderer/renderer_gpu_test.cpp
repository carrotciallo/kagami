// SPDX-License-Identifier: Apache-2.0
// Renderer GPU tests: VisBuffer ids and culling, picking in a large world, and analytic lighting
// references (furnace, Lambertian plane).

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <numbers>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

[[nodiscard]] std::uint32_t instanceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                       std::uint32_t y) {
    return r.visibility[((std::size_t{y} * r.width) + x) * 2];
}

[[nodiscard]] std::array<float, 3> radianceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                              std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
    return {r.radiance[i], r.radiance[i + 1], r.radiance[i + 2]};
}

/// Two front-facing quads and one back-facing quad in front of a camera at `origin` + 2 m Z.
struct QuadScene {
    std::array<renderer::InstanceDesc, 3> instances;
    renderer::FrameDesc frame;

    QuadScene(const RendererFixture& f, Vec3d origin, bool thirdFacesCamera) {
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId material =
            f.addMaterial({.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}});
        const auto at = [&](double x, double y) {
            return Vec3d{origin.x + x, origin.y + y, origin.z};
        };
        const Quat away = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi);
        const std::array<renderer::Placement, 3> placements{
            placeAt(at(-0.4, 0.0), {0.5F, 0.5F, 1.0F}), placeAt(at(0.4, 0.0), {0.5F, 0.5F, 1.0F}),
            placeAt(at(0.0, 0.6), {0.5F, 0.5F, 1.0F}, thirdFacesCamera ? Quat{} : away)};
        for (std::size_t i = 0; i < instances.size(); ++i) {
            instances[i] = renderer::InstanceDesc{.mesh = quad,
                                                  .material = material,
                                                  .entity = 100 + static_cast<std::uint32_t>(i),
                                                  .current = placements[i],
                                                  .previous = placements[i]};
        }
        const renderer::CameraDesc camera = cameraAt({origin.x, origin.y, origin.z + 2.0});
        frame = renderer::FrameDesc{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .directLighting = false,
                                    .indirectLighting = false};
    }
};

} // namespace

TEST_CASE("visbuffer writes instance ids and culls back faces") {
    for (const bool thirdFacesCamera : {false, true}) {
        CAPTURE(thirdFacesCamera);
        const RendererFixture f;
        const QuadScene scene(f, {}, thirdFacesCamera);
        const auto r = f.render(
            scene.frame, {.extent = kExtent, .readbacks = Readback::Visibility | Readback::Motion});
        // Projected centers: x = 32 +- 11.7 px for the side quads; the top quad spans y 7..21.
        CHECK(instanceAt(r, 20, 32) == 0);
        CHECK(instanceAt(r, 44, 32) == 1);
        CHECK(instanceAt(r, 32, 14) == (thirdFacesCamera ? 2U : gpu::kInvalidInstance));
        CHECK(instanceAt(r, 1, 1) == gpu::kInvalidInstance);
        CHECK(instanceAt(r, 32, 60) == gpu::kInvalidInstance);
        // Static scene and camera: zero motion everywhere covered.
        CHECK(std::abs(r.motion[((32 * std::size_t{64}) + 20) * 2]) < 1.0e-3F);
    }
}

TEST_CASE("pick resolves entity and absolute position far from the origin") {
    // 10'000 km out: camera-relative rendering keeps millimetre precision (Charter §6.3).
    const Vec3d origin{1.0e7, -2.5e6, 4.0e6};
    const RendererFixture f;
    const QuadScene scene(f, origin, true);
    const auto r = f.render(scene.frame, {.extent = kExtent,
                                          .readbacks = Readback::Visibility | Readback::Pick,
                                          .pickPixel = {44, 32}});
    CHECK(instanceAt(r, 20, 32) == 0);
    REQUIRE(r.pick.has_value());
    const renderer::PickHit pick = r.pick.value_or(renderer::PickHit{});
    CHECK(pick.hit);
    CHECK(pick.entity == 101);
    // Pixel 44 is ~0.01 m left of the quad center at x = +0.4.
    CHECK(std::abs(pick.position.x - (origin.x + 0.4)) < 0.05);
    CHECK(std::abs(pick.position.y - origin.y) < 0.05);
    CHECK(std::abs(pick.position.z - origin.z) < 1.0e-3);
}

TEST_CASE("white furnace: a convex Lambertian sphere matches the environment") {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({});
    const std::array instances{renderer::InstanceDesc{
        .mesh = sphere, .material = white, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});
    constexpr float kEnvironment = 1.0F; // A5a: uniform L = 1.
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .environment = {kEnvironment, kEnvironment, kEnvironment},
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(
        frame, {.extent = kExtent, .readbacks = Readback::Radiance | Readback::Visibility}, 4);
    std::uint32_t covered = 0;
    float worst = 0.0F;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            covered += instanceAt(r, x, y) == 0 ? 1U : 0U;
            for (const float c : radianceAt(r, x, y)) {
                const float e = std::abs(c - kEnvironment) / kEnvironment;
                if (e > 1.0e-3F) {
                    MESSAGE("x=" << x << " y=" << y << " id=" << instanceAt(r, x, y) << " c=" << c);
                }
                worst = std::max(worst, e);
            }
        }
    }
    CHECK(covered > 500);
    CHECK(worst < 1.0e-3F);
}

TEST_CASE("directional light on a Lambertian plane matches albedo * E / pi") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    constexpr float kAlbedo = 0.5F;
    constexpr float kIlluminance = 10.0F;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = gray, .current = place, .previous = place}};
    // Light travels along -Z: normal incidence on the +Z-facing plane.
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = kIlluminance}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 2);
    const float expected = kAlbedo * kIlluminance / std::numbers::pi_v<float>;
    for (const auto& [x, y] : {std::pair{32U, 32U}, std::pair{5U, 5U}, std::pair{60U, 40U}}) {
        CAPTURE(x);
        CAPTURE(y);
        for (const float c : radianceAt(r, x, y)) {
            CHECK(c == doctest::Approx(expected).epsilon(1.0e-3));
        }
    }
}

} // namespace kagami::test
