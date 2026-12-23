// SPDX-License-Identifier: Apache-2.0
// Key light of toon surfaces (docs/rendering.md §4.6), gates 1 to 5 of RFC 0003 §3.7: the Generic
// model against a CPU evaluation, the denoised key visibility against a converged mean, the
// stability of the band, the energy balance against the physical material, and exposure.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 192, .height = 128};
constexpr float kFov = 0.8F;
constexpr double kDistance = 3.0;
constexpr float kIlluminance = 10.0F;

/// A quaternion that turns local -Z, along which lights shine, to `direction` (unit).
[[nodiscard]] Quat shineAlong(const Vec3& direction) {
    const Vec3 from{0.0F, 0.0F, -1.0F};
    const Vec3 axis = cross(from, direction);
    if (length(axis) < 1e-6F) {
        return direction.z < 0.0F ? Quat{} : quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi);
    }
    return quatFromAxisAngle(normalize(axis),
                             std::acos(std::clamp(dot(from, direction), -1.0F, 1.0F)));
}

[[nodiscard]] renderer::LightDesc keyLight(const Vec3& towards, float angularRadius = 0.0F) {
    return {.type = renderer::LightType::Directional,
            .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, shineAlong(towards * -1.0F)),
            .intensity = kIlluminance,
            .angularRadius = angularRadius,
            .toonKey = true};
}

/// A diffuse material, so that the key light's physical response is Lambert's.
[[nodiscard]] renderer::MaterialDesc matte(std::optional<renderer::ToonDesc> toon) {
    return {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F},
            .metallic = 0.0F,
            .roughness = 1.0F,
            .specular = 0.0F,
            .toon = toon};
}

/// Toon parameters that reproduce Lambert: the ramp is saturate(N.L) and the shade color black.
constexpr renderer::ToonDesc kLambert{.shadingShift = -0.5F, .shadingToony = 0.5F};

[[nodiscard]] double luminanceAt(const renderer::FrameReadback& r, std::size_t pixel) {
    return (0.2627 * r.radiance[pixel * 4]) + (0.6780 * r.radiance[(pixel * 4) + 1]) +
           (0.0593 * r.radiance[(pixel * 4) + 2]);
}

/// Unit direction of the camera ray through pixel (x, y), the camera looking down -Z.
[[nodiscard]] Vec3 pixelRay(double x, double y) {
    const double f = 1.0 / std::tan(0.5 * kFov);
    const double aspect = static_cast<double>(kExtent.width) / kExtent.height;
    const double nx = ((x + 0.5) / kExtent.width * 2.0) - 1.0;
    const double ny = ((y + 0.5) / kExtent.height * 2.0) - 1.0;
    return normalize(Vec3{static_cast<float>(nx * aspect / f), static_cast<float>(-ny / f), -1.0F});
}

/// Outward normal where the ray of pixel (x, y) meets the unit sphere at the origin, seen from
/// (0, 0, kDistance).
[[nodiscard]] std::optional<Vec3> sphereNormal(double x, double y) {
    const Vec3 d = pixelRay(x, y);
    const double b = kDistance * d.z;
    const double h = (b * b) - (kDistance * kDistance) + 1.0;
    if (h <= 0.0) {
        return std::nullopt;
    }
    const auto t = static_cast<float>(-b - std::sqrt(h));
    return Vec3{d.x * t, d.y * t, static_cast<float>(kDistance) + (d.z * t)};
}

/// CPU evaluation of the Generic model (common/toon.slang) for a grey surface with visibility 1:
/// radiance per unit of key irradiance. The ramp is averaged over `footprint` numerically.
[[nodiscard]] double genericModel(const renderer::ToonDesc& t, double base, const Vec3& n,
                                  const Vec3& v, const Vec3& l, double footprint) {
    const double lo = t.shadingToony - 1.0;
    const double hi = 1.0 - t.shadingToony;
    const double x = dot(n, l) + t.shadingShift;
    constexpr int kSteps = 64;
    double lit = 0.0;
    for (int i = 0; i < kSteps; ++i) {
        const double at = x + (footprint * (((i + 0.5) / kSteps) - 0.5));
        lit += std::clamp((at - lo) / std::max(hi - lo, 1e-9), 0.0, 1.0) / kSteps;
    }
    const double fresnel =
        std::pow(std::clamp(1.0 - dot(n, v) + t.rimLift, 0.0, 1.0), t.rimFresnelPower);
    const double rim = t.rimColor[0] * fresnel * (1.0 + ((lit - 1.0) * t.rimLightingMix));
    return (std::lerp(static_cast<double>(t.shadeColor[0]), base, lit) + rim) / kPi;
}

struct ToonScene {
    RendererFixture f;
    renderer::MeshId sphere = f.addMesh(makeSphere(256, 512));
    renderer::MeshId box = f.addMesh(makeBox());
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, kDistance}, kFov);

    [[nodiscard]] renderer::InstanceDesc ball(const renderer::MaterialDesc& material) const {
        return {.mesh = sphere, .material = f.addMaterial(material), .current = {}, .previous = {}};
    }
    [[nodiscard]] renderer::FrameDesc frame(std::span<const renderer::InstanceDesc> instances,
                                            std::span<const renderer::LightDesc> lights,
                                            Accumulation mode) const {
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .indirectLighting = false,
                .accumulation = mode};
    }
    [[nodiscard]] renderer::FrameReadback render(const renderer::FrameDesc& frame,
                                                 std::uint32_t frames) const {
        return f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, frames);
    }
    /// Frames of a moving scene: `step(i, frame)` edits frame i. Returns the last one.
    [[nodiscard]] renderer::FrameReadback
    animate(renderer::FrameDesc frame, std::uint32_t frames,
            const std::function<void(std::uint32_t, renderer::FrameDesc&)>& step,
            const std::function<void(const renderer::FrameReadback&)>& each = {}) const {
        renderer::FrameReadback last;
        for (std::uint32_t i = 0; i < frames; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            step(i, frame);
            const bool read = each || i + 1 == frames;
            unwrap(f.renderer->renderFrame(
                       frame, {.extent = kExtent,
                               .readbacks = read ? Readback::Radiance : Readback::None}),
                   "renderFrame");
            if (read) {
                last = value(f.renderer->readback(), "readback");
            }
            if (each) {
                each(last);
            }
        }
        return last;
    }
};

struct Difference {
    double rms = 0.0;
    double p95 = 0.0;
    double worst = 0.0;
};

/// Absolute luminance differences over `scale`, on the pixels `include` accepts.
[[nodiscard]] Difference compare(const renderer::FrameReadback& a, const renderer::FrameReadback& b,
                                 double scale, const auto& include) {
    std::vector<double> errors;
    double sum = 0.0;
    for (std::uint32_t y = 0; y < a.height; ++y) {
        for (std::uint32_t x = 0; x < a.width; ++x) {
            if (include(x, y)) {
                const std::size_t i = (std::size_t{y} * a.width) + x;
                errors.push_back(std::abs(luminanceAt(a, i) - luminanceAt(b, i)) / scale);
                sum += errors.back() * errors.back();
            }
        }
    }
    REQUIRE_FALSE(errors.empty());
    std::ranges::sort(errors);
    return {.rms = std::sqrt(sum / static_cast<double>(errors.size())),
            .p95 = errors[errors.size() * 95 / 100],
            .worst = errors.back()};
}

/// Pixels of the ball away from its silhouette, where a pixel mixes in the background and the
/// facets of the mesh show.
[[nodiscard]] bool insideBall(std::uint32_t x, std::uint32_t y) {
    const auto n = sphereNormal(x, y);
    return n && dot(*n, pixelRay(x, y)) < -0.2F;
}

/// Mean and worst error of the ball's reflectance against genericModel, for a key light from `l`.
[[nodiscard]] std::pair<double, double> modelError(const renderer::FrameReadback& r,
                                                   const renderer::ToonDesc& toon, const Vec3& l) {
    double worst = 0.0;
    double sum = 0.0;
    std::size_t count = 0;
    for (std::uint32_t y = 0; y < r.height; ++y) {
        for (std::uint32_t x = 0; x < r.width; ++x) {
            const auto n = sphereNormal(x, y);
            if (!n || !insideBall(x, y)) {
                continue;
            }
            const double here = dot(*n, l);
            const auto change = [&](double dx, double dy) {
                const auto a = sphereNormal(x + dx, y + dy);
                const auto b = sphereNormal(x - dx, y - dy);
                return std::min(a ? std::abs(dot(*a, l) - here) : 2.0,
                                b ? std::abs(dot(*b, l) - here) : 2.0);
            };
            const double footprint = std::hypot(change(1, 0), change(0, 1));
            const double expected =
                genericModel(toon, 0.8, *n, pixelRay(x, y) * -1.0F, l, footprint);
            const double measured = luminanceAt(r, (std::size_t{y} * r.width) + x) / kIlluminance;
            const double error = std::abs(measured - expected) * kPi;
            worst = std::max(worst, error);
            sum += error;
            ++count;
        }
    }
    REQUIRE(count > 3000);
    return {sum / static_cast<double>(count), worst};
}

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
            const auto [mean, worst] = modelError(r, toon, l);
            MESSAGE("mean error ", mean, ", worst ", worst);
            CHECK(mean < 0.002);
            // A step crosses the band within one pixel, where the f16 normals set the position.
            CHECK(worst < (toon.shadingToony == 1.0F ? 0.08 : 0.02));
        }
    }
}

TEST_CASE("toon gate 2: the denoised key visibility matches a converged mean") {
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
    CHECK(motion.rms < 0.04);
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
    CHECK(moving.p95 < 0.17);
}

TEST_CASE("toon gate 3: the band is stable under TAAU and follows a moving light") {
    const ToonScene s;
    const renderer::ToonDesc toon{.shadeColor = {0.2F, 0.2F, 0.2F}, .shadingToony = 0.95F};
    const std::array instances{s.ball(matte(toon))};
    const double lit = 0.8 * kIlluminance / kPi;
    const double shade = 0.2 * kIlluminance / kPi;
    {
        const std::array lights{keyLight(normalize(Vec3{1.0F, 0.4F, 0.3F}), 0.004654F)};
        renderer::FrameDesc frame = s.frame(instances, lights, Accumulation::Temporal);
        frame.upscaling = renderer::Taau{.renderScale = 0.75F};
        const std::size_t pixels = std::size_t{kExtent.width} * kExtent.height;
        std::vector<bool> above(pixels);
        std::vector<std::uint32_t> toggles(pixels);
        std::vector<double> low(pixels, 1e9);
        std::vector<double> high(pixels, -1e9);
        std::uint32_t index = 0;
        (void)s.animate(
            frame, 96, [](std::uint32_t, renderer::FrameDesc&) {},
            [&](const renderer::FrameReadback& r) {
                // The histories settle for 32 frames.
                const bool settled = index++ >= 32;
                for (std::size_t i = 0; i < pixels; ++i) {
                    if (!insideBall(static_cast<std::uint32_t>(i % kExtent.width),
                                    static_cast<std::uint32_t>(i / kExtent.width))) {
                        continue;
                    }
                    // Hysteresis: a pixel that rests on the threshold does not toggle.
                    const double v = (luminanceAt(r, i) - shade) / (lit - shade);
                    const bool now = v > (above[i] ? 0.45 : 0.55);
                    if (settled) {
                        toggles[i] += now != above[i] ? 1U : 0U;
                        low[i] = std::min(low[i], v);
                        high[i] = std::max(high[i], v);
                    }
                    above[i] = now;
                }
            });
        std::vector<double> swing;
        for (std::size_t i = 0; i < pixels; ++i) {
            if (high[i] >= low[i]) {
                swing.push_back(high[i] - low[i]);
            }
        }
        const auto worst = *std::ranges::max_element(toggles);
        const double worstSwing = *std::ranges::max_element(swing);
        const auto partly = std::ranges::count_if(low, [](double v) { return v > 0.1 && v < 0.9; });
        MESSAGE("64 frames: at most ", worst, " toggles, largest swing ", worstSwing, ", ", partly,
                " pixels in the band");
        CHECK(partly > 50);
        CHECK(worst <= 2);
        CHECK(worstSwing < 0.05);
    }
    {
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
        CHECK(compare(start, still, lit - shade, insideBall).rms > 0.2); // The band moved.
        const Difference lag = compare(moved, still, lit - shade, insideBall);
        MESSAGE("moving light: rms ", lag.rms, ", p95 ", lag.p95, ", worst ", lag.worst);
        CHECK(lag.p95 < 0.01);
        CHECK(lag.rms < 0.02);
    }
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

    // A second light reaches the toon surface through ReSTIR DI, without the key light.
    lights.push_back({.type = renderer::LightType::Spot,
                      .placement = placeAt({-2.0, 1.0, 2.5}),
                      .intensity = 30.0F});
    // The rest is ReSTIR's noise in the physical image, which halves with four times the frames.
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
        CHECK(compare(s.render(frame, 16), reference, scale, insideBall).worst < 0.005);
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
