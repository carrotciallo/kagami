// SPDX-License-Identifier: Apache-2.0
// M6 geometry features (docs/rendering.md §8): alpha cutout in the VisBuffer, in ray queries
// (pick and the real-time path's shadow rays) and against the reference; double-sided
// materials drawn without back-face culling. The §8.2 gate: a foliage card and a chain-link
// fence, in raster and in their shadows, at FLIP <= 0.05 against the reference. 7b B1: GPU
// instance culling (docs/geometry.md §4.1) leaves the VisBuffer unchanged.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

[[nodiscard]] std::uint32_t instanceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                       std::uint32_t y) {
    return r.visibility[((std::size_t{y} * r.width) + x) * 2];
}

[[nodiscard]] float luminanceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
    return (r.radiance[i] + r.radiance[i + 1] + r.radiance[i + 2]) / 3.0F;
}

/// An sRGB RGBA8 image of `size` x `size` texels whose alpha is `coverage(u, v)` at each texel
/// center, with a constant `color`.
[[nodiscard]] renderer::ImageId uploadAlpha(const RendererFixture& f, std::uint32_t size,
                                            std::array<std::uint8_t, 3> color,
                                            const auto& coverage) {
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const double u = (x + 0.5) / size;
            const double v = (y + 0.5) / size;
            const auto alpha = static_cast<std::uint8_t>(coverage(u, v) ? 255 : 0);
            for (const std::uint8_t c : {color[0], color[1], color[2], alpha}) {
                rgba.push_back(std::byte{c});
            }
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(f.renderer->addImage({.width = size,
                                       .height = size,
                                       .format = rhi::Format::Rgba8Srgb,
                                       .mips = mips,
                                       .name = "alpha"}),
                 "addImage");
}

/// 2 x 2 checker of opaque and cut-out cells: opaque where u < 0.5 == v < 0.5.
[[nodiscard]] renderer::ImageId uploadChecker(const RendererFixture& f) {
    return uploadAlpha(f, 16, {200, 200, 200},
                       [](double u, double v) { return (u < 0.5) == (v < 0.5); });
}

[[nodiscard]] renderer::MaterialDesc cutout(renderer::ImageId image, bool doubleSided = false) {
    return {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F},
            .metallic = 0.0F,
            .roughness = 0.8F,
            .baseColor = image,
            .alphaMode = renderer::AlphaMode::Mask,
            .alphaCutoff = 0.5F,
            .doubleSided = doubleSided};
}

} // namespace

TEST_CASE("B1: instance_cull keeps instances that reach into the frustum, and only those draw") {
    // Camera at z = 3 with a 1 rad vertical field of view: the frustum's half width at z = 0 is
    // 3 tan(0.5) = 1.64 m. Opaque and alpha-blended instances in view, one sphere whose center
    // lies outside the right plane but whose radius reaches in, a non-uniformly scaled strip
    // wider than the view, then instances outside (right, behind the camera, above, and an
    // alpha-blended one on the left). The off-frustum ones come last, so the in-view ones keep
    // their indices, and the VisBuffer must match the frame without them bit for bit.
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(16, 32));
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId blend = f.addMaterial({.baseColorFactor = {0.2F, 0.4F, 0.8F, 0.5F},
                                                      .metallic = 0.0F,
                                                      .roughness = 0.5F,
                                                      .alphaMode = renderer::AlphaMode::Blend});
    const auto instance = [](renderer::MeshId mesh, renderer::MaterialId material,
                             renderer::Placement at) {
        return renderer::InstanceDesc{
            .mesh = mesh, .material = material, .current = at, .previous = at};
    };
    const std::array instances{
        instance(sphere, grey, placeAt({0.0, 0.0, 0.0}, {0.5F, 0.5F, 0.5F})),
        instance(sphere, grey, placeAt({1.9, 0.0, 0.0}, {0.5F, 0.5F, 0.5F})),
        instance(quad, grey, placeAt({0.0, -1.2, 0.0}, {6.0F, 0.4F, 1.0F})),
        instance(quad, blend, placeAt({-0.9, 0.9, 0.5}, {0.5F, 0.5F, 1.0F})),
        instance(sphere, grey, placeAt({5.0, 0.0, 0.0}, {0.5F, 0.5F, 0.5F})),
        instance(sphere, grey, placeAt({0.0, 0.0, 6.0}, {0.5F, 0.5F, 0.5F})),
        instance(sphere, grey, placeAt({0.0, 4.0, 0.0}, {0.5F, 0.5F, 0.5F})),
        instance(sphere, blend, placeAt({-6.0, 0.0, 0.0}, {0.5F, 0.5F, 0.5F})),
    };
    constexpr std::size_t kInView = 4;
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .environment = {.radiance = {1.0F, 1.0F, 1.0F}}};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Visibility};
    const auto all = f.render(frame, target);
    CHECK(instanceAt(all, 32, 32) == 0);
    CHECK(instanceAt(all, 62, 32) == 1); // sphere 1 spans x 1.4 .. 1.64 m: pixels 59 .. 63
    CHECK(instanceAt(all, 1, 55) == 2);  // the strip at y = -1.2 m: pixel row 55
    CHECK(instanceAt(all, 62, 55) == 2);

    frame.instances = std::span(instances).first(kInView);
    const auto inView = f.render(frame, target);
    CHECK(all.visibility == inView.visibility);
}

TEST_CASE("B1: a bucket past the mesh-task group limit splits into draws (#216)") {
    // kMaxMeshTaskGroupsX + 1 visible one-meshlet quads in the opaque bucket: one indirect draw
    // would exceed VK_EXT_mesh_shader's guaranteed X group count. RADV drops such a draw and
    // GPU-AV reports nothing, so only the image catches it. The first quad sits apart on the
    // left; the rest stack at the center, the last one nearest, so the last chunk's slot and
    // task base decide the center pixel.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    constexpr std::uint32_t kCount = rhi::kMaxMeshTaskGroupsX + 1;
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        const renderer::Placement at = i == 0 ? placeAt({-1.0, 0.0, 0.0}, {0.3F, 0.3F, 1.0F})
                                              : placeAt({0.0, 0.0, i * 1e-5}, {0.5F, 0.5F, 1.0F});
        instances.push_back(
            renderer::InstanceDesc{.mesh = quad, .material = grey, .current = at, .previous = at});
    }
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{
        .camera = camera, .previousCamera = camera, .instances = instances};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Visibility});
    CHECK(instanceAt(r, 12, 32) == 0); // the left quad spans x -1.15 .. -0.85 m: pixels 10 .. 15
    CHECK(instanceAt(r, 32, 32) == kCount - 1);
}

TEST_CASE("B2: occlusion culling skips hidden meshlets and leaves the VisBuffer unchanged") {
    // docs/geometry.md §4.2, gate G-cull. A 6 m wall at z = 0 hides a 4 x 4 grid of spheres at
    // z = -1; one sphere stands in front of it and one beyond its right edge. Each camera renders
    // with occlusion on and off: the VisBuffer and depth match bit for bit, on the first frame
    // (visibility words from the previous camera or none) and once phase 1 has last frame's
    // words. The second camera, off to the right, sees past the wall's edge.
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(16, 32));
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const auto instance = [](renderer::MeshId mesh, renderer::MaterialId material,
                             renderer::Placement at) {
        return renderer::InstanceDesc{
            .mesh = mesh, .material = material, .current = at, .previous = at};
    };
    std::vector<renderer::InstanceDesc> instances{
        instance(quad, grey, placeAt({0.0, 0.0, 0.0}, {6.0F, 6.0F, 1.0F})),
        instance(sphere, grey, placeAt({0.0, 0.0, 1.0}, {0.3F, 0.3F, 0.3F})),
        instance(sphere, grey, placeAt({3.4, 0.0, -1.0}, {0.3F, 0.3F, 0.3F})),
    };
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            instances.push_back(
                instance(sphere, grey,
                         placeAt({-1.2 + (0.8 * x), -1.2 + (0.8 * y), -1.0}, {0.3F, 0.3F, 0.3F})));
        }
    }
    const renderer::FrameTarget target{.extent = kExtent,
                                       .readbacks = Readback::Visibility | Readback::Depth};
    constexpr std::uint32_t kFrames = rhi::kFramesInFlight + 2;
    for (const renderer::CameraDesc& camera :
         {cameraAt({0.0, 0.0, 3.0}), cameraAt({2.5, 0.5, 2.0})}) {
        CAPTURE(camera.position.x);
        renderer::FrameDesc frame{.camera = camera,
                                  .previousCamera = camera,
                                  .instances = instances,
                                  .environment = {.radiance = {1.0F, 1.0F, 1.0F}},
                                  .occlusionCulling = false};
        const auto off = f.render(frame, target, kFrames);
        // Published kFramesInFlight frames late: the second frame's count.
        const std::uint32_t drawnOff = f.renderer->stats().drawnMeshlets;
        frame.occlusionCulling = true;
        const auto first = f.render(frame, target);
        CHECK(first.visibility == off.visibility);
        CHECK(first.depth == off.depth);
        const auto settled = f.render(frame, target, kFrames);
        CHECK(settled.visibility == off.visibility);
        CHECK(settled.depth == off.depth);
        const std::uint32_t drawnOn = f.renderer->stats().drawnMeshlets;
        CHECK(drawnOn > 0);
        CHECK(drawnOn < drawnOff);
    }
    // The second camera sees the sphere beyond the edge.
    CHECK(instanceAt(f.render({.camera = cameraAt({2.5, 0.5, 2.0}),
                               .previousCamera = cameraAt({2.5, 0.5, 2.0}),
                               .instances = instances},
                              target),
                     50, 42) == 2);
}

TEST_CASE("M6 alpha cutout: the VisBuffer and the pick see through cut-out texels") {
    // A 1 m checker card 2 m in front of the camera over an opaque plane: cut-out cells show
    // the plane (instance 1), opaque cells the card (instance 0).
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId card = f.addMaterial(cutout(uploadChecker(f)));
    const renderer::MaterialId gray = f.addMaterial({.metallic = 0.0F});
    const renderer::Placement front = placeAt({0.0, 0.0, 1.0});
    const renderer::Placement back = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = card, .entity = 7, .current = front, .previous = front},
        renderer::InstanceDesc{
            .mesh = quad, .material = gray, .entity = 9, .current = back, .previous = back}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{
        .camera = camera, .previousCamera = camera, .instances = instances};
    // Cell centers sit 0.25 m off axis, 7 pixels at the card's depth. Image v runs down the
    // screen, so the top-left and bottom-right cells are opaque.
    for (const auto [x, y, opaque] : {std::array{25U, 25U, 1U}, std::array{39U, 39U, 1U},
                                      std::array{39U, 25U, 0U}, std::array{25U, 39U, 0U}}) {
        CAPTURE(x);
        CAPTURE(y);
        const auto r = f.render(frame, {.extent = kExtent,
                                        .readbacks = Readback::Visibility | Readback::Pick,
                                        .pickPixel = {x, y}});
        CHECK(instanceAt(r, x, y) == (opaque != 0U ? 0U : 1U));
        REQUIRE(r.pick.has_value());
        const renderer::PickHit pick = r.pick.value_or(renderer::PickHit{});
        CHECK(pick.hit);
        CHECK(pick.entity == (opaque != 0U ? 7U : 9U));
        CHECK(std::abs(pick.position.z - (opaque != 0U ? 1.0 : 0.0)) < 1.0e-3);
    }
}

TEST_CASE("M6 double-sided: back faces draw only for double-sided materials") {
    // A quad turned away from the camera: culled when single-sided, drawn when double-sided.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId single = f.addMaterial({.metallic = 0.0F});
    const renderer::MaterialId twoSided = f.addMaterial({.metallic = 0.0F, .doubleSided = true});
    const renderer::ImageId checker = uploadChecker(f);
    const renderer::MaterialId cutoutTwoSided = f.addMaterial(cutout(checker, true));
    const renderer::Placement away =
        placeAt({}, {2.0F, 2.0F, 1.0F}, quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi));
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    for (const renderer::MaterialId material : {single, twoSided}) {
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = material, .current = away, .previous = away}};
        const auto r =
            f.render({.camera = camera, .previousCamera = camera, .instances = instances},
                     {.extent = kExtent, .readbacks = Readback::Visibility});
        CHECK(instanceAt(r, 32, 32) == (material == twoSided ? 0U : gpu::kInvalidInstance));
        CHECK(instanceAt(r, 1, 1) == gpu::kInvalidInstance);
    }
    // The masked pipeline's double-sided bucket keeps the cutout on the back face. Seen from
    // behind the card is mirrored in x, so the top-left cell on screen is cut out.
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = cutoutTwoSided, .current = away, .previous = away}};
    const auto r = f.render({.camera = camera, .previousCamera = camera, .instances = instances},
                            {.extent = kExtent, .readbacks = Readback::Visibility});
    CHECK(instanceAt(r, 22, 22) == gpu::kInvalidInstance);
    CHECK(instanceAt(r, 42, 22) == 0U);
    CHECK(instanceAt(r, 22, 42) == 0U);
    CHECK(instanceAt(r, 42, 42) == gpu::kInvalidInstance);
}

TEST_CASE("M6 alpha cutout: real-time shadow rays pass cut-out texels") {
    // A checker card 1 m above a floor under a directional light tilted 45 degrees: its
    // shadow lands on the floor beside it, under the camera, with light through the cut-out
    // cells. Pixel 27 and 37 are 0.25 m off axis on the floor.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId card = f.addMaterial(cutout(uploadChecker(f)));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement above = placeAt({-1.0, 0.0, 1.0});
    const renderer::Placement floor = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = card, .current = above, .previous = above},
        renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = floor, .previous = floor}};
    // Rotating -Z by -45 degrees about +Y: the light travels towards +X as it falls.
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.25F * kPi)),
        .intensity = 10.0F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Temporal};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 32);
    // The floor point (x, y) is shadowed by card texel u = x + 0.5, v = 0.5 - y.
    const float lit = 0.5F * 10.0F * std::cos(0.25F * kPi) / kPi;
    for (const auto [x, y, opaque] : {std::array{27U, 27U, 1U}, std::array{37U, 37U, 1U},
                                      std::array{37U, 27U, 0U}, std::array{27U, 37U, 0U}}) {
        CAPTURE(x);
        CAPTURE(y);
        const float l = luminanceAt(r, x, y);
        CAPTURE(l);
        if (opaque != 0U) {
            CHECK(l < 0.25F * lit);
        } else {
            CHECK(l > 0.75F * lit);
        }
    }
}

namespace {

constexpr platform::Extent kViewExtent{.width = 128, .height = 96};

std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> bytes;
    for (const std::uint32_t w : frame.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::uint8_t>(w >> shift));
        }
    }
    return bytes;
}

/// Leaf silhouettes: five ellipses fanned from the bottom center of the card.
[[nodiscard]] bool leafCoverage(double u, double v) {
    constexpr int kLeaves = 5;
    for (int i = 0; i < kLeaves; ++i) {
        const double angle = (0.15 + (0.7 * i / (kLeaves - 1))) * std::numbers::pi;
        const double cx = 0.5 + (0.3 * std::cos(angle));
        const double cy = 0.95 - (0.45 * std::sin(angle));
        const double du = u - cx;
        const double dv = v - cy;
        // Ellipse along the stem direction, 0.22 long and 0.08 wide.
        const double along = (du * std::cos(angle)) - (dv * std::sin(angle));
        const double across = (du * std::sin(angle)) + (dv * std::cos(angle));
        if (((along * along) / (0.22 * 0.22)) + ((across * across) / (0.08 * 0.08)) <= 1.0) {
            return true;
        }
    }
    return false;
}

/// Chain-link: diamond mesh of wires 0.035 wide, 8 diamonds across.
[[nodiscard]] bool fenceCoverage(double u, double v) {
    const auto wire = [](double t) {
        const double f = (t * 8.0) - std::floor(t * 8.0);
        return std::min(f, 1.0 - f) < 0.035 * 8.0 * 0.5;
    };
    return wire(u + v) || wire(u - v);
}

} // namespace

TEST_CASE("M6 alpha cutout gate: foliage card and chain-link fence at FLIP <= 0.05") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId ground = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F});
    const renderer::MaterialId leaves =
        f.addMaterial({.baseColorFactor = {0.25F, 0.55F, 0.2F, 1.0F},
                       .metallic = 0.0F,
                       .roughness = 0.6F,
                       .baseColor = uploadAlpha(f, 256, {255, 255, 255}, leafCoverage),
                       .alphaMode = renderer::AlphaMode::Mask,
                       .doubleSided = true});
    const renderer::MaterialId fence =
        f.addMaterial({.baseColorFactor = {0.7F, 0.7F, 0.72F, 1.0F},
                       .metallic = 1.0F,
                       .roughness = 0.4F,
                       .baseColor = uploadAlpha(f, 512, {255, 255, 255}, fenceCoverage),
                       .alphaMode = renderer::AlphaMode::Mask,
                       .doubleSided = true});
    const Quat upright = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi);
    const renderer::Placement floor = placeAt({}, {8.0F, 8.0F, 1.0F});
    const renderer::Placement card =
        placeAt({-0.45, 0.2, 0.4}, {0.8F, 0.8F, 1.0F},
                quatFromAxisAngle({0.0F, 0.0F, 1.0F}, 0.35F) * upright);
    const renderer::Placement mesh = placeAt({0.5, 0.6, 0.6}, {1.2F, 1.2F, 1.0F}, upright);
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = ground, .current = floor, .previous = floor},
        renderer::InstanceDesc{.mesh = quad, .material = leaves, .current = card, .previous = card},
        renderer::InstanceDesc{.mesh = quad, .material = fence, .current = mesh, .previous = mesh}};
    // Low sun from behind the cards so both shadows fall towards the camera.
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement =
            placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F * kPi)),
        .intensity = 8.0F,
        .angularRadius = 0.004654F}};
    renderer::CameraDesc camera = cameraAt({0.0, -2.4, 1.6});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 60.0F * kPi / 180.0F);
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .accumulation = renderer::Accumulation::Converge};
    const auto reference =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 512));
    frame.accumulation = renderer::Accumulation::Temporal;
    const auto realtime =
        displayBytes(f.render(frame, {.extent = kViewExtent, .readbacks = Readback::Display}, 64));
    const double flip = meanFlip(reference, realtime, kViewExtent.width, kViewExtent.height);
    MESSAGE("foliage and fence view mean FLIP " << flip);
    CHECK(flip <= 0.05);
}

} // namespace kagami::test
