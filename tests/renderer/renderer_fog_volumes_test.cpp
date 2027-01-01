// SPDX-License-Identifier: Apache-2.0
// Local fog volumes (docs/rendering.md §3.3, §4.5): the transmittance through a turned box and an
// ellipsoid and the single scattering of two overlapping media against quadrature, and the
// real-time path (Temporal) against the reference path tracer (Converge) for a view with
// overlapping volumes under a spot light.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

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
        CHECK(std::abs((measured / expected) - 1.0) <= 0.01);
        CHECK(std::abs((removed / absorbed) - 1.0) <= 0.01);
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
    CHECK(std::abs(reference - 1.0) <= 0.01);
    CHECK(std::abs(realtime - 1.0) <= 0.05);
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

namespace {

/// Two suns through gaps between slats into an 8 m box of fog 12 m ahead, before a black
/// background.
struct ShaftScene {
    static constexpr platform::Extent kView{.width = 256, .height = 144};

    std::vector<renderer::InstanceDesc> slats;
    std::array<renderer::LightDesc, 2> suns;
    FogVolumeDesc fog{.placement = placeAt({0.0, 0.0, -12.0}, {8.0F, 4.0F, 8.0F}),
                      .medium = {.density = 0.08F, .albedo = {0.95F, 0.95F, 0.95F}, .g = 0.3F}};
    float orthographicHeight = 0.0F;

    ShaftScene(const RendererFixture& f, float height) : orthographicHeight(height) {
        const renderer::MeshId box = f.addMesh(makeBox());
        const renderer::MaterialId black =
            f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .metallic = 0.0F});
        for (int i = -4; i <= 4; ++i) {
            const auto p = placeAt({2.0 * i, 2.5, -12.0}, {1.2F, 0.1F, 20.0F});
            slats.push_back({.mesh = box, .material = black, .current = p, .previous = p});
        }
        for (std::size_t i = 0; i < suns.size(); ++i) {
            const Quat down = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
            const Quat aside = quatFromAxisAngle({0.0F, 0.0F, 1.0F}, i == 0 ? 0.4F : -0.3F);
            suns.at(i) = {.type = renderer::LightType::Directional,
                          .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, aside * down),
                          .intensity = 10.0F};
        }
    }

    [[nodiscard]] renderer::FrameDesc frame(double z, double previousZ,
                                            Accumulation accumulation) const {
        renderer::FrameDesc desc{.camera = cameraAt({0.0, 0.0, z}),
                                 .previousCamera = cameraAt({0.0, 0.0, previousZ}),
                                 .instances = slats,
                                 .lights = suns,
                                 .fogVolumes = std::span(&fog, 1),
                                 .accumulation = accumulation};
        desc.camera.orthographicHeight = orthographicHeight;
        desc.previousCamera.orthographicHeight = orthographicHeight;
        return desc;
    }
};

/// Mean luminances of 8 x 8 pixel blocks.
[[nodiscard]] std::vector<double> blockLuminance(const renderer::FrameReadback& r) {
    constexpr std::size_t kBlock = 8;
    const std::vector<double> l = radianceLuminance(r);
    const std::size_t columns = r.width / kBlock;
    std::vector<double> blocks(columns * (r.height / kBlock));
    for (std::size_t i = 0; i < l.size(); ++i) {
        blocks.at((i / r.width / kBlock * columns) + (i % r.width / kBlock)) +=
            l[i] / (kBlock * kBlock);
    }
    return blocks;
}

/// Root mean square difference of `a` from `b` over the mean of `b`.
[[nodiscard]] double relativeError(const std::vector<double>& a, const std::vector<double>& b) {
    double squares = 0.0;
    double total = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        squares += (a[i] - b[i]) * (a[i] - b[i]);
        total += b[i];
    }
    return std::sqrt(squares * static_cast<double>(a.size())) / total;
}

} // namespace

// Each froxel is in the light of a sun or not, so a random choice between the suns and slices as
// deep as the shafts are wide made them shimmer slowly.
TEST_CASE("fog volumes: light shafts in a distant volume hold still") {
    float height = 0.0F;
    double largestError = 0.1;
    SUBCASE("perspective") {}
    SUBCASE("orthographic") {
        height = 11.0F;
        largestError = 0.21; // The froxels straddle the top and bottom of the box.
    }
    const RendererFixture f;
    const ShaftScene scene(f, height);
    constexpr std::uint32_t kWarmUp = 128;
    constexpr std::uint32_t kFrames = 256;
    std::vector<std::vector<double>> frames;
    runTemporal(
        *f.device, *f.renderer, {.extent = ShaftScene::kView}, kFrames,
        [&](std::uint32_t) { return scene.frame(0.0, 0.0, Accumulation::Temporal); },
        [](std::uint32_t i) { return i < kWarmUp ? Readback::None : Readback::Radiance; },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            frames.push_back(blockLuminance(r));
        });
    std::vector<double> mean(frames.front().size());
    for (const std::vector<double>& blocks : frames) {
        for (std::size_t b = 0; b < mean.size(); ++b) {
            mean[b] += blocks[b] / static_cast<double>(frames.size());
        }
    }
    double squares = 0.0;
    for (const std::vector<double>& blocks : frames) {
        const double error = relativeError(blocks, mean);
        squares += error * error / static_cast<double>(frames.size());
    }
    const double shimmer = std::sqrt(squares);
    const auto reference = blockLuminance(
        f.render(scene.frame(0.0, 0.0, Accumulation::Converge),
                 {.extent = ShaftScene::kView, .readbacks = Readback::Radiance}, 512));
    const double error = relativeError(mean, reference);
    MESSAGE("light shafts: shimmer " << shimmer << ", error of the mean " << error);
    CHECK(shimmer <= 0.009); // Measured 0.0076; 0.016 with both of these.
    CHECK(error <= largestError);
}

// The slices follow the volume, so on the way there each history is read with the slices it was
// made with.
TEST_CASE("fog volumes: light shafts stay in place while the camera approaches") {
    const RendererFixture f;
    const ShaftScene scene(f, 0.0F);
    const auto z = [](std::uint32_t i) { return -6.0 * i / 120.0; }; // Into the box.
    constexpr std::uint32_t kFrames = 121;
    std::vector<std::vector<double>> frames;
    runTemporal(
        *f.device, *f.renderer, {.extent = ShaftScene::kView}, kFrames,
        [&](std::uint32_t i) {
            return scene.frame(z(i), z(i == 0 ? 0 : i - 1), Accumulation::Temporal);
        },
        [](std::uint32_t i) { return i % 30 == 0 && i > 0 ? Readback::Radiance : Readback::None; },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            frames.push_back(blockLuminance(r));
        });
    for (std::uint32_t i = 0; i < frames.size(); ++i) {
        const double at = z((i + 1) * 30);
        const auto reference = blockLuminance(
            f.render(scene.frame(at, at, Accumulation::Converge),
                     {.extent = ShaftScene::kView, .readbacks = Readback::Radiance}, 256));
        const double error = relativeError(frames[i], reference);
        MESSAGE("light shafts from " << at << " m: error " << error);
        CHECK(error <= 0.1);
    }
}

} // namespace kagami::test
