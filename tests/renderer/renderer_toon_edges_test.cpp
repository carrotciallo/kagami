// SPDX-License-Identifier: Apache-2.0
// Outlines and the depth rim of toon surfaces (docs/rendering.md §4.6): gate 7 of RFC 0003 §3.7 on
// a ball of one flat color. What a line takes from the image or adds to it, in units of that color,
// is its area in pixels.

#include "toon_fixtures.hpp"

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
namespace {

/// Widths are in pixels of 1080 lines: 2 is one pixel here.
constexpr std::uint32_t kLines = 540;
const double kFocal = 0.5 * kLines / std::tan(0.5 * kFov);
/// Of the unit ball's image.
const double kRadius = kFocal / std::sqrt((kDistance * kDistance) - 1.0);

/// Light of the rim over that of the surface. The network makes a much brighter line narrower.
constexpr double kRimShare = 0.25;

/// 0.8 under the key light whatever the normal and the shadows, with lines.
[[nodiscard]] renderer::MaterialDesc flat(float outline, float rim) {
    return matte(renderer::ToonDesc{.shadeColor = {0.8F, 0.8F, 0.8F},
                                    .outline = {.width = outline},
                                    .depthRim = {.width = rim, .color = {0.2F, 0.2F, 0.2F}}});
}

/// Renders `frames` frames with the ball at `ballX(frame)`; `behind` are the other instances.
[[nodiscard]] std::vector<double> image(
    const ToonScene& s, const renderer::MaterialDesc& material, const renderer::LightDesc& light,
    std::optional<float> scale, std::span<const renderer::InstanceDesc> others = {},
    const std::function<double(std::uint32_t)>& ballX = [](std::uint32_t) { return 0.0; }) {
    std::vector instances{s.ball(material)};
    instances.insert(instances.end(), others.begin(), others.end());
    const std::array lights{light};
    renderer::FrameDesc frame = s.frame(instances, lights, Accumulation::Temporal);
    if (scale) {
        frame.upscaling = renderer::Upscale{.renderScale = *scale};
    }
    constexpr std::uint32_t kFrames = 48;
    renderer::FrameReadback r;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        unwrap(s.f.device->beginFrame(), "beginFrame");
        instances[0].previous = placeAt({ballX(i == 0 ? 0 : i - 1), 0.0, 0.0});
        instances[0].current = placeAt({ballX(i), 0.0, 0.0});
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        const bool last = i + 1 == kFrames;
        unwrap(s.f.renderer->renderFrame(frame,
                                         {.extent = {.width = kLines, .height = kLines},
                                          .readbacks = last ? Readback::Radiance : Readback::None}),
               "renderFrame");
    }
    r = value(s.f.renderer->readback(), "readback");
    std::vector<double> out(std::size_t{kLines} * kLines);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = luminanceAt(r, i) * kPi / (0.8 * kIlluminance);
    }
    return out;
}

/// Sum of a - b over the pixels that `include` (x, y from the center, y up) accepts.
[[nodiscard]] double area(const std::vector<double>& a, const std::vector<double>& b,
                          const auto& include) {
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double x = static_cast<double>(i % kLines) + 0.5 - (0.5 * kLines);
        const double y = (0.5 * kLines) - std::floor(static_cast<double>(i) / kLines) - 0.5;
        if (include(x, y)) {
            sum += a[i] - b[i];
        }
    }
    return sum;
}

constexpr auto kEverywhere = [](double /*x*/, double /*y*/) { return true; };
constexpr std::array<std::optional<float>, 5> kScales{std::nullopt, 0.5F, 0.67F, 0.75F, 1.0F};

} // namespace

TEST_CASE("toon gate 7: outlines keep their width at every render scale and in motion") {
    const ToonScene s;
    const renderer::LightDesc light = keyLight(normalize(Vec3{0.3F, 0.4F, 0.9F}));
    for (const std::optional<float> scale : kScales) {
        const auto plain = image(s, flat(0.0F, 0.0F), light, scale);
        for (const float width : {1.0F, 2.0F, 4.0F}) {
            const double pixels = 0.5 * width;
            const double measured =
                area(plain, image(s, flat(width, 0.0F), light, scale), kEverywhere) /
                (2.0 * kPi * (kRadius - (0.5 * pixels)));
            MESSAGE("scale ", scale.value_or(0.0F), ": ", measured, " of ", pixels, " pixels");
            // Below the native extent a line of a pixel keeps 0.68 to 0.81 of it: the network's
            // light, which falls over the edge of the ball, is narrower there.
            const double tolerance = scale.value_or(1.0F) < 1.0F ? 0.4 : 0.2;
            CHECK(std::abs(measured - pixels) < tolerance * std::max(pixels, 1.0));
        }
    }

    // The ball crosses the view at two pixels per frame.
    const double step = 2.0 * (kDistance - (1.0 / kDistance)) / kFocal;
    const auto moving = [&](std::uint32_t i) { return step * (static_cast<double>(i) - 47.0); };
    const auto plain = image(s, flat(0.0F, 0.0F), light, 0.75F, {}, moving);
    const auto lined = image(s, flat(4.0F, 0.0F), light, 0.75F, {}, moving);
    const double measured = area(plain, lined, kEverywhere) / (2.0 * kPi * (kRadius - 1.0));
    const double trail =
        area(plain, lined, [](double x, double y) { return std::hypot(x, y) < kRadius - 6.0; });
    MESSAGE("moving: ", measured, " of 2 pixels, trail ", trail);
    CHECK(std::abs(measured - 2.0) < 0.3);
    CHECK(std::abs(trail) < 0.02 * 2.0 * 2.0 * kPi * kRadius);
}

TEST_CASE("toon gate 7: outlines are stable") {
    const ToonScene s;
    const Stability still = stability(s, s.ball(flat(4.0F, 0.0F)), 0.0, 0.8);
    MESSAGE("64 frames: at most ", still.toggles, " toggles, largest swing ", still.swing);
    CHECK(still.toggles <= 2);
    CHECK(still.swing < 0.1);
}

TEST_CASE("toon gate 7: what lies in front of a toon surface covers its outline and gets none") {
    const ToonScene s;
    const renderer::LightDesc light = keyLight({0.0F, 0.0F, 1.0F});
    const auto cover = [&](const renderer::MaterialDesc& material) {
        // Over the right half of the ball.
        const renderer::Placement placement = placeAt({1.0, 0.0, 1.5}, {2.0F, 4.0F, 0.01F});
        return std::array{renderer::InstanceDesc{.mesh = s.box,
                                                 .material = s.f.addMaterial(material),
                                                 .current = placement,
                                                 .previous = placement}};
    };
    renderer::MaterialDesc veil = matte(std::nullopt);
    veil.alphaMode = renderer::AlphaMode::Blend;
    const double half = kPi * (kRadius - 1.0) * 2.0;
    const auto right = [](double x, double /*y*/) { return x > 4.0; };
    const auto left = [](double x, double /*y*/) { return x < -4.0; };
    const auto edge = [](double x, double y) { return std::abs(x) < 40.0 && std::abs(y) < 150.0; };
    const auto checkCover = [&](bool opaque, float opacity) {
        veil.baseColorFactor[3] = opacity;
        const auto others = cover(opaque ? matte(std::nullopt) : veil);
        const auto plain = image(s, flat(0.0F, 0.0F), light, 1.0F, others);
        const auto lined = image(s, flat(4.0F, 0.0F), light, 1.0F, others);
        const double covered = area(plain, lined, right) / half;
        const double freeLine = area(plain, lined, left) / half;
        CAPTURE(opaque);
        CAPTURE(opacity);
        REQUIRE(freeLine > 0.8);
        MESSAGE("opacity ", opacity, ", covered ", covered, ", free ", freeLine, ", ratio ",
                covered / freeLine, ", edge ", area(plain, lined, edge));
        CHECK(std::abs((covered / freeLine) - (1.0 - opacity)) < 0.1);
        if (opacity == 0.5F) {
            CHECK(covered > 0.4);
            CHECK(covered < 0.6);
        }
        if (opacity == 1.0F) {
            CHECK(std::abs(covered) < 0.1);
        }
        CHECK(std::abs(area(plain, lined, edge)) < 5.0);
    };
    checkCover(true, 1.0F);
    for (const float opacity : {0.0F, 0.5F, 1.0F}) {
        checkCover(false, opacity);
    }
}

TEST_CASE("toon gate 7: the depth rim follows the light and needs a gap behind the edge") {
    const ToonScene s;
    const renderer::LightDesc light = keyLight({1.0F, 0.0F, 0.0F});
    const auto shadowSide = [](double x, double /*y*/) { return x < -0.2 * kRadius; };
    for (const std::optional<float> scale : kScales) {
        const auto plain = image(s, flat(0.0F, 0.0F), light, scale);
        const auto rimmed = image(s, flat(0.0F, 8.0F), light, scale);
        // The disk moved by 4 pixels towards the light uncovers that much of each row.
        const double measured = area(rimmed, plain, kEverywhere) / (kRimShare * 2.0 * kRadius);
        MESSAGE("scale ", scale.value_or(0.0F), ": ", measured, " of 4 pixels");
        // The network narrows everything bright in front of black, more so at lower scales: 2.7 at
        // 0.5, 3.8 at the native extent.
        CHECK(std::abs(measured - 4.0) < 1.5);
        CHECK(std::abs(area(rimmed, plain, shadowSide)) < 0.005 * 4.0 * 2.0 * kRadius);
    }
    // A panel in front of the ball, and the same with a wall 5 cm behind it.
    const auto panels = [&](float rim, bool wall) {
        const auto at = [&](double z, float size, const renderer::MaterialDesc& material) {
            const renderer::Placement placement = placeAt({0.0, 0.0, z}, {size, size, 0.01F});
            return renderer::InstanceDesc{.mesh = s.box,
                                          .material = s.f.addMaterial(material),
                                          .current = placement,
                                          .previous = placement};
        };
        std::vector others{at(1.5, 1.0F, flat(0.0F, rim))};
        if (wall) {
            others.push_back(at(1.45, 4.0F, matte(std::nullopt)));
        }
        return image(s, flat(0.0F, 0.0F), light, 1.0F, others);
    };
    const double height = kFocal / 1.495;
    for (const bool wall : {false, true}) {
        const double measured =
            area(panels(8.0F, wall), panels(0.0F, wall), kEverywhere) / (kRimShare * height);
        MESSAGE("panel, wall ", wall, ": ", measured, " of 4 pixels");
        CHECK(std::abs(measured - (wall ? 0.0 : 3.6)) < 0.4); // 3.4
    }
}

} // namespace kagami::test
