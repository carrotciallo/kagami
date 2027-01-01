// SPDX-License-Identifier: Apache-2.0
// Phase 9a A1: GPU skinning (docs/animation.md §4). A box moved by its joint must draw, trace and
// move like the same box moved by its instance (G-track), a bent mesh like one bent on the CPU, and
// the BLAS of each instance is refit every frame and rebuilt on a staggered schedule (G-once,
// G-rebuild). A moving limb leaves no trail (G-ghost).

#include "ldr_flip_rgba.hpp"
#include "lighting_gate.hpp"
#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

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

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 96, .height = 96};

/// Weight `w` of joint 1 against joint 0.
[[nodiscard]] gpu::SkinInfluence between(float w) {
    const auto second = static_cast<std::uint32_t>(std::lround(w * 65535.0F));
    return {.joints = {.x = 1U << 16U, .y = 0},
            .weights = {.x = (65535U - second) | (second << 16U), .y = 0}};
}

/// The matrix of `p`, after moving the bind pose by `offset`.
[[nodiscard]] gpu::Float3x4 matrix(const renderer::Placement& p, Vec3 offset = {}) {
    const Vec3 x = rotate(p.rotation, {p.scale.x, 0, 0});
    const Vec3 y = rotate(p.rotation, {0, p.scale.y, 0});
    const Vec3 z = rotate(p.rotation, {0, 0, p.scale.z});
    const Vec3 t = Vec3{static_cast<float>(p.position.x), static_cast<float>(p.position.y),
                        static_cast<float>(p.position.z)} +
                   (x * offset.x) + (y * offset.y) + (z * offset.z);
    return {{{{x.x, y.x, z.x, t.x}, {x.y, y.y, z.y, t.y}, {x.z, y.z, z.z, t.z}}}};
}

[[nodiscard]] Quat aboutZ(float angle) {
    return {.z = std::sin(0.5F * angle), .w = std::cos(0.5F * angle)};
}

/// A wall behind the subject, half of it a mirror, lit by a sun from the upper right.
struct Stage {
    explicit Stage(const RendererFixture& f) {
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId matte = f.addMaterial(
            {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
        const renderer::MaterialId mirror = f.addMaterial(
            {.baseColorFactor = {0.9F, 0.9F, 0.9F, 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
        const renderer::Placement right = placeAt({5.0, 0.0, 0.0}, {10.0F, 20.0F, 1.0F});
        const renderer::Placement left = placeAt({-5.0, 0.0, 0.0}, {10.0F, 20.0F, 1.0F});
        instances[0] = {.mesh = quad, .material = matte, .current = right, .previous = right};
        instances[1] = {.mesh = quad, .material = mirror, .current = left, .previous = left};
        const float half = std::numbers::pi_v<float> / 10.0F;
        lights[0] = {.type = renderer::LightType::Directional,
                     .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                          Quat{.y = std::sin(half), .w = std::cos(half)}),
                     .intensity = 10.0F};
    }

    [[nodiscard]] renderer::FrameDesc frame(const renderer::InstanceDesc& subject,
                                            std::span<const renderer::PoseDesc> poses,
                                            Accumulation accumulation) {
        instances[2] = subject;
        const renderer::CameraDesc camera = cameraAt({-0.4, 0.0, 3.5});
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .poses = poses,
                .lights = lights,
                .accumulation = accumulation};
    }

    std::array<renderer::InstanceDesc, 3> instances;
    std::array<renderer::LightDesc, 1> lights;
};

struct Limb {
    MeshBuffers mesh;
    std::vector<gpu::SkinInfluence> influences;
};

/// An upright ellipsoid in front of the wall that joint 1 bends, the more the higher.
[[nodiscard]] Limb makeLimb() {
    Limb limb{.mesh = makeSphere(48, 96), .influences = {}};
    limb.influences.reserve(limb.mesh.vertices.size());
    for (gpu::MeshVertex& v : limb.mesh.vertices) {
        limb.influences.push_back(between(0.5F + (0.5F * v.position.y)));
        v.position = {0.3F * v.position.x, 0.8F * v.position.y, (0.3F * v.position.z) + 0.9F};
        const Vec3 n = normalize(Vec3{v.normal.x / 0.3F, v.normal.y / 0.8F, v.normal.z / 0.3F});
        v.normal = {n.x, n.y, n.z};
    }
    return limb;
}

/// Share of pixels whose radiance differs by more than `tolerance` of the brighter one.
[[nodiscard]] double differing(const renderer::FrameReadback& a, const renderer::FrameReadback& b,
                               float tolerance) {
    REQUIRE(a.radiance.size() == b.radiance.size());
    std::size_t count = 0;
    for (std::size_t i = 0; i < a.radiance.size(); i += 4) {
        const float x = a.radiance[i + 1];
        const float y = b.radiance[i + 1];
        count += std::abs(x - y) > (tolerance * std::max(x, y)) + 1e-4F ? 1U : 0U;
    }
    return static_cast<double>(count) / (static_cast<double>(a.radiance.size()) / 4.0);
}

[[nodiscard]] double meanGreen(const renderer::FrameReadback& r) {
    double sum = 0.0;
    for (std::size_t i = 0; i < r.radiance.size(); i += 4) {
        sum += r.radiance[i + 1];
    }
    return sum / (static_cast<double>(r.radiance.size()) / 4.0);
}

/// `m` bent by joint 1 on the CPU: what the skin pass computes for between(weight).
[[nodiscard]] MeshBuffers bent(MeshBuffers m, std::span<const gpu::SkinInfluence> influences,
                               const gpu::Float3x4& joint) {
    for (std::size_t i = 0; i < m.vertices.size(); ++i) {
        const float w = static_cast<float>(influences[i].weights.x >> 16U) / 65535.0F;
        std::array<Vec3, 3> rows{};
        std::array<float, 3> t{};
        for (std::size_t r = 0; r < 3; ++r) {
            const gpu::Float4& j = joint.rows.at(r);
            rows.at(r) = {(w * j.x) + (r == 0 ? 1.0F - w : 0.0F),
                          (w * j.y) + (r == 1 ? 1.0F - w : 0.0F),
                          (w * j.z) + (r == 2 ? 1.0F - w : 0.0F)};
            t.at(r) = w * j.w;
        }
        const auto apply = [](const std::array<Vec3, 3>& a, const Vec3& v) {
            return Vec3{dot(a[0], v), dot(a[1], v), dot(a[2], v)};
        };
        gpu::MeshVertex& v = m.vertices[i];
        const Vec3 p = apply(rows, {v.position.x, v.position.y, v.position.z});
        const std::array cofactor{cross(rows[1], rows[2]), cross(rows[2], rows[0]),
                                  cross(rows[0], rows[1])};
        const Vec3 n = normalize(apply(cofactor, {v.normal.x, v.normal.y, v.normal.z}));
        v.position = {p.x + t[0], p.y + t[1], p.z + t[2]};
        v.normal = {n.x, n.y, n.z};
    }
    return m;
}

TEST_CASE("9a A1: a box posed by its joint renders like one placed by its instance") {
    const RendererFixture f;
    Stage stage(f);
    // The bind pose lies 50 m to the right: bounds, rays or shadows left there would show.
    constexpr Vec3 kAway{.x = 50.0F};
    MeshBuffers box = makeBox();
    const renderer::MeshId rigid = f.addMesh(box);
    for (gpu::MeshVertex& v : box.vertices) {
        v.position.x += kAway.x;
    }
    const std::vector<gpu::SkinInfluence> influences(box.vertices.size(), between(0.0F));
    const renderer::MeshId skinned = f.addMesh(box, influences);

    const renderer::Placement now = placeAt({0.1, 0.1, 0.8}, {0.7F, 0.9F, 0.5F}, aboutZ(0.4F));
    const renderer::Placement before = placeAt({0.0, 0.15, 0.7}, {0.7F, 0.9F, 0.5F}, aboutZ(0.3F));
    const std::array current{matrix(now, kAway * -1.0F)};
    const std::array previous{matrix(before, kAway * -1.0F)};
    const std::array poses{renderer::PoseDesc{.current = current, .previous = previous}};

    const auto compare = [&](renderer::MaterialId material, Accumulation accumulation,
                             std::uint32_t frames) {
        const renderer::FrameTarget target{.extent = kExtent,
                                           .readbacks = Readback::Radiance | Readback::Motion |
                                                        Readback::Depth};
        const renderer::InstanceDesc placed{
            .mesh = rigid, .material = material, .current = now, .previous = before};
        const renderer::InstanceDesc posed{.mesh = skinned, .material = material, .pose = 0};
        const auto expected = f.render(stage.frame(placed, {}, accumulation), target, frames);
        const auto actual = f.render(stage.frame(posed, poses, accumulation), target, frames);

        std::size_t covered = 0;
        std::size_t moved = 0;
        std::size_t wrongMotion = 0;
        std::size_t wrongDepth = 0;
        for (std::size_t i = 0; i < expected.depth.size(); ++i) {
            const float dx = expected.motion[2 * i] - actual.motion[2 * i];
            const float dy = expected.motion[(2 * i) + 1] - actual.motion[(2 * i) + 1];
            covered += expected.depth[i] > 0.0F ? 1U : 0U;
            moved += std::abs(expected.motion[2 * i]) > 0.5F ? 1U : 0U;
            wrongMotion += std::hypot(dx, dy) > 0.02F ? 1U : 0U;
            wrongDepth += std::abs(expected.depth[i] - actual.depth[i]) > 1e-5F ? 1U : 0U;
        }
        CHECK(covered == expected.depth.size());
        CHECK(moved > 300);
        CHECK(wrongMotion <= 8); // silhouette pixels
        CHECK(wrongDepth <= 8);
        return std::array{expected, actual};
    };

    SUBCASE("reference: shadow and reflection") {
        const renderer::MaterialId red =
            f.addMaterial({.baseColorFactor = {0.7F, 0.3F, 0.2F, 1.0F}, .metallic = 0.0F});
        const auto [expected, actual] = compare(red, Accumulation::Converge, 4);
        const double share = differing(expected, actual, 0.05F);
        MESSAGE("differing pixels: ", share);
        CHECK(meanGreen(expected) > 0.1);
        CHECK(share < 0.02);
    }
    SUBCASE("real time: an emitter") {
        const renderer::MaterialId glowing =
            f.addMaterial({.emissive = {20.0F, 20.0F, 20.0F}, .metallic = 0.0F});
        const auto [expected, actual] = compare(glowing, Accumulation::Temporal, 8);
        CHECK(meanGreen(actual) == doctest::Approx(meanGreen(expected)).epsilon(0.02));
    }
    CHECK(f.renderer->stats().skinning.dispatches == 1);
}

TEST_CASE("9a A1: blended joints bend a mesh and its normals like the CPU does") {
    const RendererFixture f;
    Stage stage(f);
    const auto [sphere, influences] = makeLimb();
    const std::array palette{matrix(placeAt({})),
                             matrix(placeAt({0.3, -0.1, 0.0}, {1.2F, 0.8F, 1.0F}, aboutZ(-0.9F)))};
    const std::array poses{renderer::PoseDesc{.current = palette, .previous = palette}};
    const renderer::MaterialId gray =
        f.addMaterial({.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F});
    const renderer::MeshId expectedMesh = f.addMesh(bent(sphere, influences, palette[1]));
    const renderer::MeshId skinned = f.addMesh(sphere, influences);

    const renderer::FrameTarget target{.extent = kExtent,
                                       .readbacks = Readback::Radiance | Readback::Motion};
    const auto expected =
        f.render(stage.frame({.mesh = expectedMesh, .material = gray}, {}, Accumulation::Converge),
                 target, 4);
    const auto actual = f.render(
        stage.frame({.mesh = skinned, .material = gray, .pose = 0}, poses, Accumulation::Converge),
        target, 4);
    const double share = differing(expected, actual, 0.05F);
    MESSAGE("differing pixels: ", share);
    CHECK(share < 0.02);
    // A held pose does not move.
    CHECK(std::ranges::all_of(actual.motion, [](float m) { return std::abs(m) < 1e-3F; }));
}

TEST_CASE("9a G-ghost: a swinging limb, its shadow and its reflection leave no trail") {
    // One swing in 60 frames, up to 0.09 rad per frame, against Converge of the same poses.
    const RendererFixture f;
    Stage stage(f);
    const auto [mesh, influences] = makeLimb();
    // The right limb casts its shadow on the matte half, the left one shows in the mirror.
    std::array<renderer::InstanceDesc, 4> instances{stage.instances[0], stage.instances[1]};
    for (const std::size_t k : {std::size_t{2}, std::size_t{3}}) {
        const renderer::Placement place = placeAt({k == 2 ? 1.6 : -1.5, 0.0, 0.0});
        instances.at(k) = {.mesh = f.addMesh(mesh, influences),
                           .material = f.addMaterial(
                               {.baseColorFactor = {0.7F, 0.2F, 0.1F, 1.0F}, .metallic = 0.0F}),
                           .current = place,
                           .previous = place,
                           .pose = 0};
    }
    const auto frameOf = [&](std::span<const renderer::PoseDesc> poses, Accumulation mode) {
        renderer::FrameDesc frame = stage.frame({}, poses, mode);
        frame.instances = instances;
        frame.environment.radiance = {0.5F, 0.5F, 0.5F};
        return frame;
    };
    const renderer::FrameTarget target{.extent = kGateExtent};
    constexpr std::array<std::uint32_t, 4> kSamples{30, 37, 45, 52};
    const auto paletteAt = [](std::uint32_t i) {
        const float phase = static_cast<float>(i) * std::numbers::pi_v<float> / 30.0F;
        return std::array{matrix(placeAt({})),
                          matrix(placeAt({}, {1.0F, 1.0F, 1.0F}, aboutZ(0.9F * std::sin(phase))))};
    };
    std::vector<renderer::FrameReadback> references;
    references.reserve(kSamples.size());
    for (const std::uint32_t i : kSamples) {
        const auto palette = paletteAt(i);
        const std::array poses{renderer::PoseDesc{.current = palette, .previous = palette}};
        references.push_back(renderConverge(*f.device, *f.renderer,
                                            frameOf(poses, Accumulation::Converge), target, 1024));
    }

    // The worst FLIP of the samples; `held` stops at the first one, `blind` hides the motion.
    enum class Motion : std::uint8_t { Swing, Held, Blind };
    const auto worstFlip = [&](float scale, Motion motion) {
        std::array<std::array<gpu::Float3x4, 2>, 2> palettes{};
        std::array<renderer::PoseDesc, 1> poses{};
        double worst = 0.0;
        runTemporal(
            *f.device, *f.renderer, target, kSamples.back() + 1,
            [&](std::uint32_t i) {
                const std::uint32_t now = motion == Motion::Held ? kSamples.front() : i;
                const bool still = motion != Motion::Swing || i == 0;
                palettes = {paletteAt(now), paletteAt(still ? now : now - 1)};
                poses[0] = {.current = palettes[0], .previous = palettes[1]};
                renderer::FrameDesc frame = frameOf(poses, Accumulation::Temporal);
                frame.upscaling = renderer::Upscale{.renderScale = scale};
                return frame;
            },
            [&](std::uint32_t i) {
                return std::ranges::contains(kSamples, i) ? Readback::Radiance | Readback::Display
                                                          : Readback::None;
            },
            [&](std::uint32_t i, const renderer::FrameReadback& r) {
                CHECK(nonFinite(r) == 0);
                // Not find() - begin(): MSVC 19.51 takes them from two copies of a captured
                // constexpr array.
                const auto k = static_cast<std::size_t>(std::ranges::count_if(
                    kSamples, [i](std::uint32_t sample) { return sample < i; }));
                const auto& reference = references[motion == Motion::Held ? 0 : k];
                worst = std::max(worst, meanFlip(displayBytes(reference), displayBytes(r),
                                                 kGateExtent.width, kGateExtent.height));
            });
        return worst;
    };
    for (const float scale : {1.0F, 0.67F, 0.5F}) {
        const double held = worstFlip(scale, Motion::Held);
        const double swing = worstFlip(scale, Motion::Swing);
        const double blind = worstFlip(scale, Motion::Blind);
        MESSAGE("G-ghost scale ", scale, ": FLIP held ", held, ", swinging ", swing,
                ", without motion vectors ", blind);
        CHECK(swing <= held + 0.02);
        CHECK(blind > swing); // The gate sees a wrong previous pose.
    }
}

TEST_CASE("9a A1: motion vectors follow the blend of the joints") {
    const RendererFixture f;
    // Joint 1 moves the top edge of the quad sideways; the bottom edge stays.
    const MeshBuffers quad = makeQuad(2.0F);
    std::vector<gpu::SkinInfluence> influences;
    influences.reserve(quad.vertices.size());
    for (const gpu::MeshVertex& v : quad.vertices) {
        influences.push_back(between(v.position.y > 0.0F ? 1.0F : 0.0F));
    }
    const std::array current{matrix(placeAt({})), matrix(placeAt({}))};
    const std::array previous{matrix(placeAt({})), matrix(placeAt({0.2, 0.0, 0.0}))};
    const std::array poses{renderer::PoseDesc{.current = current, .previous = previous}};
    const std::array instances{renderer::InstanceDesc{
        .mesh = f.addMesh(quad, influences), .material = f.addMaterial({}), .pose = 0}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 2.0});
    const auto r = f.render(
        {.camera = camera, .previousCamera = camera, .instances = instances, .poses = poses},
        {.extent = kExtent, .readbacks = Readback::Motion});
    // Pixels per meter on the quad's plane, 2 m away.
    const double scale = kExtent.height / (2.0 * std::tan(0.5) * 2.0);
    for (const std::uint32_t y : {16U, 48U, 80U}) {
        CAPTURE(y);
        const double height = ((0.5 * kExtent.height) - (y + 0.5)) / scale;
        const double weight = 0.5 * (height + 1.0);
        const std::size_t i = 2 * ((std::size_t{y} * kExtent.width) + 48);
        // The quad has two triangles, on each of which the weight is linear in the height.
        CHECK(r.motion[i] == doctest::Approx(0.2 * weight * scale).epsilon(0.01));
        CHECK(std::abs(r.motion[i + 1]) < 0.01F);
    }
}

TEST_CASE("9a A1: BLAS are refit every frame and rebuilt one at a time") {
    const RendererFixture f;
    Stage stage(f);
    const MeshBuffers box = makeBox();
    const std::vector<gpu::SkinInfluence> influences(box.vertices.size(), between(0.0F));
    const renderer::MeshId mesh = f.addMesh(box, influences);
    const renderer::MaterialId gray = f.addMaterial({.metallic = 0.0F});

    constexpr std::uint32_t kInstances = 3;
    std::array<std::array<gpu::Float3x4, 1>, kInstances> palettes{};
    std::array<renderer::PoseDesc, kInstances> poses{};
    std::vector<renderer::InstanceDesc> instances;
    for (std::uint32_t k = 0; k < kInstances; ++k) {
        poses.at(k) = {.current = palettes.at(k), .previous = palettes.at(k)};
        instances.push_back({.mesh = mesh, .material = gray, .entity = k, .pose = k});
    }
    instances.push_back(stage.instances[0]);
    instances.push_back(stage.instances[1]);
    const auto render = [&](float angle, Readback readbacks) {
        for (std::uint32_t k = 0; k < kInstances; ++k) {
            palettes.at(k)[0] = matrix(placeAt({-0.9 + (0.9 * k), 0.2 * k, 0.7}, {0.4F, 0.6F, 0.4F},
                                               aboutZ(angle + (0.5F * static_cast<float>(k)))));
        }
        renderer::FrameDesc frame = stage.frame({}, poses, Accumulation::Converge);
        frame.instances = instances;
        frame.resetHistory = true;
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent, .readbacks = readbacks}),
               "renderFrame");
        return f.renderer->stats().skinning;
    };

    // Every slot builds on its first frame. Structure k starts k refits ahead, so it is rebuilt
    // after 32 - k of them.
    std::uint32_t rebuilds = 0;
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight * 34; ++i) {
        CAPTURE(i);
        const auto stats = render(0.05F * static_cast<float>(i), Readback::None);
        CHECK(stats.dispatches == kInstances);
        CHECK(stats.refits + stats.builds == kInstances);
        if (i < rhi::kFramesInFlight) {
            CHECK(stats.builds == kInstances);
        } else {
            CHECK(stats.builds <= 1);
            rebuilds += stats.builds;
        }
    }
    CHECK(rebuilds == kInstances * rhi::kFramesInFlight);
    // G-once: one pass of the executed graph skins all of them.
    const std::vector<rg::PassTiming> passes = f.renderer->stats().passes;
    CHECK(std::ranges::count(passes, "skin", &rg::PassTiming::name) == 1);
    CHECK(std::ranges::count(passes, "refit_blas", &rg::PassTiming::name) == 1);

    // Structures refit to a pose trace like ones built from it.
    CHECK(render(1.0F, Readback::Radiance).refits == kInstances);
    const auto refit = value(f.renderer->readback(), "readback");
    const renderer::MeshId fresh = f.addMesh(box, influences);
    for (std::uint32_t k = 0; k < kInstances; ++k) {
        instances[k].mesh = fresh;
    }
    CHECK(render(1.0F, Readback::Radiance).builds == kInstances);
    const auto built = value(f.renderer->readback(), "readback");
    CHECK(meanGreen(built) > 0.1);
    CHECK(differing(built, refit, 0.01F) < 0.005);
}

TEST_CASE("9a A1: skinned instances and meshes come and go") {
    const RendererFixture f;
    Stage stage(f);
    const MeshBuffers sphere = makeSphere(16, 32);
    const std::vector<gpu::SkinInfluence> influences(sphere.vertices.size(), between(0.25F));
    const renderer::MaterialId gray = f.addMaterial({.metallic = 0.0F});
    const std::array palette{matrix(placeAt({0.0, 0.0, 0.5}, {0.2F, 0.2F, 0.2F})),
                             matrix(placeAt({0.0, 0.4, 0.5}, {0.2F, 0.2F, 0.2F}))};
    const std::array poses{renderer::PoseDesc{.current = palette, .previous = palette}};
    const auto render = [&](std::span<const renderer::InstanceDesc> instances) {
        renderer::FrameDesc frame = stage.frame({}, poses, Accumulation::Temporal);
        frame.instances = instances;
        unwrap(f.device->beginFrame(), "beginFrame");
        return f.renderer->renderFrame(frame, {.extent = kExtent});
    };
    const renderer::MeshId first = f.addMesh(sphere, influences);
    // Uploaded by a frame that does not use it.
    unwrap(render(std::span(stage.instances).first(2)), "render without skins");
    CHECK(f.renderer->stats().skinning.dispatches == 0);
    const renderer::MeshId second = f.addMesh(sphere, influences);
    for (const std::size_t count : {3U, 1U, 5U, 0U, 2U}) {
        CAPTURE(count);
        std::vector<renderer::InstanceDesc> instances;
        for (std::size_t k = 0; k < count; ++k) {
            const auto at = placeAt({(0.5 * static_cast<double>(k)) - 1.0, 0.0, 0.0});
            instances.push_back({.mesh = k % 2 == 0 ? first : second,
                                 .material = gray,
                                 .entity = static_cast<std::uint32_t>(k),
                                 .current = at,
                                 .previous = at,
                                 .pose = 0});
        }
        for (std::uint32_t i = 0; i < rhi::kFramesInFlight + 1; ++i) {
            unwrap(render(instances), "render");
            CHECK(f.renderer->stats().skinning.dispatches == count);
        }
    }
    unwrap(f.renderer->removeMesh(first), "remove a mesh in flight");
    const std::array left{
        renderer::InstanceDesc{.mesh = second, .material = gray, .entity = 1, .pose = 0}};
    unwrap(render(left), "render the other mesh");
    // Removed before its upload ran.
    unwrap(f.renderer->removeMesh(f.addMesh(sphere, influences)), "remove a queued mesh");
    unwrap(render(left), "render after the removal");
}

TEST_CASE("9a A1: skins copied by a staging flush draw like the others") {
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Staging)) = 4U << 20U;
    const RendererFixture f({.memoryBudgets = budgets});
    // About 2 MiB of staging each, so each one flushes the ones before it.
    const MeshBuffers sphere = makeSphere(96, 192);
    const std::vector<gpu::SkinInfluence> influences(sphere.vertices.size(), between(0.0F));
    const std::array palette{matrix(placeAt({0.0, 0.0, 0.0}, {0.4F, 0.4F, 0.4F}))};
    const std::array poses{renderer::PoseDesc{.current = palette, .previous = palette}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.5});
    std::vector<renderer::MeshId> meshes;
    meshes.reserve(4);
    for (std::uint32_t i = 0; i < 4; ++i) {
        meshes.push_back(f.addMesh(sphere, influences));
    }
    const renderer::MaterialId gray = f.addMaterial({});
    std::vector<float> first;
    for (const renderer::MeshId mesh : meshes) {
        const std::array instances{
            renderer::InstanceDesc{.mesh = mesh, .material = gray, .pose = 0}};
        const auto depth = f.render({.camera = camera,
                                     .previousCamera = camera,
                                     .instances = instances,
                                     .poses = poses},
                                    {.extent = kExtent, .readbacks = Readback::Depth})
                               .depth;
        CHECK(std::ranges::count_if(depth, [](float d) { return d > 0.0F; }) > 200);
        first = first.empty() ? depth : first;
        const bool same = depth == first;
        CHECK(same);
    }
}

TEST_CASE("9a A1: poses and skinned meshes are validated") {
    const RendererFixture f;
    const MeshBuffers box = makeBox();
    const std::vector<gpu::SkinInfluence> influences(box.vertices.size(), between(0.5F));
    const renderer::MeshId skinned = f.addMesh(box, influences);
    const renderer::MeshId rigid = f.addMesh(box);
    const renderer::MaterialId gray = f.addMaterial({});
    const std::array palette{matrix(placeAt({})), matrix(placeAt({}))};
    const auto fails = [&](renderer::MeshId mesh, std::uint32_t pose,
                           const renderer::PoseDesc& desc) {
        const std::array instances{
            renderer::InstanceDesc{.mesh = mesh, .material = gray, .pose = pose}};
        unwrap(f.device->beginFrame(), "beginFrame");
        const auto r = f.renderer->renderFrame(
            {.instances = instances, .poses = std::span(&desc, 1)}, {.extent = kExtent});
        return !r && r.error().code == ErrorCode::InvalidArgument;
    };
    const renderer::PoseDesc good{.current = palette, .previous = palette};
    const std::span one = std::span(palette).first(1);
    CHECK(fails(skinned, renderer::kNoPose, good));
    CHECK(fails(skinned, 1, good));
    CHECK(fails(rigid, 0, good));
    CHECK(fails(skinned, 0, {.current = one, .previous = one}));
    CHECK(fails(skinned, 0, {.current = palette, .previous = one}));
    CHECK_FALSE(fails(skinned, 0, good));

    const runtime::MeshletSet meshlets = runtime::buildMeshlets(box.vertices, box.indices);
    renderer::MeshData data{.vertices = box.vertices,
                            .indices = box.indices,
                            .meshlets = meshlets.meshlets,
                            .meshletVertices = meshlets.vertices,
                            .meshletTriangles = meshlets.triangles,
                            .influences = std::span(influences).first(3)};
    CHECK_FALSE(f.renderer->addMesh(data).has_value()); // an influence per vertex
    data.influences = influences;
    const std::array lods{renderer::BlasLodData{.indices = box.indices, .error = 0.1F}};
    data.blasLods = lods;
    CHECK_FALSE(f.renderer->addMesh(data).has_value());
}

} // namespace
} // namespace kagami::test
