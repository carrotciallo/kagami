// SPDX-License-Identifier: Apache-2.0
// Histogram auto-exposure on the GPU (docs/rendering.md §11): a uniform emitter fills the view,
// so the trimmed histogram mean is the bin center of its EV100. resetHistory snaps after the
// readback latency; brightening and darkening steps converge within 0.25 EV in 3 time
// constants.

#include "renderer_fixtures.hpp"

#include <kagami/shader_lib/passes.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>

namespace kagami::test {
namespace {

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr float kFrameSeconds = 1.0F / 60.0F;

/// Bin center of a uniform luminance, as shaders/exposure.slang bins it.
[[nodiscard]] double expectedEv(double luminance) {
    const double ev = std::log2(luminance * 100.0 / 12.5);
    const double t = (ev - gpu::kExposureMinEv) / (gpu::kExposureMaxEv - gpu::kExposureMinEv);
    const double binEv =
        (gpu::kExposureMaxEv - gpu::kExposureMinEv) / static_cast<double>(gpu::kExposureBins);
    return gpu::kExposureMinEv + ((std::floor(t * gpu::kExposureBins) + 0.5) * binEv);
}

/// A view-filling emitter whose luminance the caller picks by material.
struct ExposureScene {
    explicit ExposureScene(const RendererFixture& f)
        : fixture(&f), quad(f.addMesh(makeQuad())),
          bright(f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                .emissive = {kBright, kBright, kBright},
                                .metallic = 0.0F})),
          dark(f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                              .emissive = {kDark, kDark, kDark},
                              .metallic = 0.0F})) {}

    /// Renders `frames` frames of the emitter, resetting history on the first if `reset`;
    /// returns the EV100 of the last.
    [[nodiscard]] float render(renderer::MaterialId material, int frames, bool reset) const {
        const renderer::Placement place = placeAt({}, {20.0F, 20.0F, 1.0F});
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = material, .current = place, .previous = place}};
        renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
        camera.exposure = renderer::ExposureMode::Auto;
        for (int i = 0; i < frames; ++i) {
            unwrap(fixture->device->beginFrame(), "beginFrame");
            unwrap(fixture->renderer->renderFrame({.camera = camera,
                                                   .previousCamera = camera,
                                                   .instances = instances,
                                                   .directLighting = false,
                                                   .indirectLighting = false,
                                                   .resetHistory = reset && i == 0,
                                                   .deltaSeconds = kFrameSeconds},
                                                  {.extent = kExtent}),
                   "renderFrame");
        }
        return fixture->renderer->stats().ev100;
    }

    static constexpr float kBright = 1.0F;
    static constexpr float kDark = 0.07F;
    const RendererFixture* fixture;
    renderer::MeshId quad;
    renderer::MaterialId bright;
    renderer::MaterialId dark;
};

} // namespace

TEST_CASE("Auto-exposure: resetHistory snaps to the histogram target after the readback "
          "latency" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const ExposureScene scene(f);
    // The reset frame and the next hold the camera's EV100 (0) until the histogram arrives.
    CHECK(scene.render(scene.bright, 2, true) == 0.0F);
    CHECK(scene.render(scene.bright, 1, false) ==
          doctest::Approx(expectedEv(ExposureScene::kBright)).epsilon(1e-5));
    // A cut to the darker emitter snaps again, discarding the bright frames still in flight.
    CHECK(scene.render(scene.dark, 2, true) ==
          doctest::Approx(expectedEv(ExposureScene::kBright)).epsilon(1e-5));
    CHECK(scene.render(scene.dark, 1, false) ==
          doctest::Approx(expectedEv(ExposureScene::kDark)).epsilon(1e-5));
}

TEST_CASE("Auto-exposure: brightening and darkening steps converge within 0.25 EV in 3 time "
          "constants" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const ExposureScene scene(f);
    const double bright = expectedEv(ExposureScene::kBright);
    const double dark = expectedEv(ExposureScene::kDark);
    CHECK(scene.render(scene.bright, 3, true) == doctest::Approx(bright).epsilon(1e-5));
    // The scene darkens without a reset: the image brightens with the 0.3 s constant, plus
    // kFramesInFlight frames of latency.
    const auto frames = [](double tau) {
        return static_cast<int>(std::ceil(3.0 * tau / kFrameSeconds)) + 2;
    };
    const double brightened = scene.render(scene.dark, frames(0.3), false);
    CAPTURE(brightened);
    CHECK(std::abs(brightened - dark) <= 0.25);
    // Half the brightening time is not enough: the step is still more than 0.25 EV away.
    const double halfway = scene.render(scene.bright, frames(1.0) / 2, false);
    CAPTURE(halfway);
    CHECK(std::abs(halfway - bright) > 0.25);
    const double darkened = scene.render(scene.bright, frames(1.0) - (frames(1.0) / 2), false);
    CAPTURE(darkened);
    CHECK(std::abs(darkened - bright) <= 0.25);
}

} // namespace kagami::test
