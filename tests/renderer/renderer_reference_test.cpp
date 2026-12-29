// SPDX-License-Identifier: Apache-2.0
// Gates of the reference path tracer (docs/rendering.md §3.3, §13): furnace tests of the
// dielectric, conductor and rough-glass BSDFs at every roughness, analytic directional, sphere
// and rect lights (M0-M1), and the M7 fog's transmittance and single scattering. Each converged
// estimate must be within 2 % of its expectation.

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
    std::array<float, 2> size{};
    std::array<double, 3> center{};
    float radiance = 0.0F;
    bool halfCutOut = false; ///< The alpha test takes the -x half away.

    [[nodiscard]] std::array<std::array<double, 3>, 4> corners() const {
        const double hx = size[0] * (halfCutOut ? 0.25 : 0.5);
        const double hy = size[1] * 0.5;
        const auto [cx, y, z] = center;
        const double x = halfCutOut ? cx + hx : cx;
        return {
            {{x - hx, y - hy, z}, {x + hx, y - hy, z}, {x + hx, y + hy, z}, {x - hx, y + hy, z}}};
    }
};

/// The lit plane: one quad `size` wide, seen straight down from `height` above its centre.
struct PlaneView {
    float size = 20.0F;
    double height = 3.0;
};

/// Renders a Lambertian plane (albedo 0.5) under `lights` and `panels` and checks 8x8-pixel block
/// means against `irradiance(x, y)` * albedo / pi.
template <typename Irradiance>
void checkLitPlane(std::span<const renderer::LightDesc> lights,
                   std::span<const EmissivePanel> panels, std::uint32_t frames,
                   Irradiance irradiance,
                   renderer::Accumulation accumulation = renderer::Accumulation::Converge,
                   double tolerance = kTolerance, PlaneView view = {}) {
    constexpr float kAlbedo = 0.5F;
    const RendererFixture f;
    const renderer::MeshId plane = f.addMesh(makeQuad(view.size));
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({});
    std::vector instances{renderer::InstanceDesc{
        .mesh = plane, .material = gray, .current = place, .previous = place}};
    for (const EmissivePanel& panel : panels) {
        renderer::MaterialDesc desc{.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                    .emissive = {panel.radiance, panel.radiance, panel.radiance},
                                    .metallic = 0.0F,
                                    .specular = 0.0F};
        if (panel.halfCutOut) {
            desc.baseColor =
                uploadAlpha(f, 16, {255, 255, 255}, [](double u, double) { return u >= 0.5; });
            desc.alphaMode = renderer::AlphaMode::Mask;
        }
        const renderer::MaterialId emissive = f.addMaterial(desc);
        const renderer::Placement at = placeAt({panel.center[0], panel.center[1], panel.center[2]},
                                               {panel.size[0], panel.size[1], 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F}, kPi));
        instances.push_back({.mesh = quad, .material = emissive, .current = at, .previous = at});
    }
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, view.height});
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
                const auto [px, py] = planePoint(x, y, view.height);
                expected += kAlbedo / std::numbers::pi * irradiance(px, py);
            }
        }
        CAPTURE(bx);
        CAPTURE(by);
        MESSAGE("block (" << bx << ", " << by << ") rendered / expected " << rendered / expected);
        CHECK(std::abs((rendered / expected) - 1.0) <= tolerance);
    }
}

/// Camera-space direction (unnormalized, z = -1) through the center of pixel (x, y).
[[nodiscard]] std::array<double, 3> pixelRay(std::uint32_t x, std::uint32_t y) {
    const auto p = planePoint(x, y, 1.0);
    return {p[0], p[1], -1.0};
}

/// Optical depth of `fog` along `t` meters of a unit ray starting at world height `y` with
/// vertical component `dy`: the closed form of docs/rendering.md §3.3, in double.
[[nodiscard]] double fogDepth(const renderer::FogDesc& fog, double y, double dy, double t) {
    const double sigma = double{fog.density} * std::exp(-double{fog.heightFalloff} * y);
    const double a = double{fog.heightFalloff} * dy * t;
    return sigma * t * (std::abs(a) < 1e-9 ? 1.0 : -std::expm1(-a) / a);
}

/// Mean radiance over the image of an emissive (L = 1) plane `depth` meters ahead of a camera at
/// height `height` in a non-scattering fog, against Beer-Lambert per pixel. `down` turns the
/// camera (and the plane) to look along -Y, so every ray is close to vertical.
void checkFogTransmittance(const renderer::FogDesc& fog, double height, bool down) {
    constexpr double kDepth = 5.0;
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto emitter = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {1.0F, 1.0F, 1.0F}});
    const Quat rotation = down ? quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi) : Quat{};
    renderer::CameraDesc camera = cameraAt({0.0, height, 0.0});
    camera.rotation = rotation;
    const Vec3d plane = down ? Vec3d{0.0, height - kDepth, 0.0} : Vec3d{0.0, height, -kDepth};
    const auto place = placeAt(plane, {40.0F, 40.0F, 1.0F}, rotation);
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .fog = fog,
                                    .directLighting = false,
                                    .indirectLighting = false,
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 64);
    double measured = 0.0;
    double expected = 0.0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const auto v = pixelRay(x, y);
            const double n = std::hypot(v[0], v[1], v[2]);
            const double dy = down ? -1.0 / n : v[1] / n;
            expected += std::exp(-fogDepth(fog, height, dy, kDepth * n));
            measured += meanRadiance(r, (std::size_t{y} * kExtent.width) + x);
        }
    }
    CAPTURE(height);
    CAPTURE(down);
    CHECK(measured / expected == doctest::Approx(1.0).epsilon(0.01));
}

} // namespace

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
    SUBCASE("directional on a 1 km plane seen from 0.9 m") {
        // Shadow rays leaving a large triangle must not hit it again: hardware hit tests round at
        // the scale of its vertices, beyond the hit point's offset, which a low camera keeps small
        // in camera-relative space (#163, NVIDIA).
        constexpr float kIlluminance = 10.0F;
        const renderer::LightDesc light{
            .type = renderer::LightType::Directional,
            .placement =
                placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.25F * kPi)),
            .intensity = kIlluminance};
        checkLitPlane(
            std::span(&light, 1), {}, 16,
            [](double, double) { return kIlluminance * std::cos(0.25 * std::numbers::pi); },
            renderer::Accumulation::Converge, kTolerance, {.size = 1000.0F, .height = 0.9});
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
    SUBCASE("cut-out panel") {
        // Small enough that rays rarely find it: its light is there only if NEE samples it.
        const std::array panels{EmissivePanel{.size = {0.1F, 0.05F},
                                              .center = {-0.3, 1.0, 1.0},
                                              .radiance = 2.0e3F,
                                              .halfCutOut = true}};
        check({}, panels, 512);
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

TEST_CASE("M7 fog: Beer-Lambert transmittance, homogeneous and with height falloff") {
    // Homogeneous (heightFalloff 0), then exponential height with slanted rays across the image
    // (camera 2 m up), then near-vertical rays looking down into the denser fog.
    checkFogTransmittance({.density = 0.1F, .albedo = {0.0F, 0.0F, 0.0F}}, 0.0, false);
    const renderer::FogDesc height{
        .density = 0.1F, .heightFalloff = 0.3F, .albedo = {0.0F, 0.0F, 0.0F}};
    checkFogTransmittance(height, 2.0, false);
    checkFogTransmittance(height, 2.0, true);
}

TEST_CASE("M7 fog: single scattering of a directional light against quadrature") {
    // Indirect lighting off: each path scatters at most once and takes NEE towards the light,
    // so the image is the single-scattering integral
    //   L = int sigma(t) T(0, t) albedo p_HG(dot(d, l)) E T_sun(t) dt,
    // with T_sun the closed-form depth to the top of the fog, sigma(y) / (k l.y).
    constexpr float kIlluminance = 10.0F;
    constexpr double kHeight = 1.0;
    const renderer::FogDesc fog{
        .density = 0.08F, .heightFalloff = 0.3F, .albedo = {0.8F, 0.8F, 0.8F}, .g = 0.5F};
    // The light travels down and forward: l, towards it, is up and behind the camera.
    const renderer::LightDesc light{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.25F * kPi)),
        .intensity = kIlluminance};
    const std::array<double, 3> l{0.0, std::numbers::sqrt2 / 2.0, std::numbers::sqrt2 / 2.0};

    const RendererFixture f;
    const auto camera = cameraAt({0.0, kHeight, 0.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .lights = std::span(&light, 1),
                                    .fog = fog,
                                    .indirectLighting = false,
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 128);

    const double k = fog.heightFalloff;
    const double g = fog.g;
    double measured = 0.0;
    double expected = 0.0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const auto v = pixelRay(x, y);
            const double n = std::hypot(v[0], v[1], v[2]);
            const double cosTheta = ((v[1] * l[1]) + (v[2] * l[2])) / n;
            const double denom = 1.0 + (g * g) - (2.0 * g * cosTheta);
            const double phase =
                (1.0 - (g * g)) / (4.0 * std::numbers::pi * denom * std::sqrt(denom));
            // Midpoint rule in steps of 2 cm until the transmittance is negligible.
            constexpr double kStep = 0.02;
            double integral = 0.0;
            for (int i = 0; i < 20000; ++i) {
                const double t = (i + 0.5) * kStep;
                const double depth = fogDepth(fog, kHeight, v[1] / n, t);
                if (depth > 30.0) {
                    break;
                }
                const double sigma =
                    double{fog.density} * std::exp(-k * (kHeight + (t * v[1] / n)));
                integral += sigma * std::exp(-depth - (sigma / (k * l[1]))) * kStep;
            }
            expected += integral * double{fog.albedo[0]} * phase * kIlluminance;
            measured += meanRadiance(r, (std::size_t{y} * kExtent.width) + x);
        }
    }
    REQUIRE(expected > 0.0);
    CHECK(measured / expected == doctest::Approx(1.0).epsilon(kTolerance));
}

} // namespace kagami::test
