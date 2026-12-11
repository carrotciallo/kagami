// SPDX-License-Identifier: Apache-2.0
// M6 translucency (docs/rendering.md §9.4): glass furnaces, total internal reflection and
// Beer-Lambert slabs against analytic values in both the reference and the real-time forward
// pass, a composite view of glass, an alpha-blended panel and particles against the reference,
// and particles leaving the opaque history untouched.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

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

/// Axis-aligned unit cube centered at the origin with outward counter-clockwise faces.
[[nodiscard]] MeshBuffers makeBox() {
    MeshBuffers m;
    // Each face: normal, then the in-plane axes u and v with u x v = normal.
    const std::array<std::array<Vec3, 3>, 6> faces{{
        {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}},
        {{{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}},
        {{{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}},
        {{{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}},
        {{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}}},
        {{{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}},
    }};
    for (const auto& [n, u, v] : faces) {
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        const std::array<std::array<float, 2>, 4> corners{
            {{-0.5F, -0.5F}, {0.5F, -0.5F}, {0.5F, 0.5F}, {-0.5F, 0.5F}}};
        for (const auto& c : corners) {
            const Vec3 p{(0.5F * n.x) + (c[0] * u.x) + (c[1] * v.x),
                         (0.5F * n.y) + (c[0] * u.y) + (c[1] * v.y),
                         (0.5F * n.z) + (c[0] * u.z) + (c[1] * v.z)};
            m.vertices.push_back(gpu::MeshVertex{.position = {p.x, p.y, p.z},
                                                 .normal = {n.x, n.y, n.z},
                                                 .tangent = {u.x, u.y, u.z, 1.0F},
                                                 .uv = {c[0] + 0.5F, 0.5F - c[1]}});
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}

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
/// Without TAAU translucent surfaces get no temporal accumulation, so each real-time frame is one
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
                    .accumulation = mode},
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

/// Pixels of a Converge image of SunBehindGlass at roughness 0.5 whose luminance exceeds 4x the
/// median of their 5x5 neighborhood plus 0.05 nits: fireflies.
[[nodiscard]] std::uint32_t sunThroughGlassFireflies(std::uint32_t frames) {
    const SunBehindGlass scene(0.5F);
    const renderer::FrameReadback r =
        scene.f.render(scene.frame(Accumulation::Converge),
                       {.extent = kExtent, .readbacks = Readback::Radiance}, frames);
    const auto width = static_cast<std::int64_t>(kExtent.width);
    const auto height = static_cast<std::int64_t>(kExtent.height);
    const auto luminanceAt = [&](std::int64_t x, std::int64_t y) {
        const auto i =
            static_cast<std::size_t>(((std::clamp<std::int64_t>(y, 0, height - 1) * width) +
                                      std::clamp<std::int64_t>(x, 0, width - 1)) *
                                     4);
        return (0.2627 * r.radiance[i]) + (0.678 * r.radiance[i + 1]) +
               (0.0593 * r.radiance[i + 2]);
    };
    std::uint32_t fireflies = 0;
    for (std::int64_t y = 0; y < height; ++y) {
        for (std::int64_t x = 0; x < width; ++x) {
            std::array<double, 25> window{};
            for (std::size_t k = 0; k < window.size(); ++k) {
                window.at(k) = luminanceAt(x + static_cast<std::int64_t>(k % 5) - 2,
                                           y + static_cast<std::int64_t>(k / 5) - 2);
            }
            std::ranges::sort(window);
            if (luminanceAt(x, y) > (4.0 * window[12]) + 0.05) {
                ++fireflies;
            }
        }
    }
    return fireflies;
}

struct DenoisedGlass {
    double ratio; ///< Mean real-time over mean reference radiance on the sphere.
    double noise; ///< Mean per-pixel temporal standard deviation over the reference mean.
};

/// A rough glass sphere on a grey floor under a sun behind it, real time under TAAU (scale 1)
/// against Converge, over the pixels the sphere covers: the mean of the last kTail of 64 frames,
/// and the spread of those frames.
[[nodiscard]] DenoisedGlass roughGlassUnderTaau() {
    constexpr platform::Extent kExtentGlass{.width = 160, .height = 120};
    constexpr std::uint32_t kFrames = 64;
    constexpr std::uint32_t kTail = 16;
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::Placement floor = placeAt({0.0, -0.5, -3.0}, {20.0F, 20.0F, 1.0F},
                                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const renderer::Placement ball = placeAt({0.0, 0.0, -3.0}, {0.5F, 0.5F, 0.5F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad,
            .material = f.addMaterial(
                {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F}),
            .current = floor,
            .previous = floor},
        renderer::InstanceDesc{.mesh = sphere,
                               .material =
                                   f.addMaterial({.metallic = 0.0F,
                                                  .roughness = 0.5F,
                                                  .transmission = 1.0F,
                                                  .thickness = 1.0F,
                                                  .attenuationDistance = 1.0F,
                                                  .attenuationColor = {0.6F, 0.85F, 0.95F}}),
                               .current = ball,
                               .previous = ball}};
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.9F)),
        .intensity = 6.0F,
        .angularRadius = 0.004654F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.3, 0.0}, 0.6F);
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .environment = {.radiance = {0.15F, 0.17F, 0.2F}},
                              .accumulation = Accumulation::Converge};
    const renderer::FrameReadback reference = f.render(
        frame, {.extent = kExtentGlass, .readbacks = Readback::Radiance | Readback::Visibility},
        1024);
    const std::size_t pixels = std::size_t{kExtentGlass.width} * kExtentGlass.height;
    const auto luminance = [](const std::vector<float>& r, std::size_t i) {
        return (0.2627 * r[4 * i]) + (0.678 * r[(4 * i) + 1]) + (0.0593 * r[(4 * i) + 2]);
    };
    frame.accumulation = Accumulation::Temporal;
    frame.upscaling = renderer::Taau{.renderScale = 1.0F};
    std::vector<double> sum(pixels, 0.0);
    std::vector<double> sum2(pixels, 0.0);
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        const bool tail = i >= kFrames - kTail;
        unwrap(f.renderer->renderFrame(frame,
                                       {.extent = kExtentGlass,
                                        .readbacks = tail ? Readback::Radiance : Readback::None}),
               "renderFrame");
        if (!tail) {
            continue;
        }
        const renderer::FrameReadback r = value(f.renderer->readback(), "readback");
        for (std::size_t p = 0; p < pixels; ++p) {
            const double l = luminance(r.radiance, p);
            sum[p] += l;
            sum2[p] += l * l;
        }
    }
    double referenceSum = 0.0;
    double realtimeSum = 0.0;
    double deviation = 0.0;
    std::size_t count = 0;
    for (std::size_t p = 0; p < pixels; ++p) {
        if (reference.visibility[2 * p] != 1) {
            continue;
        }
        const double mean = sum[p] / kTail;
        referenceSum += luminance(reference.radiance, p);
        realtimeSum += mean;
        deviation += std::sqrt(std::max(0.0, (sum2[p] / kTail) - (mean * mean)));
        ++count;
    }
    REQUIRE(count > 0);
    return {.ratio = realtimeSum / referenceSum, .noise = deviation / referenceSum};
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
    // without it measured 0.986 at roughness 0.25 and 0.927 at 0.5.
    struct Case {
        std::string_view name;
        renderer::MaterialDesc material;
        double tolerance;
    };
    const std::array cases{
        Case{"smooth",
             {.metallic = 0.0F, .roughness = 0.0F, .transmission = 1.0F, .thickness = 1.0F},
             0.002},
        Case{"frosted",
             {.metallic = 0.0F, .roughness = 0.25F, .transmission = 1.0F, .thickness = 1.0F},
             0.005},
        Case{"rough",
             {.metallic = 0.0F, .roughness = 0.5F, .transmission = 1.0F, .thickness = 1.0F},
             0.005},
        Case{"thin-walled", {.metallic = 0.0F, .roughness = 0.0F, .transmission = 1.0F}, 0.002},
    };
    for (const Case& c : cases) {
        for (const Accumulation mode : {Accumulation::Converge, Accumulation::Temporal}) {
            CAPTURE(c.name);
            CAPTURE(mode == Accumulation::Converge);
            const double mean = glassFurnace(c.material, mode);
            MESSAGE(c.name << (mode == Accumulation::Converge ? " reference" : " real-time")
                           << " furnace mean " << mean);
            CHECK(std::abs(mean - 1.0) <= c.tolerance);
        }
    }
}

TEST_CASE("M6 translucency shadow: real-time direct light through glass matches the reference") {
    // ReSTIR DI once weighted the canonical sample's spatial MIS by the transmittance while the
    // reservoirs it pairs with hold samples behind glass unscaled: the weights summed above 1 and
    // temporal reuse compounded it, so glass shadows grew brighter than the open wall.
    const double open = wallBehindSlab(false, Accumulation::Converge);
    const double reference = wallBehindSlab(true, Accumulation::Converge);
    const double realtime = wallBehindSlab(true, Accumulation::Temporal);
    MESSAGE("open wall " << open << ", through the slab: reference " << reference << ", real-time "
                         << realtime);
    CHECK(std::abs((reference / open) - 0.5) <= 0.01);
    CHECK(std::abs((realtime / reference) - 1.0) <= 0.03);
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

TEST_CASE("M6 translucency denoiser: rough glass under TAAU matches the reference, steadily") {
    // §9.2: the refracting layer is filtered before TAAU. TAAU alone gave it about 5 effective
    // samples and darkened the noisy input through its 1 / (1 + Y) weight.
    const DenoisedGlass g = roughGlassUnderTaau();
    MESSAGE("rough glass under TAAU: mean ratio " << g.ratio << ", temporal noise " << g.noise);
    CHECK(std::abs(g.ratio - 1.0) <= 0.06);
    CHECK(g.noise <= 0.02);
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
    // Translucent surfaces accumulate only in TAAU (docs/rendering.md §9.2), here at scale 1.
    frame.accumulation = Accumulation::Temporal;
    frame.upscaling = renderer::Taau{};
    const auto realtime =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 64));
    const double flip = meanFlip(reference, realtime, kViewExtent.width, kViewExtent.height);
    MESSAGE("translucency composite mean FLIP " << flip);
    // Within the D-c bound (0.10). Measured 0.058; the same view with an opaque sphere measures
    // 0.062, so the floor's denoised sun-shadow penumbrae set this level, not the translucents.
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
    // ...yet the frame after it is gone matches a history that never saw it, up to the run-to-run
    // noise of the radiance cache's atomic training.
    CHECK(difference <= 1e-3 * mean(clean));
}

} // namespace kagami::test
