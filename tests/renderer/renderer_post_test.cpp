// SPDX-License-Identifier: Apache-2.0
// Post-processing tests (docs/rendering.md §11): bloom, flare and glare energy conservation,
// depth of field and motion blur.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

/// EV100 whose exposure 1 / (1.2 * 2^EV100) is exactly 1.
constexpr float kUnitExposureEv = -0.26303440583379F; // -log2(1.2)

/// Display bytes of `r` for ldr_flip (RGBA8 words, little-endian).
[[nodiscard]] std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& r) {
    std::vector<std::uint8_t> out;
    out.reserve(r.display.size() * 4);
    for (const std::uint32_t word : r.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            out.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return out;
}

/// A camera at the origin looking down -Z through an f/1, 50 mm lens focused at 1 m.
[[nodiscard]] renderer::CameraDesc lensCamera() {
    renderer::CameraDesc camera = cameraAt({});
    camera.ev100 = kUnitExposureEv;
    camera.fNumber = 1.0F;
    camera.focusDistance = 1.0F;
    return camera;
}

} // namespace

TEST_CASE("Bloom conserves the mean scene radiance within 1 % and spreads a bright emitter") {
    // 480x270 runs odd levels (135, 17, 9, 5). Far smaller images lose energy that the coarsest
    // levels smear past the border.
    constexpr platform::Extent kBloomExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {1000.0F, 1000.0F, 1000.0F}});
    const renderer::Placement place = placeAt({}, {0.2F, 0.2F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kBloomExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target);
    frame.bloom = 0.5F;
    const auto bloomed = f.render(frame, target);
    REQUIRE(plain.radiance.size() == bloomed.radiance.size());

    double plainSum = 0.0;
    double bloomedSum = 0.0;
    for (std::size_t i = 0; i < plain.radiance.size(); i += 4) {
        plainSum += plain.radiance[i + 1];
        bloomedSum += bloomed.radiance[i + 1];
    }
    CAPTURE(plainSum);
    CAPTURE(bloomedSum);
    CHECK(plainSum > 0.0);
    CHECK(std::abs(bloomedSum - plainSum) <= 0.01 * plainSum);

    // The emitter spans about 16 px. 24 px off its edge: black without bloom, lit by its halo with
    // it; the emitter's center loses energy to the halo.
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kBloomExtent.width) + x) * 4) + 1];
    };
    CHECK(green(plain, 240 + 32, 135) == 0.0F);
    CHECK(green(bloomed, 240 + 32, 135) > 0.0F);
    CHECK(green(bloomed, 240, 135) < green(plain, 240, 135));

    // Without a radiance readback drt adds the bloom itself, to the same display image.
    const auto displayed = [&](Readback readbacks) {
        return f.render(frame, {.extent = kBloomExtent, .readbacks = readbacks}).display;
    };
    CHECK(displayed(Readback::Display) == displayed(Readback::Display | Readback::Radiance));
}

TEST_CASE("Flare ghosts keep the scene radiance within 1 % and mirror an off-axis emitter") {
    constexpr platform::Extent kFlareExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {1000.0F, 1000.0F, 1000.0F}});
    // About 60 px right of the center: ghosts at -120, -60, -30 and +36 px stay on screen.
    const renderer::Placement place = placeAt({0.73, 0.0, 0.0}, {0.2F, 0.2F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kFlareExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target);
    frame.flare = 0.5F;
    const auto flared = f.render(frame, target);
    REQUIRE(plain.radiance.size() == flared.radiance.size());

    double plainSum = 0.0;
    double flaredSum = 0.0;
    for (std::size_t i = 0; i < plain.radiance.size(); i += 4) {
        plainSum += plain.radiance[i + 1];
        flaredSum += flared.radiance[i + 1];
    }
    CAPTURE(plainSum);
    CAPTURE(flaredSum);
    CHECK(plainSum > 0.0);
    CHECK(std::abs(flaredSum - plainSum) <= 0.01 * plainSum);

    // The s = -1 ghost mirrors the emitter through the center; the emitter loses energy to it.
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kFlareExtent.width) + x) * 4) + 1];
    };
    CHECK(green(plain, 240 - 60, 135) == 0.0F);
    CHECK(green(flared, 240 - 60, 135) > 0.0F);
    CHECK(green(flared, 240 + 60, 135) < green(plain, 240 + 60, 135));
}

TEST_CASE("Glare keeps the scene radiance within 1 % and spreads spikes along the blade lines") {
    // Large enough that the 252 px spike tails stay on screen: off-screen spikes lose energy.
    constexpr platform::Extent kGlareExtent{.width = 960, .height = 540};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {1000.0F, 1000.0F, 1000.0F}});
    const renderer::Placement place = placeAt({}, {0.1F, 0.1F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    camera.bladeCount = 6; // Three spike lines: 0, 60 and 120 degrees.
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kGlareExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target);
    frame.glare = 0.5F;
    const auto glared = f.render(frame, target);
    REQUIRE(plain.radiance.size() == glared.radiance.size());

    double plainSum = 0.0;
    double glaredSum = 0.0;
    for (std::size_t i = 0; i < plain.radiance.size(); i += 4) {
        plainSum += plain.radiance[i + 1];
        glaredSum += glared.radiance[i + 1];
    }
    CAPTURE(plainSum);
    CAPTURE(glaredSum);
    CHECK(plainSum > 0.0);
    CHECK(std::abs(glaredSum - plainSum) <= 0.01 * plainSum);

    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kGlareExtent.width) + x) * 4) + 1];
    };
    // 96 px from the center: on the 0-degree line, and at 30 degrees, between two lines.
    const float onLine = green(glared, 480 + 96, 270);
    const float between = green(glared, 480 + 83, 270 + 48);
    CAPTURE(onLine);
    CAPTURE(between);
    CHECK(green(plain, 480 + 96, 270) == 0.0F);
    CHECK(onLine > 4.0F * between);

    // A round aperture (0 blades) has no starburst: the glare pass is skipped.
    frame.camera.bladeCount = 0;
    const auto round = f.render(frame, target);
    CHECK((round.radiance == plain.radiance));
}

TEST_CASE("DoF: a plane in focus keeps FLIP <= 0.01 against the image without DoF") {
    constexpr platform::Extent kDofExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId dim = f.addMaterial({.emissive = {0.1F, 0.1F, 0.1F}});
    const renderer::MaterialId bright = f.addMaterial({.emissive = {0.5F, 0.5F, 0.5F}});
    std::vector<renderer::InstanceDesc> instances;
    const renderer::Placement wall = placeAt({0.0, 0.0, -1.0}, {4.0F, 4.0F, 1.0F});
    instances.push_back({.mesh = quad, .material = dim, .current = wall, .previous = wall});
    for (int i = -4; i <= 4; ++i) { // 2 cm stripes, 1 mm in front of the wall.
        const renderer::Placement stripe = placeAt({0.08 * i, 0.0, -0.999}, {0.02F, 0.6F, 1.0F});
        instances.push_back(
            {.mesh = quad, .material = bright, .current = stripe, .previous = stripe});
    }
    renderer::FrameDesc frame{.camera = cameraAt({}),
                              .previousCamera = cameraAt({}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    frame.camera.ev100 = kUnitExposureEv;
    frame.previousCamera = frame.camera;
    const renderer::FrameTarget target{.extent = kDofExtent, .readbacks = Readback::Display};
    const auto sharp = f.render(frame, target);
    frame.camera = lensCamera();
    frame.previousCamera = frame.camera;
    const auto focused = f.render(frame, target);
    const double flip =
        meanFlip(displayBytes(sharp), displayBytes(focused), kDofExtent.width, kDofExtent.height);
    CAPTURE(flip);
    CHECK(flip <= 0.01);
}

TEST_CASE("DoF: far and near emitters blur by their CoC; an emitter in focus stays sharp") {
    constexpr platform::Extent kDofExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F}});
    // CoC radius scale 0.05 * 270 / (4 tan 0.5) = 6.2 px: the far emitter at 10 m blurs by 5.9 px,
    // the near one at 0.3 m by 15 px, the one at 1 m not at all.
    const std::array placements{placeAt({-0.2, 0.0, -1.0}, {0.1F, 0.1F, 1.0F}),
                                placeAt({3.0, 0.0, -10.0}, {1.0F, 1.0F, 1.0F}),
                                placeAt({0.0, 0.06, -0.3}, {0.02F, 0.02F, 1.0F})};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(placements.size());
    for (const renderer::Placement& p : placements) {
        instances.push_back({.mesh = quad, .material = emitter, .current = p, .previous = p});
    }
    renderer::FrameDesc frame{.camera = cameraAt({}),
                              .previousCamera = cameraAt({}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kDofExtent, .readbacks = Readback::Radiance};
    const auto sharp = f.render(frame, target);
    frame.camera = lensCamera();
    frame.previousCamera = frame.camera;
    const auto blurred = f.render(frame, target);
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kDofExtent.width) + x) * 4) + 1];
    };

    // In focus (around x = 191): every pixel of its neighborhood within 1 %.
    for (std::uint32_t y = 115; y < 155; ++y) {
        for (std::uint32_t x = 165; x < 215; ++x) {
            CAPTURE(x);
            CAPTURE(y);
            REQUIRE(std::abs(green(blurred, x, y) - green(sharp, x, y)) <=
                    0.01F * std::max(green(sharp, x, y), 1.0F));
        }
    }
    // Far (x from about 302): 3 px past its right edge, dark when sharp and lit when blurred.
    std::uint32_t farEdge = 260;
    while (green(sharp, farEdge + 1, 135) > 0.0F) {
        ++farEdge;
    }
    while (green(sharp, farEdge + 1, 135) == 0.0F && farEdge < 400) {
        ++farEdge;
    }
    while (green(sharp, farEdge + 1, 135) > 0.0F) {
        ++farEdge;
    }
    CAPTURE(farEdge);
    REQUIRE(farEdge < 400);
    CHECK(green(sharp, farEdge + 3, 135) == 0.0F);
    CHECK(green(blurred, farEdge + 3, 135) > 0.0F);
    // Near (around y = 86): 8 px above its top edge.
    std::uint32_t nearTop = 0;
    while (green(sharp, 240, nearTop) == 0.0F && nearTop < 120) {
        ++nearTop;
    }
    CAPTURE(nearTop);
    REQUIRE(nearTop > 20);
    REQUIRE(nearTop < 120);
    CHECK(green(sharp, 240, nearTop - 8) == 0.0F);
    CHECK(green(blurred, 240, nearTop - 8) > 0.0F);
}

TEST_CASE("DoF: a tilted focus plane crossing the focal length stays finite" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto material = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F}});
    const auto place = placeAt({0.0, 0.0, -0.3}, {1.0F, 1.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = material, .current = place, .previous = place}};
    auto camera = lensCamera();
    camera.focusDistance = 0.051F;
    camera.tiltShift[1] = 0.9F;
    const auto result =
        f.render({.camera = camera,
                  .previousCamera = camera,
                  .instances = instances,
                  .directLighting = false,
                  .indirectLighting = false},
                 {.extent = {.width = 64, .height = 64}, .readbacks = Readback::Radiance});
    REQUIRE_FALSE(result.radiance.empty());
    CHECK(std::ranges::all_of(result.radiance, [](float value) { return std::isfinite(value); }));
}

TEST_CASE("Motion blur: a static scene is unchanged; a moving emitter smears along its motion, "
          "keeping its energy within 1 %") {
    constexpr platform::Extent kBlurExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F}});
    // 0.2 m at 3 m is about 16 px; the previous frame had it 0.4 m (about 33 px) to the left.
    const renderer::Placement now = placeAt({}, {0.2F, 0.2F, 1.0F});
    const renderer::Placement before = placeAt({-0.4, 0.0, 0.0}, {0.2F, 0.2F, 1.0F});
    std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = emitter, .current = now, .previous = now}};
    renderer::FrameDesc frame{.camera = cameraAt({0.0, 0.0, 3.0}),
                              .previousCamera = cameraAt({0.0, 0.0, 3.0}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kBlurExtent, .readbacks = Readback::Radiance};
    const auto still = f.render(frame, target);
    frame.camera.shutterAngle = std::numbers::pi_v<float>; // 180 degrees: half the motion.
    const auto stillShutter = f.render(frame, target);
    CHECK(stillShutter.radiance == still.radiance);

    instances[0].previous = before;
    frame.camera.shutterAngle = 0.0F;
    const auto sharp = f.render(frame, target);
    frame.camera.shutterAngle = std::numbers::pi_v<float>;
    const auto blurred = f.render(frame, target);
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kBlurExtent.width) + x) * 4) + 1];
    };
    std::uint32_t right = 240;
    while (green(sharp, right + 1, 135) > 0.0F) {
        ++right;
    }
    std::uint32_t top = 135;
    while (green(sharp, 240, top - 1) > 0.0F) {
        --top;
    }
    CAPTURE(right);
    CAPTURE(top);
    // Along the motion: lit 6 px past the edge (the blur reaches about 8 px). Across it: unchanged.
    CHECK(green(sharp, right + 6, 135) == 0.0F);
    CHECK(green(blurred, right + 6, 135) > 0.0F);
    CHECK(green(blurred, 240, top - 3) == green(sharp, 240, top - 3));
    double sharpSum = 0.0;
    double blurredSum = 0.0;
    for (std::size_t i = 0; i < sharp.radiance.size(); i += 4) {
        sharpSum += sharp.radiance[i + 1];
        blurredSum += blurred.radiance[i + 1];
    }
    CAPTURE(sharpSum);
    CAPTURE(blurredSum);
    CHECK(std::abs(blurredSum - sharpSum) <= 0.01 * sharpSum);
}

} // namespace kagami::test
