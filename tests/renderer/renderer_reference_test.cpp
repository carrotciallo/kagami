// SPDX-License-Identifier: Apache-2.0
// M0 gates of the reference path tracer (docs/rendering.md §3.3, §13): furnace tests of the
// dielectric, conductor and rough-glass BSDFs at every roughness, and analytic directional,
// sphere and rect lights. Each converged estimate must be within 2 % of its expectation.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr double kTolerance = 0.02;

[[nodiscard]] double meanRadiance(const renderer::FrameReadback& r, std::size_t pixel) {
    const std::size_t i = pixel * 4;
    return (double{r.radiance[i]} + r.radiance[i + 1] + r.radiance[i + 2]) / 3.0;
}

struct FurnaceCase {
    std::string_view name;
    renderer::MaterialDesc material;
};

/// Mean radiance of the sphere's pixels in a uniform L = 1 environment.
[[nodiscard]] double furnace(const renderer::MaterialDesc& material) {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MaterialId id = f.addMaterial(material);
    const renderer::Placement place = placeAt({});
    const std::array instances{renderer::InstanceDesc{
        .mesh = sphere, .material = id, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(
        frame, {.extent = kExtent, .readbacks = Readback::Radiance | Readback::Visibility}, 128);
    std::uint32_t covered = 0;
    double sum = 0.0;
    for (std::size_t p = 0; p < std::size_t{kExtent.width} * kExtent.height; ++p) {
        if (r.visibility[p * 2] != 0) {
            continue;
        }
        ++covered;
        sum += meanRadiance(r, p);
    }
    REQUIRE(covered > 500);
    return sum / covered;
}

/// Point on the z = 0 plane under the center of pixel (x, y) for a camera at height `height`.
[[nodiscard]] std::array<double, 2> planePoint(std::uint32_t x, std::uint32_t y, double height) {
    const double tanHalf = std::tan(0.5 * double{cameraAt({}).verticalFov});
    const double aspect = double{kExtent.width} / kExtent.height;
    return {(((2.0 * (x + 0.5)) / kExtent.width) - 1.0) * tanHalf * aspect * height,
            (1.0 - ((2.0 * (y + 0.5)) / kExtent.height)) * tanHalf * height};
}

/// Irradiance at `p` (normal +Z) from a Lambertian polygon of radiance `radiance` (Lambert's
/// formula: E = L / 2 * sum of edge angles projected on the normal).
[[nodiscard]] double polygonIrradiance(std::span<const std::array<double, 3>> corners,
                                       std::array<double, 3> p, double radiance) {
    const auto unit = [](std::array<double, 3> v) {
        const double l = std::sqrt((v[0] * v[0]) + (v[1] * v[1]) + (v[2] * v[2]));
        return std::array{v[0] / l, v[1] / l, v[2] / l};
    };
    double sum = 0.0;
    for (std::size_t i = 0; i < corners.size(); ++i) {
        const auto& c0 = corners[i];
        const auto& c1 = corners[(i + 1) % corners.size()];
        const auto a = unit({c0[0] - p[0], c0[1] - p[1], c0[2] - p[2]});
        const auto b = unit({c1[0] - p[0], c1[1] - p[1], c1[2] - p[2]});
        const double angle =
            std::acos(std::clamp((a[0] * b[0]) + (a[1] * b[1]) + (a[2] * b[2]), -1.0, 1.0));
        const auto n = unit({(a[1] * b[2]) - (a[2] * b[1]), (a[2] * b[0]) - (a[0] * b[2]),
                             (a[0] * b[1]) - (a[1] * b[0])});
        sum += angle * n[2];
    }
    return 0.5 * radiance * std::abs(sum);
}

/// A downward-facing emissive panel (radiance `radiance` nits, white) of `size` centered at
/// `center`, placed out of the camera's view of the checked blocks.
struct EmissivePanel {
    std::array<float, 2> size;
    std::array<double, 3> center;
    float radiance;

    [[nodiscard]] std::array<std::array<double, 3>, 4> corners() const {
        const double hx = size[0] * 0.5;
        const double hy = size[1] * 0.5;
        const auto [x, y, z] = center;
        return {
            {{x - hx, y - hy, z}, {x + hx, y - hy, z}, {x + hx, y + hy, z}, {x - hx, y + hy, z}}};
    }
};

/// Renders a Lambertian plane (albedo 0.5) under `lights` and `panels` and checks 8x8-pixel block
/// means against `irradiance(x, y)` * albedo / pi.
template <typename Irradiance>
void checkLitPlane(std::span<const renderer::LightDesc> lights,
                   std::span<const EmissivePanel> panels, std::uint32_t frames,
                   Irradiance irradiance,
                   renderer::Accumulation accumulation = renderer::Accumulation::Converge,
                   double tolerance = kTolerance) {
    constexpr float kAlbedo = 0.5F;
    constexpr double kCamera = 3.0;
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {20.0F, 20.0F, 1.0F});
    std::vector instances{renderer::InstanceDesc{
        .mesh = quad, .material = gray, .current = place, .previous = place}};
    for (const EmissivePanel& panel : panels) {
        const renderer::MaterialId emissive =
            f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                           .emissive = {panel.radiance, panel.radiance, panel.radiance},
                           .metallic = 0.0F,
                           .specular = 0.0F});
        const renderer::Placement at = placeAt({panel.center[0], panel.center[1], panel.center[2]},
                                               {panel.size[0], panel.size[1], 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F}, kPi));
        instances.push_back({.mesh = quad, .material = emissive, .current = at, .previous = at});
    }
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, kCamera});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = accumulation};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, frames);
    for (const auto& [bx, by] : {std::pair{28U, 28U}, std::pair{8U, 40U}, std::pair{48U, 4U}}) {
        double rendered = 0.0;
        double expected = 0.0;
        for (std::uint32_t y = by; y < by + 8; ++y) {
            for (std::uint32_t x = bx; x < bx + 8; ++x) {
                rendered += meanRadiance(r, (std::size_t{y} * kExtent.width) + x);
                const auto [px, py] = planePoint(x, y, kCamera);
                expected += kAlbedo / std::numbers::pi * irradiance(px, py);
            }
        }
        CAPTURE(bx);
        CAPTURE(by);
        MESSAGE("block (" << bx << ", " << by << ") rendered / expected " << rendered / expected);
        CHECK(std::abs((rendered / expected) - 1.0) <= tolerance);
    }
}

} // namespace

TEST_CASE("M7 reference fog: homogeneous extinction matches Beer–Lambert") {
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto emitter = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {1.0F, 1.0F, 1.0F}});
    const auto camera = cameraAt({});
    const auto close = placeAt({0.0, 0.0, -5.0}, {10.0F, 10.0F, 1.0F});
    const auto far = placeAt({0.0, 0.0, -150.0}, {200.0F, 200.0F, 1.0F});
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Radiance};
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                              .directLighting = false,
                              .indirectLighting = false,
                              .accumulation = renderer::Accumulation::Converge};
    const std::size_t center = ((kExtent.height / 2) * kExtent.width) + (kExtent.width / 2);
    CHECK(meanRadiance(f.render(frame, target), center) == doctest::Approx(1.0));
    constexpr float kExtinction = 0.025F;
    frame.referenceFogExtinction = kExtinction;
    // Switch extinction without a caller reset so this also checks Converge history invalidation.
    unwrap(f.device->beginFrame(), "beginFrame");
    unwrap(f.renderer->renderFrame(frame, target), "renderFrame with changed extinction");
    const double sky = meanRadiance(value(f.renderer->readback(), "readback"), center);
    CHECK(sky == doctest::Approx(std::exp(-100.0 * kExtinction)).epsilon(0.001));

    for (const auto& [placement, distance] : {std::pair{close, 5.0}, std::pair{far, 100.0}}) {
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = emitter, .current = placement, .previous = placement}};
        frame.instances = instances;
        const double value = meanRadiance(f.render(frame, target), center);
        CAPTURE(distance);
        CHECK(value == doctest::Approx(std::exp(-distance * kExtinction)).epsilon(0.001));
    }

    // A light along +Z contributes through 105 m of fog to the plane, then 5 m to the camera.
    const auto matte = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = matte, .current = close, .previous = close}};
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional, .placement = placeAt({}), .intensity = 10.0F}};
    frame.instances = instances;
    frame.lights = lights;
    frame.directLighting = true;
    const double litInFog = meanRadiance(f.render(frame, target), center);
    frame.referenceFogExtinction = 0.0F;
    const double litInVacuum = meanRadiance(f.render(frame, target), center);
    REQUIRE(litInVacuum > 0.0);
    CHECK(litInFog / litInVacuum == doctest::Approx(std::exp(-110.0 * kExtinction)).epsilon(0.001));
}

TEST_CASE("M0 furnace: dielectric, conductor and rough glass conserve energy at every roughness") {
    constexpr std::array<float, 5> kRoughness{0.0F, 0.25F, 0.5F, 0.75F, 1.0F};
    for (const float roughness : kRoughness) {
        const std::array cases{
            FurnaceCase{"dielectric", {.metallic = 0.0F, .roughness = roughness}},
            FurnaceCase{"conductor", {.metallic = 1.0F, .roughness = roughness}},
            FurnaceCase{"glass",
                        {.metallic = 0.0F,
                         .roughness = roughness,
                         .transmission = 1.0F,
                         .thickness = 1.0F}},
        };
        for (const FurnaceCase& c : cases) {
            CAPTURE(c.name);
            CAPTURE(roughness);
            const double mean = furnace(c.material);
            MESSAGE(c.name << " roughness " << roughness << " furnace mean " << mean);
            CHECK(std::abs(mean - 1.0) <= kTolerance);
        }
    }
}

TEST_CASE("M0 analytic lights: directional, sphere and rect on a Lambertian plane") {
    SUBCASE("directional at 45 degrees") {
        constexpr float kIlluminance = 10.0F;
        const renderer::LightDesc light{
            .type = renderer::LightType::Directional,
            .placement =
                placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.25F * kPi)),
            .intensity = kIlluminance};
        checkLitPlane(std::span(&light, 1), {}, 16, [](double, double) {
            return kIlluminance * std::cos(0.25 * std::numbers::pi);
        });
    }
    SUBCASE("sphere") {
        // Wholly above the plane's horizon, a uniform sphere irradiates like a point of the same
        // intensity: E = I cos(theta) / d^2.
        constexpr double kIntensity = 100.0; // cd
        constexpr std::array kCenter{0.3, -0.2, 1.0};
        const renderer::LightDesc light{.type = renderer::LightType::Spot,
                                        .placement = placeAt({kCenter[0], kCenter[1], kCenter[2]}),
                                        .intensity = static_cast<float>(kIntensity),
                                        .outerConeAngle = kPi,
                                        .radius = 0.25F};
        checkLitPlane(std::span(&light, 1), {}, 256, [&](double x, double y) {
            const double dx = kCenter[0] - x;
            const double dy = kCenter[1] - y;
            const double d2 = (dx * dx) + (dy * dy) + (kCenter[2] * kCenter[2]);
            return kIntensity * kCenter[2] / (d2 * std::sqrt(d2));
        });
    }
    SUBCASE("rect") {
        constexpr double kRadiance = 10.0; // nits
        constexpr double kHeight = 1.0;
        // Default orientation: the light faces -Z, down onto the plane.
        const renderer::LightDesc light{.type = renderer::LightType::Rect,
                                        .placement = placeAt({0.0, 0.0, kHeight}),
                                        .intensity = static_cast<float>(kRadiance),
                                        .size = {1.0F, 0.5F}};
        const std::array<std::array<double, 3>, 4> corners{{{-0.5, -0.25, kHeight},
                                                            {0.5, -0.25, kHeight},
                                                            {0.5, 0.25, kHeight},
                                                            {-0.5, 0.25, kHeight}}};
        checkLitPlane(std::span(&light, 1), {}, 256, [&](double x, double y) {
            return polygonIrradiance(corners, {x, y, 0.0}, kRadiance);
        });
    }
}

TEST_CASE("M1 emissive triangles: NEE with MIS on a Lambertian plane") {
    // Spherical-triangle sampling (large panel), the area fallback (area / d^2 < 1e-4) and the
    // selection between a rect light and emissive triangles. Emitters share one height, so none
    // shadows another.
    const auto check = [](std::span<const renderer::LightDesc> lights,
                          std::span<const EmissivePanel> panels, std::uint32_t frames) {
        const auto irradiance = [&](double x, double y) {
            double e = 0.0;
            for (const EmissivePanel& panel : panels) {
                e += polygonIrradiance(panel.corners(), {x, y, 0.0}, panel.radiance);
            }
            for (const renderer::LightDesc& light : lights) {
                const EmissivePanel rect{.size = light.size,
                                         .center = {light.placement.position.x,
                                                    light.placement.position.y,
                                                    light.placement.position.z}};
                e += polygonIrradiance(rect.corners(), {x, y, 0.0}, light.intensity);
            }
            return e;
        };
        checkLitPlane(lights, panels, frames, irradiance);
        // The real-time path: direct NEE and the indirect pass's cosine hits, MIS-weighted.
        // Temporal history is capped, so only the 8x8 block means are tight enough to check.
        checkLitPlane(lights, panels, 64, irradiance, renderer::Accumulation::Temporal, 0.05);
    };
    SUBCASE("large panel") {
        const std::array panels{
            EmissivePanel{.size = {1.0F, 0.5F}, .center = {-0.3, 1.0, 1.0}, .radiance = 10.0F}};
        check({}, panels, 256);
    }
    SUBCASE("small panel (area sampling)") {
        const std::array panels{
            EmissivePanel{.size = {0.01F, 0.01F}, .center = {0.5, -0.8, 1.0}, .radiance = 1.0e5F}};
        check({}, panels, 256);
    }
    SUBCASE("panel and rect light") {
        const std::array panels{
            EmissivePanel{.size = {0.6F, 0.6F}, .center = {-0.3, 1.0, 1.0}, .radiance = 5.0F}};
        const std::array lights{renderer::LightDesc{.type = renderer::LightType::Rect,
                                                    .placement = placeAt({0.6, -0.9, 1.0}),
                                                    .intensity = 20.0F,
                                                    .size = {0.4F, 0.4F}}};
        check(lights, panels, 512);
    }
}

TEST_CASE("M1 directional disk: a limb-darkened sun on a Lambertian plane") {
    // By symmetry the disk's irradiance on a plane is its normal-incidence illuminance times the
    // cosine of its center, whatever the limb darkening: E cos(45 degrees). The disk is far larger
    // than the sun so that cone sampling and the disk normalization are exercised.
    constexpr float kIlluminance = 10.0F;
    const renderer::LightDesc light{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.25F * kPi)),
        .intensity = kIlluminance,
        .angularRadius = 0.2F};
    const auto irradiance = [](double, double) {
        return kIlluminance * std::cos(0.25 * std::numbers::pi);
    };
    checkLitPlane(std::span(&light, 1), {}, 256, irradiance);
    checkLitPlane(std::span(&light, 1), {}, 64, irradiance, renderer::Accumulation::Temporal, 0.05);
}

} // namespace kagami::test
