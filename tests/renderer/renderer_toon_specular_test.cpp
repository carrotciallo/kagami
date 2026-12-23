// SPDX-License-Identifier: Apache-2.0
// The specular response of toon surfaces to the key light (docs/rendering.md §4.6): against the
// physical material, the hard edge against a CPU evaluation, and gate 3 of RFC 0003 §3.7 for a
// thin highlight.

#include "toon_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace kagami::test {
namespace {

/// Black diffuse, so that the specular term is all a surface sends back.
[[nodiscard]] renderer::MaterialDesc glossy(float metallic, float roughness) {
    const float base = metallic > 0.0F ? 0.8F : 0.0F;
    return {
        .baseColorFactor = {base, base, base, 1.0F}, .metallic = metallic, .roughness = roughness};
}

[[nodiscard]] renderer::MaterialDesc with(renderer::MaterialDesc material,
                                          const renderer::ToonDesc& toon) {
    material.toon = toon;
    return material;
}

[[nodiscard]] double peakOf(const renderer::FrameReadback& r) {
    double peak = 0.0;
    for (std::size_t i = 0; i < std::size_t{r.width} * r.height; ++i) {
        peak = std::max(peak, luminanceAt(r, i));
    }
    return peak;
}

} // namespace

TEST_CASE("toon gate 4: the specular response to the key light is that of the physical material") {
    const ToonScene s;
    renderer::MaterialDesc coated = glossy(0.0F, 0.5F);
    coated.clearcoat = 1.0F;
    coated.clearcoatRoughness = 0.3F;
    renderer::MaterialDesc brushed = glossy(1.0F, 0.3F);
    brushed.anisotropyStrength = 0.7F;
    const std::array materials{glossy(1.0F, 0.3F), glossy(1.0F, 0.7F), glossy(0.0F, 0.4F), coated,
                               brushed};
    const Vec3 l = normalize(Vec3{0.5F, 0.6F, 0.7F});
    // A bar over part of the highlight.
    const renderer::InstanceDesc bar{.mesh = s.box,
                                     .material = s.f.addMaterial(matte(std::nullopt)),
                                     .current = placeAt({0.72, 0.62, 1.4}, {0.2F, 0.05F, 0.05F}),
                                     .previous = placeAt({0.72, 0.62, 1.4}, {0.2F, 0.05F, 0.05F})};
    for (const float radius : {0.0F, 0.05F}) {
        const std::array lights{keyLight(l, radius)};
        for (std::size_t i = 0; i < materials.size(); ++i) {
            for (const bool shadowed : {false, true}) {
                const auto render = [&](const renderer::MaterialDesc& material, Accumulation mode) {
                    std::vector instances{s.ball(material)};
                    if (shadowed) {
                        instances.push_back(bar);
                    }
                    return s.render(s.frame(instances, lights, mode),
                                    mode == Accumulation::Converge ? 1024 : 64);
                };
                const auto physical = render(materials.at(i), Accumulation::Converge);
                const Difference d = compare(render(with(materials.at(i), {}), Accumulation::Mean),
                                             physical, peakOf(physical), insideBall);
                CAPTURE(radius);
                CAPTURE(i);
                CAPTURE(shadowed);
                MESSAGE("radius ", radius, ", material ", i, ", shadowed ", shadowed, ": rms ",
                        d.rms, ", worst ", d.worst);
                // The reference antialiases the edge of the shadow.
                CHECK(d.rms < (shadowed ? 0.02 : 0.005));
                CHECK((shadowed || d.worst < 0.04));
            }
        }
    }
}

TEST_CASE(
    "toon gate 1: a hard highlight matches its CPU evaluation; hair and strength 0 have none") {
    const ToonScene s;
    const Vec3 l = normalize(Vec3{0.5F, 0.6F, 0.7F});
    const std::array lights{keyLight(l)};
    const auto render = [&](const renderer::ToonDesc& toon) {
        const std::array instances{s.ball(with(glossy(1.0F, 0.5F), toon))};
        return s.render(s.frame(instances, lights, Accumulation::Mean), 4);
    };
    const auto soft = render({});
    const double peak = peakOf(soft);
    for (const float toony : {0.5F, 0.9F}) {
        const auto hard = render({.specularStrength = 0.5F, .specularToony = toony});
        ModelError error;
        std::size_t count = 0;
        for (std::uint32_t y = 0; y < soft.height; ++y) {
            for (std::uint32_t x = 0; x < soft.width; ++x) {
                if (!insideBall(x, y)) {
                    continue;
                }
                // GGX relative to its peak, for alpha = 0.5^2 widened by the pixel.
                const auto turn = [&](float Vec3::* axis) {
                    return pixelChange(x, y, [&](const Vec3& n) { return double{n.*axis}; });
                };
                const double a2 =
                    0.0625 + ((std::pow(turn(&Vec3::x), 2) + std::pow(turn(&Vec3::y), 2) +
                               std::pow(turn(&Vec3::z), 2)) /
                              kPi);
                const auto relative = [&](const Vec3& n) {
                    const Vec3 h = normalize(l + (pixelRay(x, y) * -1.0F));
                    const double nh = std::max(double{dot(n, h)}, 0.0);
                    const double d = (nh * nh * (a2 - 1.0)) + 1.0;
                    return a2 * a2 / (d * d);
                };
                const double at = relative(ballNormal(x, y));
                const double footprint = pixelChange(x, y, relative);
                double ramp = 0.0;
                for (int i = 0; i < 64; ++i) {
                    const double v = at + (footprint * (((i + 0.5) / 64) - 0.5));
                    ramp += std::clamp((v - (0.5 * toony)) / (1.0 - toony), 0.0, 1.0) / 64;
                }
                const std::size_t pixel = (std::size_t{y} * soft.width) + x;
                const double e = std::abs(luminanceAt(hard, pixel) -
                                          (0.5 * luminanceAt(soft, pixel) * ramp / at)) /
                                 peak;
                error.worst = std::max(error.worst, e);
                error.mean += e;
                ++count;
            }
        }
        error.mean /= static_cast<double>(count);
        CAPTURE(toony);
        MESSAGE("mean error ", error.mean, ", worst ", error.worst);
        CHECK(error.mean < 0.0005);
        CHECK(error.worst < 0.02);
    }
    CHECK(peakOf(render({.specularStrength = 0.0F})) == 0.0);
    const renderer::ToonHair dull{.primary = {.color = {0.0F, 0.0F, 0.0F}},
                                  .secondary = {.color = {0.0F, 0.0F, 0.0F}}};
    CHECK(peakOf(render({.model = dull})) == 0.0);
}

TEST_CASE("toon gate 3: a thin highlight on a polished metal is stable under TAAU") {
    const ToonScene s;
    for (const float toony : {0.0F, 0.9F}) {
        const renderer::InstanceDesc ball =
            s.ball(with(glossy(1.0F, 0.2F), {.specularToony = toony}));
        const std::array instances{ball};
        const std::array lights{keyLight(normalize(Vec3{1.0F, 0.4F, 0.3F}), 0.004654F)};
        const double peak = peakOf(s.render(s.frame(instances, lights, Accumulation::Mean), 32)) *
                            kPi / kIlluminance;
        const Stability still = stability(s, ball, 0.0, peak);
        CAPTURE(toony);
        MESSAGE("64 frames: at most ", still.toggles, " toggles, largest swing ", still.swing, ", ",
                still.between, " pixels between");
        CHECK(still.between > 5);
        CHECK(still.toggles <= 2);
        CHECK(still.swing < 0.1);
    }
}

TEST_CASE("toon materials reject a negative specular strength and a hardness above 1") {
    const RendererFixture f;
    const auto accepted = [&](const renderer::ToonDesc& toon) {
        return f.renderer->addMaterial(matte(toon)).has_value();
    };
    CHECK(accepted({.specularStrength = 2.0F, .specularToony = 1.0F}));
    CHECK_FALSE(accepted({.specularStrength = -1.0F}));
    CHECK_FALSE(accepted({.specularToony = 1.5F}));
    CHECK(accepted({.outline = {.width = 4.0F}, .depthRim = {.width = 16.0F}}));
    CHECK_FALSE(accepted({.outline = {.width = 4.5F}}));
    CHECK_FALSE(accepted({.depthRim = {.width = -1.0F}}));
    CHECK_FALSE(accepted({.throughHair = 1.5F}));
}

} // namespace kagami::test
