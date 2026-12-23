// SPDX-License-Identifier: Apache-2.0
// Brows and lashes that show through toon hair (docs/rendering.md §4.6, RFC 0003 §3.3), on flat
// panels that face the camera: hair in front, a small brow and the skin behind it.

#include "toon_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

constexpr double kHairZ = 1.5;
constexpr float kBrow = 0.1F;
constexpr float kAmount = 0.6F;

/// One color whatever the light's direction and the shadows.
[[nodiscard]] renderer::MaterialDesc flat(float reflectance, renderer::ToonDesc toon) {
    toon.shadeColor = {reflectance, reflectance, reflectance};
    renderer::MaterialDesc m = matte(toon);
    m.baseColorFactor = {reflectance, reflectance, reflectance, 1.0F};
    return m;
}

[[nodiscard]] renderer::ToonDesc hairToon() {
    return {.model = renderer::ToonHair{.primary = {.color = {0.0F, 0.0F, 0.0F}},
                                        .secondary = {.color = {0.0F, 0.0F, 0.0F}}}};
}

struct Panels {
    ToonScene s;
    std::vector<renderer::InstanceDesc> instances;

    /// A panel `width` x `height` whose front lies `behind` meters behind that of the hair.
    void add(double behind, float width, float height, const renderer::MaterialDesc& material) {
        constexpr float kThickness = 0.001F;
        const renderer::Placement placement =
            placeAt({0.0, 0.0, kHairZ - behind - (0.5 * kThickness)}, {width, height, kThickness});
        instances.push_back({.mesh = s.box,
                             .material = s.f.addMaterial(material),
                             .current = placement,
                             .previous = placement});
    }
    void addHair(double behind = 0.0) { add(behind, 2.0F, 2.0F, flat(0.8F, hairToon())); }
    void addBrow(double behind, float width = 0.3F) {
        add(behind, width, 0.1F, flat(kBrow, {.throughHair = kAmount}));
    }
    void addSkin(double behind) { add(behind, 2.0F, 2.0F, flat(0.5F, {})); }

    /// Reflectance at the center of the image, which looks at the middle of the brow.
    [[nodiscard]] double center(renderer::FrameReadback* image = nullptr) const {
        const std::array lights{keyLight(normalize(Vec3{0.3F, 0.4F, 0.9F}))};
        const auto r = s.render(s.frame(instances, lights, Accumulation::Mean), 32);
        if (image != nullptr) {
            *image = r;
        }
        return luminanceAt(r, (std::size_t{r.height / 2} * r.width) + (r.width / 2)) * kPi /
               kIlluminance;
    }
};

const double kCovered = std::lerp(0.8, static_cast<double>(kBrow), static_cast<double>(kAmount));

} // namespace

TEST_CASE("a brow shows through the toon hair in front of it with its own shape and color") {
    Panels p;
    p.addHair();
    p.addHair(0.01); // A second layer of hair hides nothing either.
    p.addBrow(0.03);
    p.addSkin(0.0305);
    renderer::FrameReadback r;
    CHECK(p.center(&r) == doctest::Approx(kCovered).epsilon(0.005));

    // The brow has its perspective size: f / distance pixels per meter.
    std::size_t area = 0;
    for (std::size_t i = 0; i < std::size_t{r.width} * r.height; ++i) {
        area += luminanceAt(r, i) * kPi / kIlluminance < 0.5 * (0.8 + kCovered) ? 1U : 0U;
    }
    const double scale = 0.5 * r.height / std::tan(0.5 * kFov) / (kDistance - kHairZ + 0.03);
    MESSAGE("area ", area, " of ", 0.3 * 0.1 * scale * scale, " pixels");
    CHECK(static_cast<double>(area) == doctest::Approx(0.3 * 0.1 * scale * scale).epsilon(0.05));
}

TEST_CASE("only what is marked, near and behind nothing but hair shows through hair") {
    const auto hidden = [](const auto& build) {
        Panels p;
        build(p);
        CHECK(p.center() == doctest::Approx(0.8).epsilon(0.005));
    };
    hidden([](Panels& p) { // Unmarked.
        p.addHair();
        p.add(0.03, 0.3F, 0.1F, flat(kBrow, {}));
    });
    hidden([](Panels& p) { // Skin in between.
        p.addHair();
        p.addSkin(0.02);
        p.addBrow(0.03);
    });
    hidden([](Panels& p) { // Out of reach.
        p.addHair();
        p.addBrow(0.12);
    });
    hidden([](Panels& p) { // The surface in front is no hair.
        p.add(0.0, 2.0F, 2.0F, flat(0.8F, {}));
        p.addBrow(0.03);
    });
    // Half faded out at 7/8 of the reach.
    Panels p;
    p.addHair();
    p.addBrow(0.0875);
    CHECK(p.center() == doctest::Approx(0.5 * (0.8 + kCovered)).epsilon(0.02));
}

} // namespace kagami::test
