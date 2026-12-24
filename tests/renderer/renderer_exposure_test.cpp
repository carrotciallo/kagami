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
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <tuple>
#include <utility>
#include <vector>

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

/// Mean radiance (absolute, before the DRT) of a sunlit white floor after `steps` runs of
/// (EV100, frames) in Temporal accumulation, resetting history only on the first frame.
[[nodiscard]] double litMeanRadiance(const RendererFixture& f,
                                     std::initializer_list<std::pair<float, int>> steps) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial({.metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = white, .current = place, .previous = place}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 2.0F}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    bool first = true;
    int remaining = 0;
    for (const auto& [ev100, frames] : steps) {
        remaining += frames;
    }
    for (const auto& [ev100, frames] : steps) {
        camera.ev100 = ev100;
        for (int i = 0; i < frames; ++i) {
            --remaining;
            unwrap(f.device->beginFrame(), "beginFrame");
            unwrap(
                f.renderer->renderFrame({.camera = camera,
                                         .previousCamera = camera,
                                         .instances = instances,
                                         .lights = lights,
                                         .accumulation = renderer::Accumulation::Temporal,
                                         .resetHistory = std::exchange(first, false)},
                                        {.extent = kExtent,
                                         .readbacks = remaining == 0 ? renderer::Readback::Radiance
                                                                     : renderer::Readback::None}),
                "renderFrame");
        }
    }
    const renderer::FrameReadback r = value(f.renderer->readback(), "readback");
    double sum = 0.0;
    for (std::size_t i = 0; i < r.radiance.size(); i += 4) {
        sum += r.radiance[i + 1];
    }
    return 4.0 * sum / static_cast<double>(r.radiance.size());
}

/// Alternating emissive stripes provide local variance for the history clip of the upscalers.
/// Uniform radiance would be clipped to the new exposure even if the history were not rescaled.
[[nodiscard]] std::vector<float> upscaledExposureStep(renderer::Upscaler upscaler, float previousEv,
                                                      float currentEv) {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId dark = f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                     .emissive = {0.01F, 0.01F, 0.01F},
                                                     .metallic = 0.0F});
    const renderer::MaterialId bright = f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                       .emissive = {0.08F, 0.08F, 0.08F},
                                                       .metallic = 0.0F});
    std::array<renderer::InstanceDesc, 10> instances;
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const renderer::Placement place =
            placeAt({-1.8 + (static_cast<double>(i) * 0.4), 0.0, 0.0}, {0.4F, 10.0F, 1.0F});
        instances.at(i) = {.mesh = quad,
                           .material = i % 2 == 0 ? dark : bright,
                           .entity = static_cast<std::uint32_t>(i + 1),
                           .current = place,
                           .previous = place};
    }
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    for (int frame = 0; frame <= 24; ++frame) {
        camera.ev100 = frame == 24 ? currentEv : previousEv;
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame(
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .directLighting = false,
                    .indirectLighting = false,
                    .accumulation = renderer::Accumulation::Temporal,
                    .resetHistory = frame == 0,
                    .upscaling = renderer::Taau{.renderScale = 0.5F, .upscaler = upscaler}},
                   {.extent = kExtent,
                    .readbacks =
                        frame == 24 ? renderer::Readback::Radiance : renderer::Readback::None}),
               "renderFrame");
    }
    CHECK(f.renderer->stats().internalExtent.width == 32);
    CHECK(f.renderer->stats().internalExtent.height == 32);
    return value(f.renderer->readback(), "readback").radiance;
}

} // namespace

TEST_CASE("Exposure: pre-exposed histories follow an EV100 step without a brightness lag") {
    // The denoiser, translucent and fog histories store radiance times the frame's exposure; a
    // 2 EV step multiplies their stored values by 4 relative to the new exposure unless rescaled.
    double stepped = 0.0;
    double steady = 0.0;
    {
        const RendererFixture f;
        stepped = litMeanRadiance(f, {{0.0F, 24}, {2.0F, 1}});
    }
    {
        const RendererFixture f;
        steady = litMeanRadiance(f, {{2.0F, 25}});
    }
    CAPTURE(stepped);
    CAPTURE(steady);
    REQUIRE(steady > 0.0);
    CHECK(std::abs((stepped / steady) - 1.0) <= 0.02);
}

TEST_CASE("Exposure: upscaler histories follow EV100 steps in both directions") {
    using enum renderer::Upscaler;
    for (const auto& [upscaler, previousEv, currentEv] :
         {std::tuple{Taau, 0.0F, 2.0F}, std::tuple{Taau, 2.0F, 0.0F}, std::tuple{Fsr3, 0.0F, 2.0F},
          std::tuple{Fsr3, 2.0F, 0.0F}}) {
        const std::vector<float> stepped = upscaledExposureStep(upscaler, previousEv, currentEv);
        const std::vector<float> steady = upscaledExposureStep(upscaler, currentEv, currentEv);
        REQUIRE(stepped.size() == std::size_t{kExtent.width} * kExtent.height * 4);
        REQUIRE(stepped.size() == steady.size());
        double difference = 0.0;
        double reference = 0.0;
        for (std::size_t i = 1; i < steady.size(); i += 4) {
            difference += std::abs(stepped.at(i) - steady.at(i));
            reference += std::abs(steady.at(i));
        }
        CAPTURE((upscaler == Fsr3));
        CAPTURE(previousEv);
        CAPTURE(currentEv);
        REQUIRE(reference > 0.0);
        CHECK(difference / reference <= 0.02);
    }
}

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

TEST_CASE("A frame rejected by the overlay publishes neither exposure nor acoustic readbacks" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const ExposureScene scene(f);
    const renderer::Placement place = placeAt({}, {20.0F, 20.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = scene.quad, .material = scene.bright, .current = place, .previous = place}};
    const std::array heard{renderer::AcousticSourceDesc{.key = 1, .position = {0.0, 0.0, 2.0}}};
    const std::array unheard{renderer::AcousticSourceDesc{.key = 2, .position = {0.0, 0.0, 2.0}}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    camera.exposure = renderer::ExposureMode::Auto;
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .directLighting = false,
                              .indirectLighting = false};
    constexpr renderer::FrameTarget kTarget{.extent = kExtent};
    const auto draw = [&](const renderer::FrameTarget& target) {
        unwrap(f.device->beginFrame(), "begin frame");
        return f.renderer->renderFrame(frame, target);
    };

    // Give the first slot real data, so its untouched bytes after a failed draw are not zeros.
    frame.acousticSources = heard;
    unwrap(draw(kTarget), "warm the readbacks");
    // After submit, the current slot has not been waited on yet.
    CHECK(f.renderer->acoustics().sources.empty());
    const auto slot = f.device->frameIndex() % rhi::kFramesInFlight;
    frame.acousticSources = {};
    for (std::uint32_t i = 1; i < rhi::kFramesInFlight; ++i) {
        unwrap(draw(kTarget), "warm the other slots");
    }
    frame.acousticSources = unheard;
    frame.resetHistory = true;
    renderer::FrameTarget rejected = kTarget;
    rejected.overlay =
        renderer::OverlayRecorder{.record = [](void*, rg::RenderGraph&, rg::TextureId,
                                               platform::Extent) -> Result<rg::TextureId> {
            return makeError(ErrorCode::InvalidArgument, "test rejects scheduling the overlay");
        }};
    const auto failed = draw(rejected);
    REQUIRE_FALSE(failed.has_value());
    CHECK((failed.error().code == ErrorCode::InvalidArgument));
    REQUIRE(f.device->frameIndex() % rhi::kFramesInFlight == slot);

    frame.resetHistory = false;
    frame.acousticSources = {};
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        unwrap(draw(kTarget), "render after the rejected frame");
    }
    CHECK(f.renderer->stats().ev100 == camera.ev100);
    CHECK(f.renderer->acoustics().sources.empty());
    CHECK_FALSE(f.renderer->acoustics().reflections.has_value());

    // The next successfully submitted histogram is accepted at the usual latency.
    unwrap(draw(kTarget), "consume the next valid readback");
    CHECK(f.renderer->stats().ev100 ==
          doctest::Approx(expectedEv(ExposureScene::kBright)).epsilon(1e-5));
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
