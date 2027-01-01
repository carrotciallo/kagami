// SPDX-License-Identifier: Apache-2.0
// Key light of toon surfaces (docs/rendering.md §4.6), gates 1 to 5 of RFC 0003 §3.7: the Generic
// model against a CPU evaluation, the filtered key visibility against a converged mean, the
// stability of the band, the energy balance against the physical material, and exposure.

#include "toon_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

/// Toon parameters that reproduce Lambert: the ramp is saturate(N.L) and the shade color black.
constexpr renderer::ToonDesc kLambert{.shadingShift = -0.5F, .shadingToony = 0.5F};

} // namespace

TEST_CASE("toon gate 1: the Generic model matches its CPU evaluation") {
    const ToonScene s;
    const std::array cases{
        // MToon's default band. The shaded half needs no light from the ball's own back faces.
        renderer::ToonDesc{.shadeColor = {0.2F, 0.2F, 0.2F}},
        renderer::ToonDesc{
            .shadeColor = {0.3F, 0.3F, 0.3F}, .shadingShift = 0.3F, .shadingToony = 0.4F},
        renderer::ToonDesc{.shadeColor = {0.1F, 0.1F, 0.1F}, .shadingToony = 1.0F}, // A step.
        renderer::ToonDesc{.shadeColor = {0.2F, 0.2F, 0.2F},
                           .rimColor = {0.5F, 0.5F, 0.5F},
                           .rimLightingMix = 0.5F,
                           .rimFresnelPower = 2.0F,
                           .rimLift = 0.1F}};
    const Vec3 l = normalize(Vec3{0.8F, 0.5F, 0.3F});
    const std::array lights{keyLight(l)};
    for (const bool doubleSided : {false, true}) {
        for (const renderer::ToonDesc& toon : cases) {
            CAPTURE(doubleSided);
            CAPTURE(toon.shadingToony);
            CAPTURE(toon.rimColor[0]);
            renderer::MaterialDesc material = matte(toon);
            material.doubleSided = doubleSided;
            const std::array instances{s.ball(material)};
            const auto r = s.render(s.frame(instances, lights, Accumulation::Mean), 4);
            const auto [mean, worst] = modelError(
                r, insideBall, [&](std::uint32_t x, std::uint32_t y, const Vec3& n, const Vec3& v) {
                    const auto facing = [&](const Vec3& at) { return double{dot(at, l)}; };
                    return litReflectance(toon, n, v, litFactor(toon, x, y, facing));
                });
            MESSAGE("mean error ", mean, ", worst ", worst);
            CHECK(mean < 0.002);
            // A step crosses the band within one pixel, where the f16 normals set the position.
            CHECK(worst < (toon.shadingToony == 1.0F ? 0.08 : 0.02));
        }
    }
}

TEST_CASE("toon gate 2: the filtered key visibility matches a converged mean") {
    const ToonScene s;
    // The ramp is 1 on the lit wall: the radiance is the visibility.
    const renderer::MaterialId floor = s.f.addMaterial(matte(renderer::ToonDesc{}));
    const renderer::MaterialId blocker = s.f.addMaterial(matte(std::nullopt));
    const renderer::Placement wall = placeAt({0.0, 0.0, -1.0}, {8.0F, 8.0F, 0.02F});
    // A 3 cm rod and a slab, out of the view, 1 m above the wall: a thin occluder and a wide
    // penumbra from a disk of 2 degrees.
    const renderer::Placement rod = placeAt({1.4, 0.0, 0.2}, {0.03F, 8.0F, 0.03F});
    const renderer::Placement slab = placeAt({3.0, 0.0, 0.2}, {1.6F, 8.0F, 0.05F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = s.box, .material = floor, .current = wall, .previous = wall},
        renderer::InstanceDesc{.mesh = s.box, .material = blocker, .current = rod, .previous = rod},
        renderer::InstanceDesc{
            .mesh = s.box, .material = blocker, .current = slab, .previous = slab}};
    const Vec3 l = normalize(Vec3{1.0F, 0.0F, 0.9F});
    const std::array lights{keyLight(l, 0.0349F)};
    const double lit = 0.8 * kIlluminance / kPi;
    const auto everywhere = [](std::uint32_t, std::uint32_t) { return true; };

    const auto reference = s.render(s.frame(instances, lights, Accumulation::Mean), 1024);
    {
        // The scene holds lit, shadowed and penumbra pixels.
        std::array<std::size_t, 3> kinds{};
        for (std::size_t i = 0; i < reference.radiance.size() / 4; ++i) {
            const double v = luminanceAt(reference, i) / lit;
            ++kinds.at((v < 0.02 ? 0U : 1U) + (v > 0.98 ? 1U : 0U));
        }
        CAPTURE(kinds[0]);
        CAPTURE(kinds[1]);
        CAPTURE(kinds[2]);
        CHECK(std::ranges::all_of(kinds, [](std::size_t n) { return n > 1000; }));
    }
    const Difference still =
        compare(s.render(s.frame(instances, lights, Accumulation::Temporal), 48), reference, lit,
                everywhere);
    MESSAGE("still: rms ", still.rms, ", p95 ", still.p95, ", worst ", still.worst);
    CHECK(still.rms < 0.03);
    CHECK(still.p95 < 0.06);

    // The camera glides 1 cm per frame along the wall: shadow edges neither lag nor smear.
    renderer::CameraDesc previous = s.camera;
    const auto moved = s.animate(s.frame(instances, lights, Accumulation::Temporal), 48,
                                 [&](std::uint32_t i, renderer::FrameDesc& frame) {
                                     frame.camera.position.x = 0.01 * (static_cast<double>(i) - 47);
                                     frame.previousCamera = i == 0 ? frame.camera : previous;
                                     previous = frame.camera;
                                 });
    const Difference motion = compare(moved, reference, lit, everywhere);
    MESSAGE("camera motion: rms ", motion.rms, ", p95 ", motion.p95, ", worst ", motion.worst);
    CHECK(motion.rms < 0.045); // 0.040
    CHECK(motion.p95 < 0.08);

    // The slab and the rod slide 2 cm per frame: the shadow follows them.
    std::array sliding = instances;
    const auto shifted = s.animate(s.frame(sliding, lights, Accumulation::Temporal), 48,
                                   [&](std::uint32_t i, renderer::FrameDesc&) {
                                       for (std::size_t k = 1; k < sliding.size(); ++k) {
                                           sliding.at(k).previous = sliding.at(k).current;
                                           sliding.at(k).current.position.x =
                                               instances.at(k).current.position.x +
                                               (0.02 * (static_cast<double>(i) - 47));
                                           if (i == 0) {
                                               sliding.at(k).previous = sliding.at(k).current;
                                           }
                                       }
                                   });
    const Difference moving = compare(shifted, reference, lit, everywhere);
    MESSAGE("moving occluder: rms ", moving.rms, ", p95 ", moving.p95, ", worst ", moving.worst);
    CHECK(moving.rms < 0.08);
    CHECK(moving.p95 < 0.22); // 0.192
}

TEST_CASE("toon gate 3: the band is stable and follows a moving light") {
    const ToonScene s;
    const renderer::ToonDesc toon{.shadeColor = {0.2F, 0.2F, 0.2F}, .shadingToony = 0.95F};
    const std::array instances{s.ball(matte(toon))};
    const Stability band = stability(s, instances[0], 0.2, 0.8);
    MESSAGE("64 frames: at most ", band.toggles, " toggles, largest swing ", band.swing, ", ",
            band.between, " pixels in the band");
    CHECK(band.between > 50);
    CHECK(band.toggles <= 2);
    CHECK(band.swing < 0.05);

    const double scale = 0.6 * kIlluminance / kPi;
    // One degree per frame; the last frame against a still render under its light.
    std::array lights{keyLight({1.0F, 0.0F, 0.0F}, 0.004654F)};
    const auto lightAt = [](std::uint32_t i) {
        const float angle = static_cast<float>(i) * kPi / 180.0F;
        return keyLight(normalize(Vec3{std::cos(angle), 0.3F, std::sin(angle)}), 0.004654F);
    };
    const auto moved =
        s.animate(s.frame(instances, lights, Accumulation::Temporal), 40,
                  [&](std::uint32_t i, renderer::FrameDesc&) { lights[0] = lightAt(i); });
    const auto still = s.render(s.frame(instances, lights, Accumulation::Mean), 32);
    const std::array first{lightAt(0)};
    const auto start = s.render(s.frame(instances, first, Accumulation::Mean), 4);
    CHECK(compare(start, still, scale, insideBall).rms > 0.2); // The band moved.
    const Difference lag = compare(moved, still, scale, insideBall);
    MESSAGE("moving light: rms ", lag.rms, ", p95 ", lag.p95, ", worst ", lag.worst);
    // 0.136 and 0.067: the tint holds the band (docs/rendering.md §6.2), whose history lets go of
    // the old light only once the band has left the 3x3 pixels around.
    CHECK(lag.p95 < 0.16);
    CHECK(lag.rms < 0.08);
}

TEST_CASE("toon gate 4: a Lambert ramp matches the physical material under one and many lights") {
    const ToonScene s;
    const Vec3 l = normalize(Vec3{0.5F, 0.6F, 0.7F});
    std::vector lights{keyLight(l)};
    const std::array toon{s.ball(matte(kLambert))};
    const std::array physical{s.ball(matte(std::nullopt))};
    const double scale = 0.8 * kIlluminance / kPi;
    const auto difference = [&](std::uint32_t frames) {
        return compare(s.render(s.frame(toon, lights, Accumulation::Mean), frames),
                       s.render(s.frame(physical, lights, Accumulation::Mean), frames), scale,
                       insideBall);
    };
    const Difference key = difference(4);
    MESSAGE("key alone: rms ", key.rms, ", worst ", key.worst);
    CHECK(key.worst < 0.01);

    // A second light reaches the toon surface through direct_light, without the key light.
    lights.push_back({.type = renderer::LightType::Spot,
                      .placement = placeAt({-2.0, 1.0, 2.5}),
                      .intensity = 30.0F});
    // The rest is direct_light's noise in the physical image, which halves with four times the
    // frames.
    const Difference two = difference(1024);
    MESSAGE("with a second light: rms ", two.rms, ", worst ", two.worst);
    CHECK(two.rms < 0.015);

    // Above 128 emitters DI also resamples over space and time.
    for (std::uint32_t i = 0; i < 199; ++i) {
        const float angle = static_cast<float>(i) * 2.399963F;
        const float height = 2.0F * ((static_cast<float>(i) / 199.0F) - 0.5F);
        const float radius = 2.4F * std::sqrt(1.0F - (height * height));
        lights.push_back({.type = renderer::LightType::Spot,
                          .placement = placeAt(
                              {radius * std::cos(angle), 2.4F * height, radius * std::sin(angle)}),
                          .intensity = 0.3F});
    }
    const auto mean = [&](std::span<const renderer::InstanceDesc> instances) {
        const auto r = s.render(s.frame(instances, lights, Accumulation::Mean), 256);
        double sum = 0.0;
        std::size_t count = 0;
        for (std::uint32_t y = 0; y < r.height; ++y) {
            for (std::uint32_t x = 0; x < r.width; ++x) {
                if (insideBall(x, y)) {
                    sum += luminanceAt(r, (std::size_t{y} * r.width) + x);
                    ++count;
                }
            }
        }
        return sum / static_cast<double>(count);
    };
    const double ratio = mean(toon) / mean(physical);
    MESSAGE("201 lights: mean ratio ", ratio);
    CHECK(ratio == doctest::Approx(1.0).epsilon(0.01));

    // The key light of a toon surface leaves the reference path physical.
    lights.resize(1);
    const auto converged = [&](std::span<const renderer::InstanceDesc> instances) {
        return s.render(s.frame(instances, lights, Accumulation::Converge), 2).radiance;
    };
    CHECK(converged(toon) == converged(physical));
}

TEST_CASE("toon gate 5: exposure does not move the band") {
    const ToonScene s;
    const std::array instances{s.ball(matte(renderer::ToonDesc{.shadeColor = {0.2F, 0.2F, 0.2F}}))};
    const std::array lights{keyLight(normalize(Vec3{0.8F, 0.5F, 0.3F}), 0.004654F)};
    renderer::FrameDesc frame = s.frame(instances, lights, Accumulation::Temporal);
    const auto reference = s.render(frame, 16);
    const double scale = 0.8 * kIlluminance / kPi;
    for (const float ev100 : {-3.0F, 6.0F}) {
        CAPTURE(ev100);
        frame.camera.ev100 = ev100;
        frame.previousCamera = frame.camera;
        CHECK(compare(s.render(frame, 16), reference, scale, insideBall).worst < 0.045); // 0.034
    }
    // A step of the exposure within one history.
    const auto stepped = s.animate(frame, 17, [](std::uint32_t i, renderer::FrameDesc& f) {
        f.camera.ev100 = i < 16 ? 0.0F : 2.0F;
        f.previousCamera = f.camera;
    });
    CHECK(compare(stepped, reference, scale, insideBall).worst < 0.005);
}

TEST_CASE("toon materials without a key light are physical; the key light is one, not a rect" *
          doctest::test_suite("gpu-smoke")) {
    const ToonScene s;
    std::vector lights{keyLight({0.0F, 0.0F, 1.0F})};
    const std::array toon{s.ball(matte(renderer::ToonDesc{.shadeColor = {0.5F, 0.0F, 0.0F}}))};
    const std::array physical{s.ball(matte(std::nullopt))};
    lights[0].toonKey = false;
    CHECK(s.render(s.frame(toon, lights, Accumulation::Temporal), 2).radiance ==
          s.render(s.frame(physical, lights, Accumulation::Temporal), 2).radiance);

    const auto rejected = [&] {
        unwrap(s.f.device->beginFrame(), "beginFrame");
        const auto r = s.f.renderer->renderFrame(s.frame(toon, lights, Accumulation::Temporal),
                                                 {.extent = kExtent});
        return !r && r.error().code == ErrorCode::InvalidArgument;
    };
    lights[0].toonKey = true;
    lights.push_back(lights[0]);
    CHECK(rejected());
    lights.pop_back();
    lights[0].type = renderer::LightType::Rect;
    CHECK(rejected());
    // A frame that fails leaves the device frame open: finish with a good one.
    lights[0].type = renderer::LightType::Directional;
    unwrap(s.f.renderer->renderFrame(s.frame(toon, lights, Accumulation::Temporal),
                                     {.extent = kExtent}),
           "renderFrame");
}

} // namespace kagami::test
