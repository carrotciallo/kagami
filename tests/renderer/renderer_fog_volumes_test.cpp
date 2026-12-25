// SPDX-License-Identifier: Apache-2.0
// Local fog volumes (docs/rendering.md §3.3, §4.5): the transmittance through a turned box and an
// ellipsoid and the single scattering of two overlapping media against quadrature, and the
// real-time path (Temporal) against the reference path tracer (Converge) for a view with
// overlapping volumes under a spot light.

#include "denoise_gate.hpp"
#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::FogVolumeDesc;
using renderer::FogVolumeShape;
using renderer::Readback;
using Point = std::array<double, 3>;

constexpr platform::Extent kExtent{.width = 48, .height = 48};
constexpr double kStep = 0.02;

/// Unit direction through the center of pixel (x, y) of an unturned camera with a 1 rad view.
[[nodiscard]] Point pixelRay(std::uint32_t x, std::uint32_t y) {
    const double t = std::tan(0.5);
    const double px = (((x + 0.5) / kExtent.width * 2.0) - 1.0) * t;
    const double py = (1.0 - ((y + 0.5) / kExtent.height * 2.0)) * t;
    const double n = std::hypot(px, py, 1.0);
    return {px / n, py / n, -1.0 / n};
}

[[nodiscard]] Point along(const Point& origin, const Point& direction, double t) {
    return {origin[0] + (direction[0] * t), origin[1] + (direction[1] * t),
            origin[2] + (direction[2] * t)};
}

/// Extinction of `volume`, turned by `angle` around Z, at the world point p.
[[nodiscard]] double extinctionAt(const FogVolumeDesc& volume, double angle, const Point& p) {
    const auto& [position, rotation, scale] = volume.placement;
    const double dx = p[0] - position.x;
    const double dy = p[1] - position.y;
    const double c = std::cos(angle);
    const double s = std::sin(angle);
    const double x = ((c * dx) + (s * dy)) * 2.0 / scale.x;
    const double y = ((c * dy) - (s * dx)) * 2.0 / scale.y;
    const double z = (p[2] - position.z) * 2.0 / scale.z;
    const bool inside = volume.shape == FogVolumeShape::Box
                            ? std::abs(x) <= 1.0 && std::abs(y) <= 1.0 && std::abs(z) <= 1.0
                            : (x * x) + (y * y) + (z * z) <= 1.0;
    return inside ? volume.medium.density * std::exp(-volume.medium.heightFalloff * dy) : 0.0;
}

constexpr float kAngle = 0.4F;

/// A box and an ellipsoid of `scale` meters 2.5 m ahead of the origin, turned around Z.
[[nodiscard]] FogVolumeDesc volumeAhead(FogVolumeShape shape, Vec3 scale,
                                        const renderer::FogDesc& medium, double x = 0.0) {
    return {.placement =
                placeAt({x, 0.0, -2.5}, scale, quatFromAxisAngle({0.0F, 0.0F, 1.0F}, kAngle)),
            .shape = shape,
            .medium = medium};
}

} // namespace

TEST_CASE("fog volumes: Beer-Lambert transmittance through a box and an ellipsoid") {
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto emitter = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {1.0F, 1.0F, 1.0F}});
    const auto place = placeAt({0.0, 0.0, -5.0}, {40.0F, 40.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const auto camera = cameraAt({});
    for (const auto shape : {FogVolumeShape::Box, FogVolumeShape::Ellipsoid}) {
        const FogVolumeDesc volume =
            volumeAhead(shape, {1.6F, 1.0F, 2.0F},
                        {.density = 0.6F, .heightFalloff = 0.8F, .albedo = {0.0F, 0.0F, 0.0F}});
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .fogVolumes = std::span(&volume, 1),
                                        .directLighting = false,
                                        .indirectLighting = false,
                                        .accumulation = Accumulation::Converge};
        const auto rendered = radianceLuminance(
            f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 128));
        double measured = 0.0;
        double expected = 0.0;
        double absorbed = 0.0; // Over the pixels that meet the volume.
        double removed = 0.0;
        for (std::uint32_t y = 0; y < kExtent.height; ++y) {
            for (std::uint32_t x = 0; x < kExtent.width; ++x) {
                const Point v = pixelRay(x, y);
                double depth = 0.0;
                for (int i = 0; i < 300; ++i) {
                    depth += extinctionAt(volume, kAngle, along({}, v, (i + 0.5) * kStep)) * kStep;
                }
                const double value = rendered.at((std::size_t{y} * kExtent.width) + x);
                measured += value;
                expected += std::exp(-depth);
                absorbed += 1.0 - std::exp(-depth);
                removed += 1.0 - value;
            }
        }
        CAPTURE(static_cast<int>(shape));
        REQUIRE(absorbed > 0.0);
        MESSAGE("transmitted " << measured / expected << ", absorbed " << removed / absorbed);
        CHECK(measured / expected == doctest::Approx(1.0).epsilon(0.01));
        CHECK(removed / absorbed == doctest::Approx(1.0).epsilon(0.03));
    }
}

TEST_CASE("fog volumes: single scattering in overlapping volumes against quadrature") {
    constexpr float kIlluminance = 10.0F;
    // The light travels down and forward: `l`, towards it, is up and behind the camera.
    const renderer::LightDesc light{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.25F * kPi)),
        .intensity = kIlluminance};
    const Point l{0.0, std::numbers::sqrt2 / 2.0, std::numbers::sqrt2 / 2.0};
    const std::array volumes{
        volumeAhead(FogVolumeShape::Box, {1.6F, 1.0F, 1.6F},
                    {.density = 0.5F, .albedo = {0.9F, 0.9F, 0.9F}, .g = 0.6F}, -0.3),
        volumeAhead(FogVolumeShape::Ellipsoid, {1.4F, 1.4F, 1.8F},
                    {.density = 0.8F, .heightFalloff = 0.5F, .albedo = {0.4F, 0.4F, 0.4F}}, 0.3)};

    double expected = 0.0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const Point v = pixelRay(x, y);
            const double cosTheta = (v[1] * l[1]) + (v[2] * l[2]);
            double depth = 0.0;
            for (int i = 0; i < 250; ++i) {
                const Point p = along({}, v, (i + 0.5) * kStep);
                std::array<double, 2> sigma{};
                for (std::size_t k = 0; k < volumes.size(); ++k) {
                    sigma.at(k) = extinctionAt(volumes.at(k), kAngle, p);
                }
                const double total = sigma[0] + sigma[1];
                if (total <= 0.0) {
                    continue;
                }
                double towardsLight = 0.0;
                for (int j = 0; j < 60; ++j) {
                    const Point q = along(p, l, (j + 0.5) * 0.05);
                    towardsLight += (extinctionAt(volumes[0], kAngle, q) +
                                     extinctionAt(volumes[1], kAngle, q)) *
                                    0.05;
                }
                double scattered = 0.0;
                for (std::size_t k = 0; k < volumes.size(); ++k) {
                    const double g = volumes.at(k).medium.g;
                    const double denom = 1.0 + (g * g) - (2.0 * g * cosTheta);
                    scattered += sigma.at(k) * volumes.at(k).medium.albedo[0] * (1.0 - (g * g)) /
                                 (4.0 * std::numbers::pi * denom * std::sqrt(denom));
                }
                expected += scattered * std::exp(-depth - (0.5 * total * kStep) - towardsLight) *
                            kStep * kIlluminance;
                depth += total * kStep;
            }
        }
    }
    REQUIRE(expected > 0.0);

    const RendererFixture f;
    const auto camera = cameraAt({});
    const auto measure = [&](Accumulation accumulation, std::uint32_t frames) {
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .lights = std::span(&light, 1),
                                        .fogVolumes = volumes,
                                        .indirectLighting = false,
                                        .accumulation = accumulation};
        double sum = 0.0;
        for (const double value : radianceLuminance(
                 f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, frames))) {
            sum += value;
        }
        return sum / expected;
    };
    const double reference = measure(Accumulation::Converge, 256);
    const double realtime = measure(Accumulation::Temporal, 64);
    MESSAGE("single scattering: reference " << reference << ", real-time " << realtime);
    CHECK(reference == doctest::Approx(1.0).epsilon(0.02));
    // The froxels hold one medium: the mean of the two by extinction and scattering.
    CHECK(realtime == doctest::Approx(1.0).epsilon(0.05));
}

TEST_CASE("fog volumes: overlapping volumes under a spot light, the real-time path against the "
          "reference") {
    constexpr platform::Extent kView{.width = 128, .height = 96};
    const RendererFixture f;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const auto ground = placeAt({0.0, 0.0, -6.0}, {20.0F, 20.0F, 1.0F},
                                quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const auto pillar = placeAt({0.6, 1.0, -5.0}, {0.4F, 2.0F, 0.4F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = f.addMesh(makeQuad()), .material = gray, .current = ground, .previous = ground},
        renderer::InstanceDesc{
            .mesh = f.addMesh(makeBox()), .material = gray, .current = pillar, .previous = pillar}};
    // The spot shines down through both volumes, past the pillar.
    const renderer::LightDesc spot{.type = renderer::LightType::Spot,
                                   .placement =
                                       placeAt({0.0, 4.0, -5.0}, {1.0F, 1.0F, 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi)),
                                   .intensity = 60.0F,
                                   .innerConeAngle = 0.4F,
                                   .outerConeAngle = 0.6F,
                                   .radius = 0.05F};
    const std::array volumes{
        FogVolumeDesc{.placement = placeAt({-0.4, 1.0, -5.0}, {2.0F, 2.0F, 2.0F}),
                      .medium = {.density = 0.4F, .albedo = {0.9F, 0.9F, 0.9F}, .g = 0.3F}},
        FogVolumeDesc{.placement = placeAt({0.6, 1.4, -5.0}, {2.2F, 1.6F, 2.2F}),
                      .shape = FogVolumeShape::Ellipsoid,
                      .medium = {.density = 0.6F, .albedo = {0.9F, 0.6F, 0.4F}}}};
    const auto camera = cameraAt({0.0, 1.4, 0.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = std::span(&spot, 1),
                              .environment = {.radiance = {0.2F, 0.2F, 0.2F}},
                              .fogVolumes = volumes};
    const renderer::FrameTarget target{.extent = kView, .readbacks = Readback::Display};
    frame.accumulation = Accumulation::Converge;
    const auto reference = displayBytes(f.render(frame, target, 512));
    frame.accumulation = Accumulation::Temporal;
    const auto realtime = displayBytes(f.render(frame, target, 64));
    const double flip = meanFlip(reference, realtime, kView.width, kView.height);
    MESSAGE("local fog volumes mean FLIP " << flip);
    CHECK(flip <= 0.03);
}

} // namespace kagami::test
