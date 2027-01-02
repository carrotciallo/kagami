// SPDX-License-Identifier: Apache-2.0
// Sunlight thrown by flat mirrors (docs/rendering.md §4.7) against its closed form: a patch lit
// over mirrors receives E * cos * R, R the reflectances of the mirrors.

#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

namespace kagami::test {
namespace {

constexpr float kIlluminance = 1000.0F;
constexpr float kAlbedo = 0.5F;
constexpr float kMetal = 0.8F;
constexpr platform::Extent kViewExtent{.width = 128, .height = 128};

/// Schlick's reflectance of the mirrors at cos 0.8.
double reflectance() {
    return kMetal + ((1.0 - kMetal) * std::pow(0.2, 5.0));
}

/// Sun along (-0.6, -0.8, 0). A mirror on the ground at the origin throws it up to x = -1.5 at y =
/// 2: onto the underside of a slab, or there onto a second mirror and down to a floor at x = -3, in
/// the shadow of that mirror.
struct MirrorScene {
    std::vector<renderer::InstanceDesc> instances;
    std::vector<renderer::MirrorDesc> mirrors;
    renderer::LightDesc sun;
    renderer::CameraDesc camera;

    MirrorScene(const RendererFixture& f, bool twoMirrors) {
        const renderer::MeshId box = f.addMesh(makeBox());
        const renderer::MaterialId gray =
            f.addMaterial({.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F},
                           .metallic = 0.0F,
                           .roughness = 1.0F,
                           .specular = 0.0F});
        const renderer::MaterialId metal =
            f.addMaterial({.baseColorFactor = {kMetal, kMetal, kMetal, 1.0F},
                           .metallic = 1.0F,
                           .roughness = 0.0F});
        const auto add = [&](renderer::MaterialId material, const renderer::Placement& p) {
            instances.push_back({.mesh = box, .material = material, .current = p, .previous = p});
        };
        add(metal, placeAt({0.0, -0.05, 0.0}, {0.6F, 0.1F, 0.6F}));
        // The top side of the box.
        mirrors.push_back({.instance = 0,
                           .center = {0.0F, 0.5F, 0.0F},
                           .halfU = {0.0F, 0.0F, 0.5F},
                           .halfV = {0.5F, 0.0F, 0.0F}});
        if (twoMirrors) {
            add(metal, placeAt({-1.5, 2.05, 0.0}, {0.8F, 0.1F, 0.8F}));
            mirrors.push_back({.instance = 1,
                               .center = {0.0F, -0.5F, 0.0F},
                               .halfU = {0.5F, 0.0F, 0.0F},
                               .halfV = {0.0F, 0.0F, 0.5F}});
            add(gray, placeAt({-3.0, -0.05, 0.0}, {2.0F, 0.1F, 2.0F}));
            camera = cameraAt({-3.0, 1.5, 0.0}, 1.0F);
            camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
        } else {
            add(gray, placeAt({-1.5, 2.05, 0.0}, {2.0F, 0.1F, 2.0F}));
            camera = cameraAt({-1.5, 0.5, 0.0}, 1.0F);
            camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi);
        }
        // From -Z to the direction of the light.
        sun = {.type = renderer::LightType::Directional,
               .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                    quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * kPi) *
                                        quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -std::asin(0.8F))),
               .intensity = kIlluminance,
               .angularRadius = 0.004654F};
    }

    [[nodiscard]] renderer::FrameDesc frame(renderer::Accumulation accumulation) const {
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = std::span(&sun, 1),
                .mirrors = mirrors,
                .accumulation = accumulation};
    }
};

/// The mean radiance of a square of `size` pixels around the center of the view.
double centerRadiance(const renderer::FrameReadback& r, std::size_t size) {
    const std::size_t from = (kViewExtent.width - size) / 2;
    double sum = 0.0;
    for (std::size_t y = from; y < from + size; ++y) {
        for (std::size_t x = from; x < from + size; ++x) {
            sum += r.radiance[((y * kViewExtent.width) + x) * 4];
        }
    }
    return sum / static_cast<double>(size * size);
}

double cornerRadiance(const renderer::FrameReadback& r) {
    return r.radiance[((std::size_t{8} * kViewExtent.width) + 64) * 4];
}

} // namespace

TEST_CASE("a flat mirror throws the sun onto a surface") {
    const RendererFixture f;
    for (const bool twoMirrors : {false, true}) {
        CAPTURE(twoMirrors);
        const MirrorScene scene(f, twoMirrors);
        const double expected = kIlluminance * 0.8 * kAlbedo / std::numbers::pi *
                                (twoMirrors ? reflectance() * reflectance() : reflectance());
        for (const renderer::Accumulation accumulation :
             {renderer::Accumulation::Converge, renderer::Accumulation::Mean,
              renderer::Accumulation::Temporal}) {
            CAPTURE(static_cast<int>(accumulation));
            renderer::FrameDesc frame = scene.frame(accumulation);
            frame.giBlock = 1;
            const auto r = f.render(
                frame, {.extent = kViewExtent, .readbacks = renderer::Readback::Radiance}, 64);
            if (accumulation == renderer::Accumulation::Temporal) {
                renderer::RendererTestAccess::requireOidn(*f.renderer);
            }
            const double lit = centerRadiance(r, 16);
            MESSAGE("lit " << lit / expected << " of the closed form, beside it "
                           << cornerRadiance(r) / expected);
            // Pretrained OIDN 3 boosts the 2-mirror patch by ~6.9% (#579); Converge/Mean keep 2%.
            const double limit =
                accumulation == renderer::Accumulation::Temporal && twoMirrors ? 0.08 : 0.02;
            CHECK(lit == doctest::Approx(expected).epsilon(limit));
            if (!twoMirrors) {
                CHECK(cornerRadiance(r) < 0.02 * expected);
            }
        }
    }
}

TEST_CASE("what stands between the sun and a mirror darkens its image") {
    const RendererFixture f;
    MirrorScene scene(f, false);
    // Where the light to the mirror passes at y = 1, 0.75 m beside the way up.
    renderer::InstanceDesc blocker = scene.instances.back();
    blocker.current = placeAt({0.75, 1.0, 0.0}, {0.8F, 0.05F, 0.8F});
    blocker.previous = blocker.current;
    scene.instances.push_back(blocker);
    const double expected = kIlluminance * 0.8 * kAlbedo / std::numbers::pi * reflectance();
    for (const renderer::Accumulation accumulation :
         {renderer::Accumulation::Converge, renderer::Accumulation::Temporal}) {
        const auto r =
            f.render(scene.frame(accumulation),
                     {.extent = kViewExtent, .readbacks = renderer::Readback::Radiance}, 64);
        CHECK(centerRadiance(r, 16) < 0.05 * expected);
    }
}

TEST_CASE("the camera sees through a hidden instance, and light does not") {
    const RendererFixture f;
    const double expected = kIlluminance * 0.8 * kAlbedo / std::numbers::pi * reflectance();
    for (const bool blocksLight : {false, true}) {
        CAPTURE(blocksLight);
        MirrorScene scene(f, false);
        // On the way from the mirror to the slab, or in front of the camera.
        const renderer::Placement at = blocksLight ? placeAt({-0.75, 1.0, 0.0}, {0.9F, 0.1F, 0.9F})
                                                   : placeAt({-1.5, 0.8, 0.0}, {0.3F, 0.1F, 0.3F});
        scene.instances.push_back({.mesh = scene.instances[1].mesh,
                                   .material = scene.instances[1].material,
                                   .current = at,
                                   .previous = at,
                                   .cameraHidden = true});
        for (const renderer::Accumulation accumulation :
             {renderer::Accumulation::Converge, renderer::Accumulation::Temporal}) {
            CAPTURE(static_cast<int>(accumulation));
            renderer::FrameDesc frame = scene.frame(accumulation);
            frame.indirectLighting = false; // It finds a way around the blocker.
            const auto r = f.render(
                frame, {.extent = kViewExtent, .readbacks = renderer::Readback::Radiance}, 64);
            const double lit = centerRadiance(r, 16) / expected;
            MESSAGE("lit " << lit);
            CHECK((blocksLight ? lit < 0.05 : lit > 0.95));
        }
    }
}

TEST_CASE("the light of a mirror leaves with it") {
    // Temporal, 8 frames after the mirror turned by 15 degrees in one: no ray from where its light
    // was meets anything that moved, and the histories kept 48 % of it.
    const RendererFixture f;
    MirrorScene scene(f, false);
    const double expected = kIlluminance * 0.8 * kAlbedo / std::numbers::pi * reflectance();
    renderer::FrameDesc frame = scene.frame(renderer::Accumulation::Temporal);
    const renderer::FrameTarget target{.extent = kViewExtent,
                                       .readbacks = renderer::Readback::Radiance};
    CHECK(centerRadiance(f.render(frame, target, 64), 16) > 0.95 * expected);
    scene.instances[0].current.rotation =
        quatFromAxisAngle({0.0F, 0.0F, 1.0F}, 15.0F * kPi / 180.0F);
    for (std::uint32_t i = 64; i < 72; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        frame.frameIndex = i;
        unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
        scene.instances[0].previous = scene.instances[0].current;
    }
    const double left = centerRadiance(value(f.renderer->readback(), "readback"), 16) / expected;
    MESSAGE("left of the light " << left);
    CHECK(left < 0.02);
}

TEST_CASE("the penumbra of a mirror's light has little noise before the history grows") {
    // A mirror that turns keeps the history of its light's edges about this short.
    const RendererFixture f;
    MirrorScene scene(f, false);
    scene.sun.angularRadius = 0.03F; // A penumbra of 12 pixels.
    const renderer::FrameTarget target{.extent = kViewExtent,
                                       .readbacks = renderer::Readback::Radiance};
    const auto reference = f.render(scene.frame(renderer::Accumulation::Converge), target, 1024);
    const auto young = f.render(scene.frame(renderer::Accumulation::Temporal), target, 3);
    const double lit = centerRadiance(reference, 16);
    double squares = 0.0;
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < reference.radiance.size(); i += 4) {
        const double expected = reference.radiance[i] / lit;
        if (expected > 0.1 && expected < 0.9) {
            const double error = (young.radiance[i] / lit) - expected;
            squares += error * error;
            sum += error;
            ++count;
        }
    }
    REQUIRE(count > 200);
    const double rms = std::sqrt(squares / static_cast<double>(count));
    const double bias = sum / static_cast<double>(count);
    MESSAGE("frame 3, in the penumbra, of the lit patch: error " << rms << ", mean " << bias
                                                                 << " over " << count);
    CHECK(rms <= 0.08);
    CHECK(std::abs(bias) <=
          0.05); // 0.040: the network makes the penumbra of a first frame narrower.
}

TEST_CASE("mirrors need a rectangle of smooth metal") {
    const RendererFixture f;
    MirrorScene scene(f, false);
    const auto renders = [&] {
        unwrap(f.device->beginFrame(), "beginFrame");
        return f.renderer
            ->renderFrame(scene.frame(renderer::Accumulation::Temporal), {.extent = kViewExtent})
            .has_value();
    };
    CHECK(renders());
    scene.mirrors[0].instance = 1; // The gray slab.
    CHECK_FALSE(renders());
    scene.mirrors[0] = {.instance = 7};
    CHECK_FALSE(renders());
    scene.mirrors[0] = {.instance = 0, .halfU = {0.5F, 0.5F, 0.0F}};
    CHECK_FALSE(renders());
}

} // namespace kagami::test
