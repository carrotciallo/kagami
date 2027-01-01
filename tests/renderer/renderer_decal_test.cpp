// SPDX-License-Identifier: Apache-2.0
// Ray-visible decals (docs/rendering.md §14): a decal projects onto the surfaces inside its box
// along its local -Z, fades with the angle to its axis, and is part of material evaluation, so
// the VisBuffer, ray hits and the reference all see it. Gate: the decal seen directly at FLIP <=
// 0.05 against the reference, and its effect in a mirror within 5 % of the reference's.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr platform::Extent kViewExtent{.width = 128, .height = 96};

[[nodiscard]] std::array<float, 3> radianceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                              std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
    return {r.radiance[i], r.radiance[i + 1], r.radiance[i + 2]};
}

/// A 64 x 64 sRGB RGBA8 decal: an opaque orange ring (radius 0.25..0.45 of the image) around a
/// half-transparent blue disk, transparent elsewhere.
[[nodiscard]] renderer::ImageId uploadBadge(const RendererFixture& f) {
    constexpr std::uint32_t kSize = 64;
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{kSize} * kSize * 4);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const double u = ((x + 0.5) / kSize) - 0.5;
            const double v = ((y + 0.5) / kSize) - 0.5;
            const double r = std::sqrt((u * u) + (v * v));
            std::array<std::uint8_t, 4> texel{0, 0, 0, 0};
            if (r < 0.25) {
                texel = {40, 80, 220, 128};
            } else if (r < 0.45) {
                texel = {240, 120, 20, 255};
            }
            for (const std::uint8_t c : texel) {
                rgba.push_back(std::byte{c});
            }
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(f.renderer->addImage({.width = kSize,
                                       .height = kSize,
                                       .format = rhi::Format::Rgba8Srgb,
                                       .mips = mips,
                                       .name = "decal_badge"}),
                 "addImage");
}

} // namespace

TEST_CASE("Decals paint inside their box, facing their projector, and leave the rest alone") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId red = f.addMaterial(
        {.baseColorFactor = {0.9F, 0.05F, 0.05F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    // A wall facing the camera at z = -2 and a floor at y = -0.5 meeting it.
    const renderer::Placement wall = placeAt({0.0, 0.0, -2.0}, {4.0F, 4.0F, 1.0F});
    const renderer::Placement floor = placeAt({0.0, -0.5, 0.0}, {4.0F, 8.0F, 1.0F},
                                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = gray, .current = wall, .previous = wall},
        renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = floor, .previous = floor}};
    // The box covers the wall's center and reaches down through the floor: the floor faces
    // 90 degrees from the projection axis, so the angle fade leaves it bare.
    const std::array decals{renderer::DecalDesc{
        .placement = placeAt({0.0, -0.3, -2.0}, {0.8F, 0.8F, 1.0F}), .material = red}};
    renderer::FrameDesc frame{.camera = cameraAt({0.0, 0.0, 0.0}),
                              .previousCamera = cameraAt({0.0, 0.0, 0.0}),
                              .instances = instances,
                              .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                              .accumulation = Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target, 64);
    frame.decals = decals;
    const auto painted = f.render(frame, target, 64);

    // The wall at the box center (0, -0.3, -2) projects to pixel (32, 37): red there.
    const auto center = radianceAt(painted, 32, 37);
    CAPTURE(center[0]);
    CAPTURE(center[1]);
    CHECK(center[0] > 4.0F * center[1]);
    // Outside the box (the wall's upper corner) and on the floor below it: unchanged.
    for (const auto& [x, y] : {std::array<std::uint32_t, 2>{8, 8}, {32, 60}}) {
        CAPTURE(x);
        CAPTURE(y);
        const auto a = radianceAt(plain, x, y);
        const auto b = radianceAt(painted, x, y);
        CHECK(std::abs(b[0] - a[0]) <= (0.02F * a[0]) + 1e-4F);
    }
    // Too many decals, an unknown material or a degenerate box fail the frame.
    const std::vector<renderer::DecalDesc> many(gpu::kMaxDecals + 1, decals[0]);
    frame.decals = many;
    CHECK_FALSE(f.renderer->renderFrame(frame, target).has_value());
    const std::array flat{
        renderer::DecalDesc{.placement = placeAt({}, {1.0F, 1.0F, 0.0F}), .material = red}};
    frame.decals = flat;
    CHECK_FALSE(f.renderer->renderFrame(frame, target).has_value());
}

TEST_CASE("M6 decal gate: a decal seen directly and in a mirror against the reference") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId plaster = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.55F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId mirror = f.addMaterial(
        {.baseColorFactor = {0.95F, 0.95F, 0.95F, 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
    const renderer::MaterialId badge = f.addMaterial({.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F},
                                                      .metallic = 0.0F,
                                                      .roughness = 0.4F,
                                                      .baseColor = uploadBadge(f)});
    const Quat facingBack = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi);
    // A wall at z = -2 carrying the decal, a floor, and a mirror at z = 3 facing it.
    const renderer::Placement wall = placeAt({0.0, 0.5, -2.0}, {6.0F, 4.0F, 1.0F});
    const renderer::Placement floor = placeAt({0.0, -1.0, 0.5}, {6.0F, 8.0F, 1.0F},
                                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const renderer::Placement glass = placeAt({0.0, 0.5, 3.0}, {6.0F, 4.0F, 1.0F}, facingBack);
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = plaster, .current = wall, .previous = wall},
        renderer::InstanceDesc{
            .mesh = quad, .material = plaster, .current = floor, .previous = floor},
        renderer::InstanceDesc{
            .mesh = quad, .material = mirror, .current = glass, .previous = glass}};
    const std::array decals{renderer::DecalDesc{
        .placement = placeAt({0.0, 0.3, -2.0}, {1.6F, 1.6F, 0.5F}), .material = badge}};
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F * kPi)),
        .intensity = 8.0F,
        .angularRadius = 0.004654F}};
    const auto render = [&](const renderer::CameraDesc& camera,
                            std::span<const renderer::DecalDesc> painted, Accumulation mode) {
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .lights = lights,
                                        .decals = painted,
                                        .environment = {.radiance = {0.15F, 0.15F, 0.17F}},
                                        .accumulation = mode};
        return f.render(
            frame, {.extent = kViewExtent, .readbacks = Readback::Display | Readback::Radiance},
            mode == Accumulation::Converge ? 512 : 64);
    };

    const renderer::CameraDesc direct = cameraAt({0.0, 0.3, 1.0});
    const double directFlip = meanFlip(displayBytes(render(direct, decals, Accumulation::Converge)),
                                       displayBytes(render(direct, decals, Accumulation::Temporal)),
                                       kViewExtent.width, kViewExtent.height);
    MESSAGE("decal seen directly: mean FLIP " << directFlip);
    CHECK(directFlip <= 0.05);

    // Facing the mirror with the wall behind the camera: the decal shows only in the reflection.
    // The real-time mirror reads the reflected scene a few percent off the reference with or
    // without the decal (#58), so the gate is the decal's own effect: over the pixels the decal
    // changes in the reference, the radiance ratio with / without it must match within 5 %.
    renderer::CameraDesc reflected = cameraAt({0.0, 0.3, 0.0});
    reflected.rotation = facingBack;
    const auto referenceWith = render(reflected, decals, Accumulation::Converge);
    const auto referenceBare = render(reflected, {}, Accumulation::Converge);
    const auto realtimeWith = render(reflected, decals, Accumulation::Temporal);
    const auto realtimeBare = render(reflected, {}, Accumulation::Temporal);
    const auto sum = [](const renderer::FrameReadback& r, std::size_t i) {
        return static_cast<double>(r.radiance[i] + r.radiance[i + 1] + r.radiance[i + 2]);
    };
    std::array<double, 4> totals{}; // reference with, bare; real time with, bare
    std::size_t covered = 0;
    for (std::size_t i = 0; i < referenceWith.radiance.size(); i += 4) {
        const double with = sum(referenceWith, i);
        const double bare = sum(referenceBare, i);
        if (std::abs(with - bare) <= 0.2 * bare) {
            continue;
        }
        ++covered;
        totals[0] += with;
        totals[1] += bare;
        totals[2] += sum(realtimeWith, i);
        totals[3] += sum(realtimeBare, i);
    }
    const double referenceRatio = totals[0] / totals[1];
    const double realtimeRatio = totals[2] / totals[3];
    MESSAGE("decal in the mirror: " << covered << " px, with / without " << realtimeRatio
                                    << " real time, " << referenceRatio << " reference");
    CHECK(covered >= 100);
    CHECK(std::abs((realtimeRatio / referenceRatio) - 1.0) <= 0.05);
    MESSAGE("mirror view (whole, with the decal): mean FLIP "
            << meanFlip(displayBytes(referenceWith), displayBytes(realtimeWith), kViewExtent.width,
                        kViewExtent.height));
}

} // namespace kagami::test
