// SPDX-License-Identifier: Apache-2.0
// The compact BSDF intersection list must not change which analytic emitters are visible.

#include "renderer_fixtures.hpp"

#include <kagami/core/hash.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::LightDesc;
using renderer::LightType;

struct LightScene {
    static constexpr renderer::Placement kSpherePlace{.position = {0.0, -0.75, 0.8},
                                                      .scale = {0.45F, 0.45F, 0.45F}};
    RendererFixture fixture;
    std::array<renderer::InstanceDesc, 2> instances{
        renderer::InstanceDesc{.mesh = fixture.addMesh(makeQuad(8.0F)),
                               .material =
                                   fixture.addMaterial({.metallic = 1.0F, .roughness = 0.0F}),
                               .current = placeAt({}),
                               .previous = placeAt({})},
        renderer::InstanceDesc{.mesh = fixture.addMesh(makeSphere(16, 32)),
                               .material = fixture.addMaterial({.roughness = 0.7F}),
                               .current = kSpherePlace,
                               .previous = kSpherePlace}};

    [[nodiscard]] renderer::FrameDesc frame(std::span<const LightDesc> lights,
                                            Accumulation accumulation) const {
        const auto camera = cameraAt({0.0, 0.0, 3.0});
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .accumulation = accumulation,
                .subsurface = false};
    }
};

/// Three visible shapes behind the camera. Their input order differs from their GPU IDs.
[[nodiscard]] std::array<LightDesc, 3> visibleLights() {
    return {
        LightDesc{.type = LightType::Rect,
                  .placement = placeAt({-1.1, 0.0, 4.0}),
                  .intensity = 12.0F,
                  .color = {1.0F, 0.0F, 0.0F},
                  .size = {0.85F, 0.85F}},
        LightDesc{.type = LightType::Spot,
                  .placement = placeAt({1.1, 0.0, 4.0}),
                  .intensity = 4.0F,
                  .color = {0.0F, 1.0F, 0.0F},
                  .radius = 0.38F},
        LightDesc{.type = LightType::Directional,
                  .placement = placeAt({}),
                  .intensity = 0.25F,
                  .color = {0.0F, 0.0F, 1.0F},
                  .angularRadius = 0.12F},
    };
}

[[nodiscard]] LightDesc smallLight(std::uint32_t i, std::uint32_t count, float radius = 0.0F) {
    const std::uint32_t row = i / 32U;
    return {.type = LightType::Spot,
            .placement = placeAt({0.23 * (static_cast<double>(i % 32U) - 15.5),
                                  0.19 * (static_cast<double>(row) - 15.5), 3.6}),
            .intensity = 2.0F / static_cast<float>(count),
            .radius = radius};
}

[[nodiscard]] bool hasDominantColor(std::span<const float> pixels, std::size_t channel) {
    for (std::size_t i = 0; i < pixels.size(); i += 4U) {
        const float c = pixels[i + channel];
        if (c > 1.0F && c > 3.0F * std::max(pixels[i + ((channel + 1U) % 3U)],
                                            pixels[i + ((channel + 2U) % 3U)])) {
            return true;
        }
    }
    return false;
}

constexpr std::array kPassNames{"di_candidates", "gi_trace", "spec_trace", "reference_pt"};
constexpr std::uint32_t kWarmupFrames = 16;
constexpr std::uint32_t kTimedFrames = 32;

void report(std::string_view name, std::vector<double>& samples) {
    if (samples.empty()) {
        return;
    }
    std::ranges::sort(samples);
    const std::size_t n = samples.size();
    const double median = (samples[(n - 1U) / 2U] + samples[n / 2U]) * 0.5;
    MESSAGE(name << " p50=" << median << " ms p95=" << samples[(((n * 95U) + 99U) / 100U) - 1U]
                 << " ms n=" << n);
}

void measure(const RendererFixture& f, renderer::FrameDesc frame) {
    const renderer::FrameTarget target{.extent = {320, 184}};
    std::vector<double> spans;
    std::vector<double> intervals;
    std::array<std::vector<double>, kPassNames.size()> passes;
    const double msPerTick = f.device->timestampPeriod() * 1e-6;
    std::uint64_t previousEnd = 0;
    for (std::uint32_t i = 0; i < kWarmupFrames + kTimedFrames + rhi::kFramesInFlight; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
        if (i < kWarmupFrames + rhi::kFramesInFlight) {
            continue;
        }
        const auto span = f.renderer->frameSpan();
        if (!span) {
            FAIL("no GPU timestamps for the measured frame");
            return;
        }
        CHECK(span->frame + rhi::kFramesInFlight == f.device->frameIndex());
        spans.push_back(static_cast<double>(span->ticks) * msPerTick);
        std::uint64_t end = 0;
        for (const rg::PassTiming& pass : f.renderer->stats().passes) {
            end = std::max(end, pass.end);
            for (std::size_t j = 0; j < kPassNames.size(); ++j) {
                if (pass.name == kPassNames[j]) {
                    passes[j].push_back(static_cast<double>(pass.end - pass.begin) * msPerTick);
                }
            }
        }
        if (previousEnd != 0U) {
            REQUIRE(end > previousEnd);
            intervals.push_back(static_cast<double>(end - previousEnd) * msPerTick);
        }
        previousEnd = end;
    }
    REQUIRE(spans.size() == kTimedFrames);
    report("frame-span", spans);
    report("completion-interval", intervals);
    for (std::size_t j = 0; j < kPassNames.size(); ++j) {
        report(kPassNames[j], passes[j]);
    }
}

} // namespace

TEST_CASE(
    "BSDF rays keep rect, spherical spot and directional disk reflections among delta lights") {
    const LightScene scene;
    const auto area = visibleLights();
    // A directional delta is sorted ahead of both finite area lights. A punctual delta remains
    // interleaved between those finite lights, so compact indices differ from original light IDs.
    const std::array lights{smallLight(0, 6), area[0], LightDesc{.intensity = 0.1F},
                            smallLight(1, 6), area[1], area[2]};
    const renderer::FrameTarget target{.extent = {48, 48},
                                       .readbacks = renderer::Readback::Radiance};
    for (const Accumulation mode : {Accumulation::Temporal, Accumulation::Converge}) {
        CAPTURE(static_cast<int>(mode));
        const auto frame = scene.fixture.render(scene.frame(lights, mode), target, 12);
        REQUIRE(frame.radiance.size() == 48U * 48U * 4U);
        CHECK(std::ranges::all_of(frame.radiance, [](float v) { return std::isfinite(v); }));
        for (std::size_t channel = 0; channel < 3U; ++channel) {
            CAPTURE(channel);
            CHECK(hasDominantColor(frame.radiance, channel));
        }
    }
}

TEST_CASE("analytic-light intersection cost at 256 and 1024 lights" *
          doctest::test_suite("gpu-perf")) {
    const LightScene scene;
    const auto visible = visibleLights();
    // Fixed frame size, geometry, seeds, and three dominant area emitters; the count changes only
    // the low-power punctual grid. Convert that same grid to spheres for the all-area control.
    for (const auto& [count, radius] : std::array{std::pair{3U, 0.0F}, std::pair{256U, 0.0F},
                                                  std::pair{1024U, 0.0F}, std::pair{256U, 0.07F}}) {
        std::vector<LightDesc> lights(visible.begin(), visible.end());
        for (auto i = static_cast<std::uint32_t>(visible.size()); i < count; ++i) {
            lights.push_back(smallLight(i, count, radius));
        }
        for (const Accumulation mode : {Accumulation::Temporal, Accumulation::Converge}) {
            MESSAGE("analytic-lights count=" << count
                                             << " area=" << (radius > 0.0F ? count : visible.size())
                                             << " mode=" << static_cast<int>(mode));
            measure(scene.fixture, scene.frame(lights, mode));
            // Fixed-seed, untimed radiance for direct A/B shader comparisons.
            const auto result = scene.fixture.render(
                scene.frame(lights, mode),
                {.extent = {320, 184}, .readbacks = renderer::Readback::Radiance}, 4);
            CHECK(std::ranges::all_of(result.radiance, [](float v) { return std::isfinite(v); }));
            MESSAGE("radiance hash=" << hash64(std::as_bytes(std::span(result.radiance))));
        }
    }
}

} // namespace kagami::test
