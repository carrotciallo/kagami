// SPDX-License-Identifier: Apache-2.0
// Scenes and CPU evaluations of the toon gates (RFC 0003 §3.7): a unit ball under one key light.
#pragma once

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
#include <vector>

namespace kagami::test {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 192, .height = 128};
constexpr float kFov = 0.8F;
constexpr double kDistance = 3.0;
constexpr float kIlluminance = 10.0F;

/// A quaternion that turns local -Z, along which lights shine, to `direction` (unit).
[[nodiscard]] inline Quat shineAlong(const Vec3& direction) {
    const Vec3 from{0.0F, 0.0F, -1.0F};
    const Vec3 axis = cross(from, direction);
    if (length(axis) < 1e-6F) {
        return direction.z < 0.0F ? Quat{} : quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi);
    }
    return quatFromAxisAngle(normalize(axis),
                             std::acos(std::clamp(dot(from, direction), -1.0F, 1.0F)));
}

[[nodiscard]] inline renderer::LightDesc keyLight(const Vec3& towards, float angularRadius = 0.0F) {
    return {.type = renderer::LightType::Directional,
            .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, shineAlong(towards * -1.0F)),
            .intensity = kIlluminance,
            .angularRadius = angularRadius,
            .toonKey = true};
}

/// A diffuse material, so that the key light's physical response is Lambert's.
[[nodiscard]] inline renderer::MaterialDesc matte(std::optional<renderer::ToonDesc> toon) {
    return {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F},
            .metallic = 0.0F,
            .roughness = 1.0F,
            .specular = 0.0F,
            .toon = toon};
}

[[nodiscard]] inline double luminanceAt(const renderer::FrameReadback& r, std::size_t pixel) {
    return (0.2627 * r.radiance[pixel * 4]) + (0.6780 * r.radiance[(pixel * 4) + 1]) +
           (0.0593 * r.radiance[(pixel * 4) + 2]);
}

/// Unit direction of the camera ray through pixel (x, y), the camera looking down -Z.
[[nodiscard]] inline Vec3 pixelRay(double x, double y) {
    const double f = 1.0 / std::tan(0.5 * kFov);
    const double aspect = static_cast<double>(kExtent.width) / kExtent.height;
    const double nx = ((x + 0.5) / kExtent.width * 2.0) - 1.0;
    const double ny = ((y + 0.5) / kExtent.height * 2.0) - 1.0;
    return normalize(Vec3{static_cast<float>(nx * aspect / f), static_cast<float>(-ny / f), -1.0F});
}

/// Outward normal where the ray of pixel (x, y) meets the unit sphere at the origin, seen from
/// (0, 0, kDistance).
[[nodiscard]] inline std::optional<Vec3> sphereNormal(double x, double y) {
    const Vec3 d = pixelRay(x, y);
    const double b = kDistance * d.z;
    const double h = (b * b) - (kDistance * kDistance) + 1.0;
    if (h <= 0.0) {
        return std::nullopt;
    }
    const auto t = static_cast<float>(-b - std::sqrt(h));
    return Vec3{d.x * t, d.y * t, static_cast<float>(kDistance) + (d.z * t)};
}

/// Pixels of the ball away from its silhouette, where a pixel mixes in the background and the
/// facets of the mesh show.
[[nodiscard]] inline bool insideBall(std::uint32_t x, std::uint32_t y) {
    const auto n = sphereNormal(x, y);
    return n && dot(*n, pixelRay(x, y)) < -0.2F;
}

/// The normal at a pixel of insideBall().
[[nodiscard]] inline Vec3 ballNormal(double x, double y) {
    return sphereNormal(x, y).value_or(Vec3{0.0F, 0.0F, 1.0F});
}

/// How much `at` (unit normal -> double) changes across pixel (x, y) of the ball, as the shader
/// measures it: the smaller difference to the two neighbors per axis.
[[nodiscard]] double pixelChange(std::uint32_t x, std::uint32_t y, const auto& at) {
    const double here = at(ballNormal(x, y));
    const auto change = [&](double dx, double dy) {
        const auto a = sphereNormal(x + dx, y + dy);
        const auto b = sphereNormal(x - dx, y - dy);
        return std::min(a ? std::abs(at(*a) - here) : 2.0, b ? std::abs(at(*b) - here) : 2.0);
    };
    return std::hypot(change(1, 0), change(0, 1));
}

/// CPU evaluation of a toon model's ramp (common/toon.slang) on the ball: `x` (unit normal ->
/// double) is N.L or what the model puts in its place. Averaged over the pixel numerically.
[[nodiscard]] double litFactor(const renderer::ToonDesc& t, std::uint32_t px, std::uint32_t py,
                               const auto& x) {
    const double lo = t.shadingToony - 1.0;
    const double hi = 1.0 - t.shadingToony;
    const double center = x(ballNormal(px, py)) + t.shadingShift;
    const double footprint = pixelChange(px, py, x);
    constexpr int kSteps = 64;
    double lit = 0.0;
    for (int i = 0; i < kSteps; ++i) {
        const double at = center + (footprint * (((i + 0.5) / kSteps) - 0.5));
        lit += std::clamp((at - lo) / std::max(hi - lo, 1e-9), 0.0, 1.0) / kSteps;
    }
    return lit;
}

/// Reflectance (radiance times pi per unit of key irradiance) of the grey ball's diffuse term and
/// rim.
[[nodiscard]] inline double litReflectance(const renderer::ToonDesc& t, const Vec3& n,
                                           const Vec3& v, double lit) {
    const double fresnel =
        std::pow(std::clamp(1.0 - dot(n, v) + t.rimLift, 0.0, 1.0), t.rimFresnelPower);
    const double rim = t.rimColor[0] * fresnel * (1.0 + ((lit - 1.0) * t.rimLightingMix));
    return std::lerp(static_cast<double>(t.shadeColor[0]), 0.8, lit) + rim;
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

struct ModelError {
    double mean = 0.0;
    double worst = 0.0;
};

/// Error of the ball's reflectance against `expected` (pixel x, y, normal, view -> reflectance) on
/// the pixels `include` accepts.
[[nodiscard]] ModelError modelError(const renderer::FrameReadback& r, const auto& include,
                                    const auto& expected) {
    ModelError error;
    std::size_t count = 0;
    for (std::uint32_t y = 0; y < r.height; ++y) {
        for (std::uint32_t x = 0; x < r.width; ++x) {
            if (!include(x, y)) {
                continue;
            }
            const double measured =
                luminanceAt(r, (std::size_t{y} * r.width) + x) * kPi / kIlluminance;
            const double e =
                std::abs(measured - expected(x, y, ballNormal(x, y), pixelRay(x, y) * -1.0F));
            error.worst = std::max(error.worst, e);
            error.mean += e;
            ++count;
        }
    }
    REQUIRE(count > 3000);
    error.mean /= static_cast<double>(count);
    return error;
}

/// Behaviour of the still ball's pixels over 64 frames under TAAU at 75 %, after 32 frames to
/// settle.
struct Stability {
    std::uint32_t toggles = 0;  ///< Most crossings of the middle of [low, high] by one pixel.
    double swing = 0.0;         ///< Largest change of one pixel, in units of high - low.
    std::ptrdiff_t between = 0; ///< Pixels that stay clear of both ends.
};

[[nodiscard]] inline Stability stability(const ToonScene& s, const renderer::InstanceDesc& ball,
                                         double low, double high) {
    const std::array instances{ball};
    const std::array lights{keyLight(normalize(Vec3{1.0F, 0.4F, 0.3F}), 0.004654F)};
    renderer::FrameDesc frame = s.frame(instances, lights, Accumulation::Temporal);
    frame.upscaling = renderer::Taau{.renderScale = 0.75F};
    const std::size_t pixels = std::size_t{kExtent.width} * kExtent.height;
    std::vector<bool> above(pixels);
    std::vector<std::uint32_t> toggles(pixels);
    std::vector<double> least(pixels, 1e9);
    std::vector<double> most(pixels, -1e9);
    std::uint32_t index = 0;
    (void)s.animate(
        frame, 96, [](std::uint32_t, renderer::FrameDesc&) {},
        [&](const renderer::FrameReadback& r) {
            const bool settled = index++ >= 32;
            for (std::size_t i = 0; i < pixels; ++i) {
                if (!insideBall(static_cast<std::uint32_t>(i % kExtent.width),
                                static_cast<std::uint32_t>(i / kExtent.width))) {
                    continue;
                }
                // Hysteresis: a pixel that rests on the threshold does not toggle.
                const double v = ((luminanceAt(r, i) * kPi / kIlluminance) - low) / (high - low);
                const bool now = v > (above[i] ? 0.45 : 0.55);
                if (settled) {
                    toggles[i] += now != above[i] ? 1U : 0U;
                    least[i] = std::min(least[i], v);
                    most[i] = std::max(most[i], v);
                }
                above[i] = now;
            }
        });
    Stability out{.toggles = *std::ranges::max_element(toggles)};
    for (std::size_t i = 0; i < pixels; ++i) {
        out.swing = std::max(out.swing, most[i] - least[i]);
        out.between += least[i] > 0.1 && least[i] < 0.9 ? 1 : 0;
    }
    return out;
}

} // namespace kagami::test
