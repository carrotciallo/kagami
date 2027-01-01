// SPDX-License-Identifier: Apache-2.0
// Orthographic views (docs/orthographic.md): coverage, depth and picking against their closed
// forms, and the Temporal path against Converge in a scene with fog, glass, metal and lamps, still
// and with a camera that pans and turns. Gate D-d has a moving figure in such a view.

#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 192, .height = 128};
constexpr std::uint32_t kFrames = 96;

/// Stands 30 m from the scene, where a perspective view would have LODs, cells and tolerances for
/// that distance; an orthographic one must have those of its pixel size.
[[nodiscard]] renderer::CameraDesc cameraOf(double pan, float turn) {
    const Quat rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.6F + turn) *
                          quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.6F);
    const Vec3 back = rotate(rotation, {0.0F, 0.0F, 30.0F});
    const Vec3 right = rotate(rotation, {1.0F, 0.0F, 0.0F});
    renderer::CameraDesc camera =
        cameraAt({back.x + (pan * right.x), 0.7 + back.y, back.z + (pan * right.z)});
    camera.rotation = rotation;
    camera.orthographicHeight = 4.0F;
    camera.ev100 = -1.0F;
    return camera;
}

struct StillLife {
    std::array<renderer::InstanceDesc, 6> instances;
    std::array<renderer::LightDesc, 1> lights;

    explicit StillLife(const RendererFixture& f) {
        const renderer::MeshId box = f.addMesh(makeBox());
        const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
        const auto matte = [&](std::array<float, 4> color) {
            return f.addMaterial({.baseColorFactor = color, .metallic = 0.0F, .roughness = 0.7F});
        };
        const renderer::MaterialId metal = f.addMaterial(
            {.baseColorFactor = {0.9F, 0.7F, 0.4F, 1.0F}, .metallic = 1.0F, .roughness = 0.25F});
        const renderer::MaterialId glass =
            f.addMaterial({.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F},
                           .metallic = 0.0F,
                           .roughness = 0.0F,
                           .transmission = 1.0F});
        const renderer::MaterialId glow = f.addMaterial(
            {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {40.0F, 24.0F, 10.0F}});
        const auto put = [&](std::size_t i, renderer::MeshId mesh, renderer::MaterialId material,
                             const renderer::Placement& p) {
            instances.at(i) = {.mesh = mesh, .material = material, .current = p, .previous = p};
        };
        put(0, box, matte({0.55F, 0.55F, 0.5F, 1.0F}),
            placeAt({0.0, -0.25, 0.0}, {9.0F, 0.5F, 9.0F}));
        put(1, box, matte({0.3F, 0.5F, 0.7F, 1.0F}),
            placeAt({-1.2, 0.9, -1.2}, {0.9F, 1.8F, 0.9F}));
        put(2, sphere, metal, placeAt({0.6, 0.5, -0.4}, {0.5F, 0.5F, 0.5F}));
        put(3, sphere, glass, placeAt({-0.4, 0.4, 0.9}, {0.4F, 0.4F, 0.4F}));
        put(4, sphere, glow, placeAt({1.6, 0.4, 0.8}, {0.15F, 0.15F, 0.15F}));
        put(5, box, matte({0.7F, 0.3F, 0.25F, 1.0F}),
            placeAt({1.4, 0.3, -1.6}, {0.6F, 0.6F, 0.6F}));
        lights[0] = {.type = renderer::LightType::Directional,
                     .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                          quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.7F) *
                                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.8F)),
                     .intensity = 3.0F,
                     .angularRadius = 0.02F};
    }

    [[nodiscard]] renderer::FrameDesc seenFrom(const renderer::CameraDesc& camera,
                                               const renderer::CameraDesc& before) const {
        return {
            .camera = camera,
            .previousCamera = before,
            .instances = instances,
            .lights = lights,
            .environment = {.radiance = {0.35F, 0.4F, 0.5F}},
            .fog = {
                .density = 0.02F, .heightFalloff = 0.3F, .albedo = {0.8F, 0.8F, 0.8F}, .g = 0.3F}};
    }
};

} // namespace

TEST_CASE("orthographic view: size and position on screen do not depend on the distance") {
    constexpr platform::Extent kSquare{.width = 64, .height = 64};
    for (const double distance : {1.0, 40.0, 900.0}) {
        CAPTURE(distance);
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray = f.addMaterial({});
        // 2 m wide in a view 4 m high, 1 m to the right.
        const renderer::Placement place = placeAt({1.0, 0.0, -distance}, {2.0F, 2.0F, 1.0F});
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = gray, .entity = 7, .current = place, .previous = place}};
        renderer::CameraDesc camera = cameraAt({});
        camera.orthographicHeight = 4.0F;
        const auto r =
            f.render({.camera = camera, .previousCamera = camera, .instances = instances},
                     {.extent = kSquare,
                      .readbacks = Readback::Visibility | Readback::Pick | Readback::Motion,
                      .pickPixel = {50, 20}});
        std::uint32_t covered = 0;
        for (std::uint32_t y = 0; y < kSquare.height; ++y) {
            for (std::uint32_t x = 0; x < kSquare.width; ++x) {
                const std::size_t i = (std::size_t{y} * kSquare.width) + x;
                const bool inside = x >= 32 && y >= 16 && y < 48;
                covered += (r.visibility[i * 2] == 0) == inside ? 1U : 0U;
                CHECK(std::abs(r.motion[i * 2]) + std::abs(r.motion[(i * 2) + 1]) < 1.0e-2F);
            }
        }
        CHECK(covered == kSquare.width * kSquare.height);
        const renderer::PickHit pick = r.pick.value_or(renderer::PickHit{});
        CHECK(pick.entity == 7);
        CHECK(pick.position.x == doctest::Approx((50.5 / 16.0) - 2.0).epsilon(1e-3));
        CHECK(pick.position.y == doctest::Approx(2.0 - (20.5 / 16.0)).epsilon(1e-3));
        CHECK(pick.position.z == doctest::Approx(-distance).epsilon(1e-4));
    }
}

TEST_CASE("orthographic view: still and moving images match the reference") {
    const RendererFixture f;
    const StillLife scene(f);
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    for (const bool moving : {false, true}) {
        const auto cameraIn = [&](std::uint32_t i) {
            const double t = moving ? static_cast<double>(i) - (kFrames - 1) : 0.0;
            return cameraOf(0.01 * t, static_cast<float>(0.002 * t));
        };
        const renderer::CameraDesc last = cameraIn(kFrames - 1);
        const auto reference = displayBytes(
            renderConverge(*f.device, *f.renderer, scene.seenFrom(last, last), target, 1024));
        double flip = 1.0;
        std::size_t bad = 0;
        runTemporal(
            *f.device, *f.renderer, target, kFrames,
            [&](std::uint32_t i) {
                return scene.seenFrom(cameraIn(i), cameraIn(i == 0 ? 0 : i - 1));
            },
            [](std::uint32_t i) {
                return i + 1 == kFrames ? Readback::Display | Readback::Radiance : Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                flip = meanFlip(reference, displayBytes(r), kExtent.width, kExtent.height);
                bad = nonFinite(r);
            });
        MESSAGE(std::string_view(moving ? "moving" : "still") << " camera: mean FLIP " << flip);
        CHECK(bad == 0);
        // A perspective view 30 m away that frames the same image has 0.037 and 0.048.
        CHECK(flip <= (moving ? 0.053 : 0.042));
    }
}

} // namespace kagami::test
