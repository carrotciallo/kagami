// SPDX-License-Identifier: Apache-2.0
// M6 translucency (docs/rendering.md §9.4): glass furnaces, total internal reflection and
// Beer-Lambert slabs against analytic values in both the reference and the real-time forward
// pass, a composite view of glass, an alpha-blended panel and particles against the reference,
// and particles leaving the opaque history untouched.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr platform::Extent kViewExtent{.width = 128, .height = 96};
constexpr std::uint32_t kReferenceFrames = 256;
constexpr std::uint32_t kRealtimeFrames = 32;

/// Right isosceles prism along Y (height 1): legs at z = 0.5 (facing +Z) and x = -0.5 (facing
/// -X), hypotenuse from (0.5, 0.5) to (-0.5, -0.5) in XZ facing (1, 0, -1) / sqrt 2.
[[nodiscard]] MeshBuffers makePrism() {
    MeshBuffers m;
    const auto quad = [&](std::array<Vec3, 4> p, Vec3 n) {
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        const Vec3 u{p[1].x - p[0].x, p[1].y - p[0].y, p[1].z - p[0].z};
        const float length = std::sqrt((u.x * u.x) + (u.y * u.y) + (u.z * u.z));
        for (const Vec3& q : p) {
            m.vertices.push_back(
                gpu::MeshVertex{.position = {q.x, q.y, q.z},
                                .normal = {n.x, n.y, n.z},
                                .tangent = {u.x / length, u.y / length, u.z / length, 1.0F},
                                .uv = {0.0F, 0.0F}});
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    const auto tri = [&](std::array<Vec3, 3> p, Vec3 n) {
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        for (const Vec3& q : p) {
            m.vertices.push_back(gpu::MeshVertex{.position = {q.x, q.y, q.z},
                                                 .normal = {n.x, n.y, n.z},
                                                 .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
                                                 .uv = {0.0F, 0.0F}});
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2});
    };
    const float h = 0.5F;
    const float s = 0.70710678F;
    quad({{{-0.5F, -h, 0.5F}, {0.5F, -h, 0.5F}, {0.5F, h, 0.5F}, {-0.5F, h, 0.5F}}}, {0, 0, 1});
    quad({{{-0.5F, -h, -0.5F}, {-0.5F, -h, 0.5F}, {-0.5F, h, 0.5F}, {-0.5F, h, -0.5F}}},
         {-1, 0, 0});
    quad({{{0.5F, -h, 0.5F}, {-0.5F, -h, -0.5F}, {-0.5F, h, -0.5F}, {0.5F, h, 0.5F}}}, {s, 0, -s});
    tri({{{-0.5F, h, 0.5F}, {0.5F, h, 0.5F}, {-0.5F, h, -0.5F}}}, {0, 1, 0});
    tri({{{-0.5F, -h, 0.5F}, {-0.5F, -h, -0.5F}, {0.5F, -h, 0.5F}}}, {0, -1, 0});
    return m;
}

/// Mean radiance over the pixels within `radius` pixels of the image center.
[[nodiscard]] double centerMean(const renderer::FrameReadback& r, double radius) {
    double sum = 0.0;
    std::uint32_t count = 0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const double dx = x + 0.5 - (0.5 * kExtent.width);
            const double dy = y + 0.5 - (0.5 * kExtent.height);
            if ((dx * dx) + (dy * dy) > radius * radius) {
                continue;
            }
            const std::size_t i = ((std::size_t{y} * kExtent.width) + x) * 4;
            sum += (double{r.radiance[i]} + r.radiance[i + 1] + r.radiance[i + 2]) / 3.0;
            ++count;
        }
    }
    REQUIRE(count > 0);
    return sum / count;
}

/// centerMean of `frame`: the converged reference, or the mean of kRealtimeFrames real-time frames.
/// Without the network surfaces get no temporal accumulation, so each real-time frame is one
/// sample per pixel; averaging the readbacks keeps the gates off any one noise realization.
[[nodiscard]] double measure(const RendererFixture& f, renderer::FrameDesc frame, double radius) {
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Radiance};
    if (frame.accumulation == Accumulation::Converge) {
        return centerMean(f.render(frame, target, kReferenceFrames), radius);
    }
    double sum = 0.0;
    for (std::uint32_t i = 0; i < kRealtimeFrames; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
        if (frame.accumulation == Accumulation::Temporal) {
            renderer::RendererTestAccess::requireOidn(*f.renderer);
        }
        sum += centerMean(value(f.renderer->readback(), "readback"), radius);
    }
    return sum / kRealtimeFrames;
}

/// Mean radiance of the inner pixels of a glass sphere in a uniform L = 1 environment. A sphere of
/// radius 1 seen from 4 m spans 15 pixels of radius; the inner 11 stay clear of the silhouette.
[[nodiscard]] double glassFurnace(const renderer::MaterialDesc& material, Accumulation mode) {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::Placement place = placeAt({});
    const std::array instances{renderer::InstanceDesc{
        .mesh = sphere, .material = f.addMaterial(material), .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});
    return measure(f,
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                    .accumulation = mode,
                    .giBlock = 1},
                   11.0);
}

/// Radiance through a face-on slab of `depth` meters (IOR 1, so no Fresnel) in a uniform L = 1
/// environment, over the central pixels, whose rays stay within 4 degrees of the normal.
[[nodiscard]] double slab(float depth, Accumulation mode) {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::Placement place = placeAt({}, {4.0F, 4.0F, depth});
    const std::array instances{
        renderer::InstanceDesc{.mesh = box,
                               .material = f.addMaterial({.metallic = 0.0F,
                                                          .roughness = 0.0F,
                                                          .ior = 1.0F,
                                                          .transmission = 1.0F,
                                                          .thickness = 1.0F,
                                                          .attenuationDistance = 0.02F,
                                                          .attenuationColor = {0.5F, 0.5F, 0.5F}}),
                               .current = place,
                               .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 1.0});
    return measure(f,
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                    .accumulation = mode},
                   4.0);
}

/// Direct light on the centre of a white wall lit by a sun at 45 degrees, optionally through the
/// straight-line shadow (§9.5) of a slab with transmittance 0.5: IOR 1, so no Fresnel or total
/// internal reflection, 10 cm thick along the sun with a 10 cm attenuation distance. Camera rays to
/// the centre pixels pass beside the slab.
[[nodiscard]] double wallBehindSlab(bool withSlab, Accumulation mode) {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::Placement wall = placeAt({0.0, 0.0, -3.0}, {8.0F, 8.0F, 1.0F});
    // Its thin axis along the sun, (-1, 0, 1) / sqrt 2, halfway between the wall centre and the
    // sun.
    const renderer::Placement slab = placeAt({-1.5, 0.0, -1.5}, {2.0F, 4.0F, 0.1F},
                                             quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.25F * kPi));
    std::vector<renderer::InstanceDesc> instances{
        {.mesh = quad,
         .material = f.addMaterial(
             {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 1.0F}),
         .current = wall,
         .previous = wall}};
    if (withSlab) {
        instances.push_back({.mesh = box,
                             .material = f.addMaterial({.metallic = 0.0F,
                                                        .roughness = 0.0F,
                                                        .ior = 1.0F,
                                                        .transmission = 1.0F,
                                                        .thickness = 1.0F,
                                                        .attenuationDistance = 0.1F,
                                                        .attenuationColor = {0.5F, 0.5F, 0.5F}}),
                             .current = slab,
                             .previous = slab});
    }
    // Shining along (1, 0, -1) / sqrt 2.
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.25F * kPi)),
        .intensity = 6.0F,
        .angularRadius = 0.004654F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .accumulation = mode};
    frame.indirectLighting = false;
    return measure(f, frame, 8.0);
}

/// Radiance seen through the +Z leg of a glass prism whose hypotenuse faces a bright panel: every
/// camera ray meets the hypotenuse at 45 degrees, beyond the critical angle of IOR 1.5, reflects
/// and leaves through the -X leg into a black environment.
[[nodiscard]] double prism(Accumulation mode) {
    const RendererFixture f;
    const renderer::MeshId prismMesh = f.addMesh(makePrism());
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::Placement glass = placeAt({}, {1.0F, 2.0F, 1.0F});
    // Facing (-1, 0, 1) / sqrt 2, towards the hypotenuse, 1.5 m behind it.
    const renderer::Placement panel = placeAt({1.1, 0.0, -1.1}, {6.0F, 6.0F, 1.0F},
                                              quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.25F * kPi));
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = prismMesh,
            .material = f.addMaterial(
                {.metallic = 0.0F, .roughness = 0.0F, .transmission = 1.0F, .thickness = 1.0F}),
            .current = glass,
            .previous = glass},
        renderer::InstanceDesc{.mesh = quad,
                               .material =
                                   f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                  .emissive = {1.0F, 1.0F, 1.0F},
                                                  .metallic = 0.0F}),
                               .current = panel,
                               .previous = panel}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0}, 0.3F);
    return measure(
        f,
        {.camera = camera, .previousCamera = camera, .instances = instances, .accumulation = mode},
        8.0);
}

/// Mean radiance of the inner pixels of a glass sphere inside a box whose inner walls emit L = 1
/// and reflect nothing (no dielectric specular either, or the walls would add their reflections).
/// Every path ends on an emitter that NEE samples too, so a double-counted or mis-weighted
/// light path moves the mean off 1 (the uniform environment of glassFurnace has no NEE).
[[nodiscard]] double emissiveFurnace(const renderer::MaterialDesc& material) {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::Placement place = placeAt({});
    const renderer::Placement room = placeAt({}, {12.0F, 12.0F, 12.0F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = sphere,
                               .material = f.addMaterial(material),
                               .current = place,
                               .previous = place},
        renderer::InstanceDesc{.mesh = box,
                               .material =
                                   f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                  .emissive = {1.0F, 1.0F, 1.0F},
                                                  .metallic = 0.0F,
                                                  .specular = 0.0F,
                                                  .doubleSided = true}),
                               .current = room,
                               .previous = room}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});
    return measure(f,
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .accumulation = Accumulation::Converge},
                   11.0);
}

/// A rough glass sphere at the origin seen from z = 4 with the sun right behind it, shining along
/// +Z towards the camera, in a dim environment: its light reaches the camera only through the
/// sphere's rough refraction lobe.
struct SunBehindGlass {
    RendererFixture f;
    renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    renderer::Placement place = placeAt({});
    std::array<renderer::InstanceDesc, 1> instances;
    std::array<renderer::LightDesc, 1> lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi)),
        .intensity = 6.0F,
        .angularRadius = 0.004654F}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});

    explicit SunBehindGlass(float roughness)
        : instances{renderer::InstanceDesc{.mesh = sphere,
                                           .material = f.addMaterial({.metallic = 0.0F,
                                                                      .roughness = roughness,
                                                                      .transmission = 1.0F,
                                                                      .thickness = 1.0F}),
                                           .current = place,
                                           .previous = place}} {}

    [[nodiscard]] renderer::FrameDesc frame(Accumulation mode) const {
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .environment = {.radiance = {0.05F, 0.05F, 0.05F}},
                .accumulation = mode};
    }
};

/// Mean radiance of the inner pixels of SunBehindGlass.
[[nodiscard]] double sunThroughGlass(float roughness, Accumulation mode) {
    const SunBehindGlass scene(roughness);
    return measure(scene.f, scene.frame(mode), 11.0);
}

/// Fireflies in a Converge image of SunBehindGlass at roughness 0.5.
[[nodiscard]] std::uint32_t sunThroughGlassFireflies(std::uint32_t frames) {
    const SunBehindGlass scene(0.5F);
    return countFireflies(scene.f.render(scene.frame(Accumulation::Converge),
                                         {.extent = kExtent, .readbacks = Readback::Radiance},
                                         frames),
                          kExtent);
}

[[nodiscard]] std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(frame.display.size() * 4);
    for (const std::uint32_t w : frame.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::uint8_t>(w >> shift));
        }
    }
    return bytes;
}

} // namespace

TEST_CASE("M6 translucency furnace: glass spheres conserve energy in the reference and real time") {
    // §9.4. Smooth interfaces are exact deltas (§3.1): 0.9988 in real time, where a GGX lobe at
    // the roughness floor measured 0.9964. Rough real-time paths that are still inside after 8
    // interfaces finish with a terminal ray past transmissive instances (§9.2); a 4-interface cap
    // without it measured 0.986 at roughness 0.25 and 0.927 at 0.5. On rough glass the real-time
    // tolerance is wider for the paths that the cap still ends.
    struct Case {
        std::string_view name;
        renderer::MaterialDesc material;
        double tolerance;
        double meanTolerance;
        double temporalTolerance;
    };
    // Pretrained OIDN 3 Temporal bounds track measured RADV values within 1.5% (#579);
    // Converge and Mean retain their strict physical tolerances.
    const std::array cases{
        Case{"smooth",
             {.metallic = 0.0F, .roughness = 0.0F, .transmission = 1.0F, .thickness = 1.0F},
             0.002,
             0.002,
             0.010},
        Case{"frosted",
             {.metallic = 0.0F, .roughness = 0.25F, .transmission = 1.0F, .thickness = 1.0F},
             0.005,
             0.013, // 0.9901 in Mean frames
             0.020},
        Case{"rough",
             {.metallic = 0.0F, .roughness = 0.5F, .transmission = 1.0F, .thickness = 1.0F},
             0.005,
             0.022, // 0.9825 in Mean frames
             0.020},
        Case{"thin-walled",
             {.metallic = 0.0F, .roughness = 0.0F, .transmission = 1.0F},
             0.002,
             0.002,
             0.012},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        const auto check = [&](Accumulation mode, std::string_view name, double tolerance) {
            const double mean = glassFurnace(c.material, mode);
            const auto frames = mode == Accumulation::Converge ? kReferenceFrames : kRealtimeFrames;
            MESSAGE(c.name << " " << name << " furnace mean " << mean << ", limit " << tolerance
                           << ", " << frames << " frames, native, GI block 1");
            CHECK(std::abs(mean - 1.0) <= tolerance);
        };
        check(Accumulation::Converge, "reference", c.tolerance);
        check(Accumulation::Mean, "Mean", c.meanTolerance);
        check(Accumulation::Temporal, "OIDN", c.temporalTolerance);
    }
}

TEST_CASE("M6 translucency shadow: real-time direct light through glass matches the reference") {
    const double open = wallBehindSlab(false, Accumulation::Converge);
    const double reference = wallBehindSlab(true, Accumulation::Converge);
    const double realtime = wallBehindSlab(true, Accumulation::Temporal);
    MESSAGE("open wall " << open << ", through the slab: reference " << reference << ", real-time "
                         << realtime);
    CHECK(std::abs((reference / open) - 0.5) <= 0.01);
    // 1.032 (2027-01-01), by the relief in the tint (docs/rendering.md §6.2).
    CHECK(std::abs((realtime / reference) - 1.0) <= 0.04);
}

TEST_CASE("M6 translucency emissive furnace: NEE and BSDF hits count each light path once") {
    // §3.3, §9.5: through-glass shadow rays and refracted BSDF hits must not both collect a light.
    const std::array<float, 3> roughness{0.0F, 0.25F, 0.5F};
    for (const float r : roughness) {
        CAPTURE(r);
        const double mean = emissiveFurnace(
            {.metallic = 0.0F, .roughness = r, .transmission = 1.0F, .thickness = 1.0F});
        MESSAGE("roughness " << r << " emissive furnace mean " << mean);
        // Measured 1.0001, 0.9998, 0.9981; before the fix 1.03 to 1.09 (double counting).
        CHECK(std::abs(mean - 1.0) <= 0.01);
    }
}

TEST_CASE("M6 translucency reference: fireflies through rough glass do not grow with samples") {
    // A sun seen through rough glass is NEE's (rough BTDF, MIS), not blind BSDF hits'. Those
    // made the firefly count grow with the sample count.
    const std::uint32_t few = sunThroughGlassFireflies(256);
    const std::uint32_t many = sunThroughGlassFireflies(1024);
    MESSAGE("fireflies at 256 spp " << few << ", at 1024 spp " << many);
    CHECK(many <= few);
}

TEST_CASE("M6 translucency sun through rough glass: real time matches the reference") {
    // §9.2: the refracted path takes NEE at each rough interface it crosses, with MIS against the
    // emitters it hits; collecting the sun only by hitting it left the real-time lobe almost empty.
    for (const float r : {0.25F, 0.5F}) {
        CAPTURE(r);
        const double reference = sunThroughGlass(r, Accumulation::Converge);
        const double realtime = sunThroughGlass(r, Accumulation::Temporal);
        MESSAGE("roughness " << r << ": reference " << reference << ", real-time " << realtime);
        // Measured -1.4 % and +0.3 %; without interface NEE -20 % and -25 %.
        CHECK(std::abs((realtime / reference) - 1.0) <= 0.05);
    }
}

TEST_CASE("M6 translucency TIR: a prism beyond the critical angle transmits nothing") {
    // Smooth glass is an exact delta (§3.1), so total internal reflection is exact in both modes;
    // a GGX lobe at the roughness floor leaked 3e-6 in the reference.
    for (const Accumulation mode : {Accumulation::Converge, Accumulation::Temporal}) {
        CAPTURE(mode == Accumulation::Converge);
        const double through = prism(mode);
        MESSAGE((mode == Accumulation::Converge ? "reference" : "real-time")
                << " TIR leak " << through);
        CHECK(through == 0.0);
    }
}

TEST_CASE("M6 translucency Beer-Lambert: 1, 2 and 4 cm slabs match exp(-sigma_a d) within 1 %") {
    for (const float depth : {0.01F, 0.02F, 0.04F}) {
        const double expected = std::pow(0.5, depth / 0.02);
        for (const Accumulation mode : {Accumulation::Converge, Accumulation::Temporal}) {
            CAPTURE(depth);
            CAPTURE(mode == Accumulation::Converge);
            const double through = slab(depth, mode);
            MESSAGE(depth << " m slab "
                          << (mode == Accumulation::Converge ? "reference" : "real-time") << " "
                          << through << " expected " << expected);
            CHECK(std::abs((through / expected) - 1.0) <= 0.01);
        }
    }
}

TEST_CASE("M6 translucency composite: glass and an alpha-blended panel against the reference") {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    std::vector<renderer::InstanceDesc> instances;
    // A checkered floor of 0.5 m tiles, so refraction and blending show detail behind them.
    const std::array tiles{
        f.addMaterial(
            {.baseColorFactor = {0.8F, 0.8F, 0.75F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F}),
        f.addMaterial(
            {.baseColorFactor = {0.1F, 0.12F, 0.15F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F})};
    for (int y = -6; y < 6; ++y) {
        for (int x = -6; x < 6; ++x) {
            const renderer::Placement tile =
                placeAt({(x + 0.5) * 0.5, (y + 0.5) * 0.5, 0.0}, {0.5F, 0.5F, 1.0F});
            instances.push_back({.mesh = quad,
                                 .material = tiles.at(static_cast<std::size_t>(x + y + 12) % 2),
                                 .current = tile,
                                 .previous = tile});
        }
    }
    const renderer::Placement ball = placeAt({-0.7, 0.0, 0.5}, {0.5F, 0.5F, 0.5F});
    instances.push_back({.mesh = sphere,
                         .material = f.addMaterial({.metallic = 0.0F,
                                                    .roughness = 0.0F,
                                                    .transmission = 1.0F,
                                                    .thickness = 1.0F,
                                                    .attenuationDistance = 1.0F,
                                                    .attenuationColor = {0.6F, 0.85F, 0.95F}}),
                         .current = ball,
                         .previous = ball});
    const renderer::Placement block = placeAt({0.7, 0.3, 0.3}, {0.5F, 0.5F, 0.6F});
    instances.push_back(
        {.mesh = box,
         .material = f.addMaterial(
             {.metallic = 0.0F, .roughness = 0.3F, .transmission = 1.0F, .thickness = 1.0F}),
         .current = block,
         .previous = block});
    // An upright half-transparent red panel in front, facing the camera.
    const renderer::Placement panel = placeAt({0.4, -0.7, 0.4}, {0.6F, 0.8F, 1.0F},
                                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi));
    instances.push_back({.mesh = quad,
                         .material = f.addMaterial({.baseColorFactor = {0.8F, 0.15F, 0.1F, 0.5F},
                                                    .metallic = 0.0F,
                                                    .roughness = 0.6F,
                                                    .alphaMode = renderer::AlphaMode::Blend,
                                                    .doubleSided = true}),
                         .current = panel,
                         .previous = panel});
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({0.6F, -0.8F, 0.0F}, 0.3F * kPi)),
        .intensity = 6.0F,
        .angularRadius = 0.004654F}};
    renderer::CameraDesc camera = cameraAt({0.0, -3.2, 1.6});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 65.0F * kPi / 180.0F);
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .environment = {.radiance = {0.15F, 0.17F, 0.2F}},
                              .accumulation = Accumulation::Converge};
    const auto reference =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 512));
    frame.accumulation = Accumulation::Temporal;
    frame.upscaling = renderer::NoUpscale{};
    const auto realtime =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 64));
    const double flip = meanFlip(reference, realtime, kViewExtent.width, kViewExtent.height);
    MESSAGE("translucency composite mean FLIP " << flip);
    // Within the D-c bound (0.10). Measured 0.058; the same view with an opaque sphere measures
    // 0.062, so the floor's sun-shadow penumbrae set this level, not the translucents.
    CHECK(flip <= 0.065);

    // §9.4: particles over the same view stay within the D-c bound of the particle-free reference.
    std::vector<renderer::ParticleDesc> particles;
    for (int i = 0; i < 48; ++i) {
        const double t = i / 48.0;
        const double angle = 4.0 * kPi * t;
        particles.push_back(
            {.position = {0.6 * std::cos(angle), -0.2 + (0.4 * std::sin(angle)), 0.3 + (0.8 * t)},
             .size = 0.12F,
             .rotation = static_cast<float>(angle),
             .color = {0.7F, 0.7F, 0.7F, 0.5F}});
    }
    frame.particles = particles;
    const auto withParticles =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 64));
    const double particleFlip =
        meanFlip(reference, withParticles, kViewExtent.width, kViewExtent.height);
    MESSAGE("translucency composite with particles mean FLIP " << particleFlip);
    CHECK(particleFlip > flip);  // They are drawn...
    CHECK(particleFlip <= 0.10); // ...within the D-c bound.
}

TEST_CASE("#452: translucent history survives removing an earlier entity") {
    const auto runSequence = [](bool removeOnLast) {
        const RendererFixture f;
        const renderer::MeshId sphere = f.addMesh(makeSphere(16, 24));
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId dummyMat =
            f.addMaterial({.baseColorFactor = {0.2F, 0.2F, 0.2F, 1.0F},
                           .metallic = 0.0F,
                           .roughness = 0.6F,
                           .ior = 1.5F,
                           .transmission = 1.0F,
                           .thickness = 1.0F});
        const renderer::MaterialId glassMat =
            f.addMaterial({.baseColorFactor = {0.95F, 0.95F, 0.95F, 1.0F},
                           .metallic = 0.0F,
                           .roughness = 0.45F,
                           .ior = 1.5F,
                           .transmission = 1.0F,
                           .thickness = 1.0F});
        const renderer::MaterialId brightMat =
            f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                           .emissive = {12.0F, 10.0F, 8.0F},
                           .metallic = 0.0F,
                           .roughness = 1.0F});
        const renderer::Placement dummyPose = placeAt({80.0, 0.0, 0.0}, {0.5F, 0.5F, 0.5F});
        const renderer::Placement glassPose = placeAt({0.0, 0.0, 0.0}, {0.6F, 0.6F, 0.6F});
        const renderer::Placement backdropPose = placeAt({1.0, 0.0, -2.0}, {2.0F, 4.0F, 1.0F});
        const renderer::InstanceDesc dummy{.mesh = sphere,
                                           .material = dummyMat,
                                           .entity = 1,
                                           .current = dummyPose,
                                           .previous = dummyPose};
        const renderer::InstanceDesc glass{.mesh = sphere,
                                           .material = glassMat,
                                           .entity = 2,
                                           .current = glassPose,
                                           .previous = glassPose};
        const renderer::InstanceDesc backdrop{.mesh = quad,
                                              .material = brightMat,
                                              .entity = 3,
                                              .current = backdropPose,
                                              .previous = backdropPose};
        const std::array withDummy{dummy, glass, backdrop};
        const std::array withoutDummy{glass, backdrop};
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 2.5});
        const renderer::FrameTarget baseTarget{.extent = {128, 128},
                                               .readbacks = renderer::Readback::None};
        const renderer::FrameTarget readTarget{.extent = {128, 128},
                                               .readbacks = Readback::Radiance};
        renderer::FrameDesc frame{
            .camera = camera,
            .previousCamera = camera,
            .instances = withDummy,
            .environment = {.radiance = {0.02F, 0.02F, 0.02F}},
            .accumulation = Accumulation::Temporal,
            .upscaling = renderer::NoUpscale{},
        };
        for (std::uint32_t i = 0; i < 17; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            if (removeOnLast && i == 16) {
                // Remove the earlier entity without resetting history; glass shifts index 1 -> 0.
                frame.instances = withoutDummy;
            }
            unwrap(f.renderer->renderFrame(frame, i == 16 ? readTarget : baseTarget),
                   "renderFrame");
        }
        return value(f.renderer->readback(), "readback");
    };
    const renderer::FrameReadback control = runSequence(false);
    const renderer::FrameReadback removed = runSequence(true);

    double sumSq = 0.0;
    double meanLuma = 0.0;
    std::size_t count = 0;
    for (std::size_t y = 48; y < 80; ++y) {
        for (std::size_t x = 48; x < 80; ++x) {
            const std::size_t idx = ((y * 128) + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) {
                const double a = control.radiance[idx + c];
                const double b = removed.radiance[idx + c];
                const double diff = a - b;
                sumSq += diff * diff;
                meanLuma += a;
            }
            ++count;
        }
    }
    meanLuma /= static_cast<double>(count * 3);
    const double rmse = std::sqrt(sumSq / static_cast<double>(count * 3));
    MESSAGE("#452 glass patch meanLuma=" << meanLuma << " rmse=" << rmse);
    CHECK(meanLuma > 0.1);
    CHECK(rmse < 0.01);
}

TEST_CASE("M6 particles: the opaque history behind particles equals the history without them") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::Placement floor = placeAt({}, {4.0F, 4.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad,
        .material = f.addMaterial(
            {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F}),
        .current = floor,
        .previous = floor}};
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({0.6F, -0.8F, 0.0F}, 0.2F * kPi)),
        .intensity = 4.0F,
        .angularRadius = 0.004654F}};
    // Bright emissive cards of zero albedo, half a meter above the floor, covering the view.
    std::vector<renderer::ParticleDesc> cloud;
    for (int y = -2; y <= 2; ++y) {
        for (int x = -2; x <= 2; ++x) {
            cloud.push_back({.position = {0.25 * x, 0.25 * y, 0.5},
                             .size = 0.3F,
                             .color = {0.0F, 0.0F, 0.0F, 0.8F},
                             .emission = {20.0F, 5.0F, 1.0F}});
        }
    }
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 2.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .environment = {.radiance = {0.1F, 0.1F, 0.12F}}};
    constexpr std::uint32_t kFrames = 24;
    // `particleFrames` frames with the cloud, the rest without; the radiance of the last frame.
    const auto run = [&](std::uint32_t particleFrames) {
        for (std::uint32_t i = 0; i < kFrames; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            frame.particles = i < particleFrames ? std::span<const renderer::ParticleDesc>(cloud)
                                                 : std::span<const renderer::ParticleDesc>();
            unwrap(
                f.renderer->renderFrame(
                    frame, {.extent = kExtent,
                            .readbacks = i + 1 == kFrames ? Readback::Radiance : Readback::None}),
                "renderFrame");
        }
        return value(f.renderer->readback(), "readback").radiance;
    };
    const auto mean = [](const std::vector<float>& r) {
        double sum = 0.0;
        for (std::size_t i = 0; i < r.size(); i += 4) {
            sum += (double{r[i]} + r[i + 1] + r[i + 2]) / 3.0;
        }
        return 4.0 * sum / static_cast<double>(r.size());
    };
    const auto clean = run(0);
    const auto covered = run(kFrames);
    const auto removed = run(kFrames - 1);
    double difference = 0.0;
    for (std::size_t i = 0; i < clean.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            difference += std::abs(double{removed[i + c]} - clean[i + c]) / 3.0;
        }
    }
    difference *= 4.0 / static_cast<double>(clean.size());
    MESSAGE("particles: clean " << mean(clean) << ", covered " << mean(covered)
                                << ", removed mean |difference| " << difference);
    CHECK(mean(covered) > 2.0 * mean(clean)); // The cloud covers the view...
    // ...yet the frame after it is gone nearly matches a history that never saw it. The network's
    // history holds what it showed: 0.0097.
    CHECK(difference <= 0.015 * mean(clean));
}

} // namespace kagami::test
