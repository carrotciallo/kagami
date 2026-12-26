// SPDX-License-Identifier: Apache-2.0
// Moving waves (docs/rendering.md §9.7): their slope at any distance, their period, and still and
// moving water in the real-time path against the reference.
#include "denoise_gate.hpp"
#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 128};
constexpr float kSlope = 0.2F;
constexpr float kRoughness = 0.1F;

[[nodiscard]] Quat aboutX(float angle) {
    return quatFromAxisAngle({1.0F, 0.0F, 0.0F}, angle);
}

/// Normal (xyz) and roughness of each pixel of water of 1 m waves, seen from `height` above `x`.
[[nodiscard]] std::vector<double> waterFrom(const RendererFixture& f, renderer::MeshId quad,
                                            renderer::MaterialId water, double x, double height,
                                            double time) {
    const renderer::Placement at =
        placeAt({x, 0.0, 0.0}, {200.0F, 200.0F, 1.0F}, aboutX(-0.5F * kPi));
    const std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = water, .current = at, .previous = at}};
    renderer::CameraDesc camera = cameraAt({x, height, 0.0});
    camera.rotation = aboutX(-0.5F * kPi);
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                                    .time = time};
    const renderer::FrameReadback seen =
        f.render(frame, {.extent = kExtent, .readbacks = Readback::Denoiser});
    std::vector<double> out(seen.denoiser.normal.size());
    std::ranges::transform(seen.denoiser.normal, out.begin(), halfToDouble);
    return out;
}

[[nodiscard]] double meanDifference(const std::vector<double>& a, const std::vector<double>& b) {
    REQUIRE(a.size() == b.size());
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        sum += std::abs(a[i] - b[i]);
    }
    return sum / static_cast<double>(a.size());
}

/// Red posts in a pool of waves under a blue sky and a sun: edges for the waves to bend.
struct Pool {
    explicit Pool(const RendererFixture& f) {
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MeshId box = f.addMesh(makeBox());
        const renderer::MaterialId water =
            f.addMaterial({.baseColorFactor = {0.02F, 0.03F, 0.03F, 1.0F},
                           .metallic = 0.0F,
                           .roughness = 0.0F,
                           .waveSlope = 0.08F,
                           .waveLength = 2.0F});
        const renderer::MaterialId red = f.addMaterial(
            {.baseColorFactor = {0.6F, 0.1F, 0.05F, 1.0F}, .metallic = 0.0F, .roughness = 0.6F});
        const renderer::Placement surface =
            placeAt({0.0, 0.0, -10.0}, {60.0F, 60.0F, 1.0F}, aboutX(-0.5F * kPi));
        instances[0] = {.mesh = quad, .material = water, .current = surface, .previous = surface};
        for (std::size_t i = 1; i < instances.size(); ++i) {
            const double x = (0.8 * static_cast<double>(i)) - 2.4;
            const renderer::Placement post = placeAt({x, 1.0, -4.0}, {0.3F, 2.0F, 0.3F});
            instances[i] = {.mesh = box, .material = red, .current = post, .previous = post};
        }
    }

    [[nodiscard]] renderer::FrameDesc frame(Accumulation accumulation) const {
        renderer::CameraDesc camera = cameraAt({0.0, 1.0, 0.0}, 0.8F);
        camera.rotation = aboutX(-0.15F);
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .environment = {.radiance = {0.4F, 0.6F, 1.0F}},
                .accumulation = accumulation,
                .time = 3.0};
    }

    std::array<renderer::InstanceDesc, 6> instances;
    std::array<renderer::LightDesc, 1> lights{
        {{.type = renderer::LightType::Directional,
          .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, aboutX(-0.7F)),
          .intensity = 3.0F}}};
};

constexpr renderer::FrameTarget kDisplay{.extent = kExtent, .readbacks = Readback::Display};

} // namespace

TEST_CASE("waves keep their slope at any distance, move with time and repeat") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId water = f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                      .metallic = 0.0F,
                                                      .roughness = kRoughness,
                                                      .waveSlope = kSlope,
                                                      .waveLength = 1.0F});
    // A pixel of the nearest view is a few centimeters wide, one of the farthest most of a wave.
    double hiddenBefore = 0.0;
    for (const double height : {4.0, 15.0, 60.0}) {
        const std::vector<double> pixels = waterFrom(f, quad, water, 0.0, height, 0.0);
        double shown = 0.0;
        double hidden = 0.0;
        for (std::size_t i = 0; i < pixels.size(); i += 4) {
            const double y = pixels[i + 1];
            shown += ((pixels[i] * pixels[i]) + (pixels[i + 2] * pixels[i + 2])) / (y * y);
            hidden += std::pow(pixels[i + 3], 4.0) - std::pow(kRoughness, 4.0);
        }
        const double count = static_cast<double>(pixels.size()) / 4.0;
        const double slope = std::sqrt((shown + hidden) / count);
        MESSAGE("from " << height << " m: slope " << slope << ", its variance in the roughness "
                        << hidden / count);
        CHECK(slope == doctest::Approx(kSlope).epsilon(0.1));
        CHECK(hidden / count > hiddenBefore);
        hiddenBefore = hidden / count;
    }
    const std::vector<double> still = waterFrom(f, quad, water, 0.0, 4.0, 0.0);
    CHECK(meanDifference(still, waterFrom(f, quad, water, 0.0, 4.0, 0.25)) > 0.02);
    CHECK(meanDifference(still, waterFrom(f, quad, water, 0.0, 4.0, 1024.0)) < 0.002);
    CHECK(meanDifference(still, waterFrom(f, quad, water, 3072.0, 4.0, 0.0)) < 0.002);
}

TEST_CASE("waves throw the same light in the real-time path as in the reference") {
    const RendererFixture f;
    const Pool pool(f);
    const auto reference =
        displayBytes(f.render(pool.frame(Accumulation::Converge), kDisplay, 512));
    const auto realtime = displayBytes(f.render(pool.frame(Accumulation::Temporal), kDisplay, 64));
    const double flip = meanFlip(reference, realtime, kExtent.width, kExtent.height);
    MESSAGE("mean FLIP " << flip);
    CHECK(flip <= 0.045);
}

TEST_CASE("waves in motion keep their reflections sharp") {
    const RendererFixture f;
    const Pool pool(f);
    const auto reference =
        displayBytes(f.render(pool.frame(Accumulation::Converge), kDisplay, 512));
    constexpr std::uint32_t kFrames = 32;
    constexpr double kStep = 1.0 / 60.0;
    // The last frame shows the water as the reference does.
    const auto moving = [&](double timeStep) {
        renderer::FrameDesc frame = pool.frame(Accumulation::Temporal);
        const double end = frame.time;
        renderer::FrameTarget target{.extent = kExtent};
        for (std::uint32_t i = 0; i < kFrames; ++i) {
            const std::uint32_t left = kFrames - 1 - i;
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            frame.time = end - (left * kStep);
            frame.timeStep = timeStep;
            target.readbacks = left == 0 ? Readback::Display : Readback::None;
            unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
        }
        const auto shown = displayBytes(value(f.renderer->readback(), "readback"));
        return meanFlip(reference, shown, kExtent.width, kExtent.height);
    };
    const double flip = moving(kStep);
    const double averaged = moving(0.0);
    MESSAGE("mean FLIP " << flip << ", with the history of still water " << averaged);
    CHECK(flip <= 0.062);
    CHECK(flip < 0.9 * averaged);
}

} // namespace kagami::test
