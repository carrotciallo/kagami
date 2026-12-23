// SPDX-License-Identifier: Apache-2.0
// The Face and Hair toon models (docs/rendering.md §4.6): gate 1 of RFC 0003 §3.7 against CPU
// evaluations in the frame of a turned instance, gate 3 for the edge of the painted shadow and the
// highlights, and which shadows a face receives.

#include "toon_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

/// 256x256 linear RGBA8 texels with R = u where `gradient`, else 1, and a constant G.
[[nodiscard]] renderer::ImageId uploadFace(const RendererFixture& f, bool gradient,
                                           std::uint8_t weight) {
    constexpr std::uint32_t kSize = 256;
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{kSize} * kSize * 4);
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) {
        const auto sdf = static_cast<std::uint8_t>(gradient ? i % kSize : 255);
        rgba.insert(rgba.end(), {std::byte{sdf}, std::byte{weight}, std::byte{0}, std::byte{0xFF}});
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(
        f.renderer->addImage(
            {.width = kSize, .height = kSize, .format = rhi::Format::Rgba8Unorm, .mips = mips}),
        "addImage");
}

/// A unit ball unwrapped like a face: the texture projected along Z, u growing towards +X.
[[nodiscard]] MeshBuffers makeFaceBall() {
    MeshBuffers ball = makeSphere(256, 512);
    for (gpu::MeshVertex& v : ball.vertices) {
        v.uv = {0.5F + (0.5F * v.position.x), 0.5F - (0.5F * v.position.y)};
    }
    return ball;
}

struct Axes {
    Vec3 left;
    Vec3 up;
    Vec3 forward;
};

[[nodiscard]] Axes axesOf(const Quat& q) {
    return {.left = rotate(q, {1.0F, 0.0F, 0.0F}),
            .up = rotate(q, {0.0F, 1.0F, 0.0F}),
            .forward = rotate(q, {0.0F, 0.0F, 1.0F})};
}

/// The skin matrix of a joint that turns by `axes`.
[[nodiscard]] gpu::Float3x4 matrixOf(const Axes& axes) {
    const auto& [x, y, z] = axes;
    return {.rows = {{{x.x, y.x, z.x, 0.0F}, {x.y, y.y, z.y, 0.0F}, {x.z, y.z, z.z, 0.0F}}}};
}

/// horizontalDirection() of common/toon.slang.
[[nodiscard]] Vec3 horizontal(const Axes& a, const Vec3& v) {
    const Vec3 h = v - (a.up * dot(v, a.up));
    return h * (1.0F / std::max(length(h), 0.25F));
}

/// A Kajiya-Kay highlight of the ball at pixel (x, y), its strands meridians around `axes.up`:
/// widened by the pixel like the shader's, or raw.
[[nodiscard]] double highlight(const Axes& axes, const Vec3& l, std::uint32_t x, std::uint32_t y,
                               double shift, double exponent, bool widened) {
    const Vec3 h = normalize(l + horizontal(axes, pixelRay(x, y) * -1.0F));
    const auto coordinate = [&](const Vec3& n) {
        const Vec3 strand = normalize(axes.up - (n * dot(n, axes.up)));
        return double{dot(normalize(strand + (n * static_cast<float>(shift))), h)};
    };
    const double c = coordinate(ballNormal(x, y));
    const double footprint = widened ? pixelChange(x, y, coordinate) : 0.0;
    const double widening = 1.0 / (1.0 + (exponent * footprint * footprint / 12.0));
    return std::sqrt(widening) * std::pow(1.0 - (c * c), 0.5 * exponent * widening);
}

const Quat kTurned =
    quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.45F) * quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.3F);

} // namespace

TEST_CASE("toon gate 1: the Face model matches its CPU evaluation on both sides of the light") {
    const ToonScene s;
    const MeshBuffers face = makeFaceBall();
    const renderer::MeshId ball = s.f.addMesh(face);
    // The same ball on a head joint (docs/animation.md §4).
    const std::vector<gpu::SkinInfluence> onHead(face.vertices.size(),
                                                 {.joints = {0, 0}, .weights = {65535, 0}});
    const renderer::MeshId skinned = s.f.addMesh(face, onHead);
    const std::array directions{Vec3{0.8F, 0.3F, 0.4F}, Vec3{-0.8F, 0.3F, 0.4F},
                                Vec3{0.7F, 0.2F, -0.7F}, Vec3{-0.1F, 1.0F, 0.15F}};
    for (const std::uint8_t weight : {std::uint8_t{255}, std::uint8_t{128}}) {
        const renderer::ToonDesc toon{.model =
                                          renderer::ToonFace{.sdf = uploadFace(s.f, true, weight)},
                                      .shadeColor = {0.2F, 0.2F, 0.2F},
                                      .shadingToony = 0.8F};
        const renderer::MaterialId material = s.f.addMaterial(matte(toon));
        for (const auto& [turn, byJoint] :
             {std::pair{Quat{}, false}, std::pair{kTurned, false}, std::pair{kTurned, true}}) {
            const Axes axes = axesOf(turn);
            const renderer::Placement placement =
                placeAt({}, {1.0F, 1.0F, 1.0F}, byJoint ? Quat{} : turn);
            const std::array instances{
                renderer::InstanceDesc{.mesh = byJoint ? skinned : ball,
                                       .material = material,
                                       .current = placement,
                                       .previous = placement,
                                       .pose = byJoint ? 0 : renderer::kNoPose}};
            const std::array palette{matrixOf(axes)};
            const std::array poses{renderer::PoseDesc{.current = palette,
                                                      .previous = palette,
                                                      .headUp = axes.up,
                                                      .headForward = axes.forward}};
            for (const Vec3& direction : directions) {
                const Vec3 l = normalize(direction);
                const std::array lights{keyLight(l)};
                const Vec3 light = horizontal(axes, l);
                const double share = weight / 255.0 * length(light);
                const auto x = [&](const Vec3& n) {
                    const double side = dot(l, axes.left) < 0.0F ? -1.0 : 1.0;
                    const double sdf = 0.5 + (0.5 * side * dot(n, axes.left));
                    return std::lerp(double{dot(n, l)},
                                     (2.0 * sdf) - 1.0 + dot(light, axes.forward), share);
                };
                renderer::FrameDesc frame = s.frame(instances, lights, Accumulation::Mean);
                frame.poses = poses;
                const auto r = s.render(frame, 4);
                const ModelError error = modelError(
                    r, insideBall,
                    [&](std::uint32_t px, std::uint32_t py, const Vec3& n, const Vec3& v) {
                        return litReflectance(toon, n, v, litFactor(toon, px, py, x));
                    });
                CAPTURE(weight);
                CAPTURE(byJoint);
                CAPTURE(axes.forward.x);
                CAPTURE(l.x);
                CAPTURE(l.y);
                MESSAGE("mean error ", error.mean, ", worst ", error.worst);
                CHECK(error.mean < 0.003);
                CHECK(error.worst < 0.02);
            }
        }
    }
}

TEST_CASE("toon gate 1: the Hair model matches its CPU evaluation and keeps its energy") {
    const ToonScene s;
    const renderer::ImageId raised = uploadFace(s.f, false, 0); // R = 1: +0.5 times the scale.
    const Vec3 l = normalize(Vec3{0.5F, 0.6F, 0.6F});
    const std::array lights{keyLight(l)};
    const auto reflectance = [&](const Quat& turn, const renderer::ToonDesc& toon) {
        const renderer::Placement placement = placeAt({}, {1.0F, 1.0F, 1.0F}, turn);
        const std::array instances{renderer::InstanceDesc{.mesh = s.sphere,
                                                          .material = s.f.addMaterial(matte(toon)),
                                                          .current = placement,
                                                          .previous = placement}};
        return s.render(s.frame(instances, lights, Accumulation::Mean), 4);
    };
    for (const Quat& turn : {Quat{}, kTurned}) {
        const Axes axes = axesOf(turn);
        // At the poles the strands meet.
        const auto combed = [&](std::uint32_t x, std::uint32_t y) {
            return insideBall(x, y) && std::abs(dot(ballNormal(x, y), axes.up)) < 0.9F;
        };
        const auto facing = [&](const Vec3& n) { return double{dot(n, l)}; };
        const renderer::ToonHair hair{
            .primary = {.color = {0.5F, 0.5F, 0.5F}, .shift = 0.1F, .exponent = 400.0F},
            .secondary = {.color = {0.2F, 0.2F, 0.2F}, .shift = -0.2F, .exponent = 40.0F},
            .shiftImage = raised,
            .shiftImageScale = 0.2F};
        const renderer::ToonDesc toon{.model = hair, .shadeColor = {0.2F, 0.2F, 0.2F}};
        const ModelError error =
            modelError(reflectance(turn, toon), combed,
                       [&](std::uint32_t x, std::uint32_t y, const Vec3& n, const Vec3& v) {
                           const double lit = litFactor(toon, x, y, facing);
                           return litReflectance(toon, n, v, lit) +
                                  (lit * ((0.5 * highlight(axes, l, x, y, 0.2, 400.0, true)) +
                                          (0.2 * highlight(axes, l, x, y, -0.1, 40.0, true))));
                       });
        CAPTURE(axes.up.z);
        MESSAGE("mean error ", error.mean, ", worst ", error.worst);
        CHECK(error.mean < 0.003);
        CHECK(error.worst < 0.03);

        // A highlight thinner than a pixel neither breaks up nor changes its energy. The raw one is
        // summed over subpixels.
        const renderer::ToonDesc thin{
            .model =
                renderer::ToonHair{.primary = {.color = {1.0F, 1.0F, 1.0F}, .exponent = 20000.0F}}};
        const auto r = reflectance(turn, thin);
        double measured = 0.0;
        double raw = 0.0;
        for (std::uint32_t y = 0; y < r.height; ++y) {
            for (std::uint32_t x = 0; x < r.width; ++x) {
                if (!combed(x, y) || dot(ballNormal(x, y), l) < 0.2F) {
                    continue;
                }
                measured +=
                    (luminanceAt(r, (std::size_t{y} * r.width) + x) * kPi / kIlluminance) - 0.8;
                const Vec3 h = normalize(l + horizontal(axes, pixelRay(x, y) * -1.0F));
                constexpr int kSub = 16;
                for (int i = 0; i < kSub * kSub; ++i) {
                    const Vec3 n = ballNormal(x + (((i % kSub) + 0.5) / kSub) - 0.5,
                                              y + ((std::floor(i / kSub) + 0.5) / kSub) - 0.5);
                    const Vec3 strand = normalize(axes.up - (n * dot(n, axes.up)));
                    const double c = dot(strand, h);
                    raw += std::pow(1.0 - (c * c), 10000.0) / (kSub * kSub);
                }
            }
        }
        MESSAGE("thin highlight: energy ", measured, " of ", raw);
        CHECK(raw > 10.0);
        CHECK(measured == doctest::Approx(raw).epsilon(0.05));
    }
}

TEST_CASE("toon gate 3: the painted shadow's edge and thin highlights are stable under TAAU") {
    const ToonScene s;
    const auto check = [&](const renderer::InstanceDesc& ball, double low, double high) {
        const Stability still = stability(s, ball, low, high);
        MESSAGE("64 frames: at most ", still.toggles, " toggles, largest swing ", still.swing, ", ",
                still.between, " pixels between");
        CHECK(still.between > 50);
        CHECK(still.toggles <= 2);
        CHECK(still.swing < 0.05);
    };
    renderer::InstanceDesc face = s.ball(
        matte(renderer::ToonDesc{.model = renderer::ToonFace{.sdf = uploadFace(s.f, true, 255)},
                                 .shadeColor = {0.2F, 0.2F, 0.2F},
                                 .shadingToony = 0.95F}));
    face.mesh = s.f.addMesh(makeFaceBall());
    check(face, 0.2, 0.8);
    check(s.ball(matte(renderer::ToonDesc{
              .model = renderer::ToonHair{.primary = {.color = {1.0F, 1.0F, 1.0F},
                                                      .exponent = 2000.0F}}})),
          0.8, 1.8);
}

TEST_CASE("a toon face takes the shadows of other instances, at their strength, not its own") {
    const ToonScene s;
    // A wall and a post 1.2 m in front of it, whose shadow falls on the center of the view.
    const auto placed = [](MeshBuffers mesh, const Vec3& center, const Vec3& scale) {
        for (gpu::MeshVertex& v : mesh.vertices) {
            v.position = {(v.position.x * scale.x) + center.x, (v.position.y * scale.y) + center.y,
                          (v.position.z * scale.z) + center.z};
        }
        return mesh;
    };
    const MeshBuffers wall = placed(makeBox(), {0.0F, 0.0F, -1.0F}, {8.0F, 8.0F, 0.02F});
    const MeshBuffers post = placed(makeBox(), {1.33F, 0.0F, 0.2F}, {0.3F, 8.0F, 0.05F});
    MeshBuffers both = wall;
    const auto base = static_cast<std::uint32_t>(wall.vertices.size());
    both.vertices.insert(both.vertices.end(), post.vertices.begin(), post.vertices.end());
    for (const std::uint32_t index : post.indices) {
        both.indices.push_back(base + index);
    }
    const renderer::MeshId wallMesh = s.f.addMesh(wall);
    const renderer::MeshId postMesh = s.f.addMesh(post);
    const renderer::MeshId joined = s.f.addMesh(both);
    const renderer::MaterialId plain = s.f.addMaterial(matte(std::nullopt));
    const std::array lights{keyLight(normalize(Vec3{1.0F, 0.0F, 0.9F}))};
    const auto lit = [&](bool own, const renderer::ToonModel& model, float strength) {
        const renderer::MaterialId material =
            s.f.addMaterial(matte(renderer::ToonDesc{.model = model, .shadowStrength = strength}));
        std::vector instances{renderer::InstanceDesc{
            .mesh = own ? joined : wallMesh, .material = material, .current = {}, .previous = {}}};
        if (!own) {
            instances.push_back(
                {.mesh = postMesh, .material = plain, .current = {}, .previous = {}});
        }
        const auto r = s.render(s.frame(instances, lights, Accumulation::Mean), 4);
        const std::size_t center =
            (std::size_t{kExtent.height} / 2 * kExtent.width) + (kExtent.width / 2);
        return luminanceAt(r, center) * kPi / (0.8 * kIlluminance);
    };
    const renderer::ToonFace painted{.sdf = uploadFace(s.f, false, 255)};
    const renderer::ToonFace unpainted{.sdf = uploadFace(s.f, false, 0)};
    CHECK(lit(true, renderer::ToonGeneric{}, 1.0F) == doctest::Approx(0.0));
    CHECK(lit(true, unpainted, 1.0F) == doctest::Approx(0.0));
    CHECK(lit(true, painted, 1.0F) == doctest::Approx(1.0).epsilon(0.005));
    CHECK(lit(false, painted, 1.0F) == doctest::Approx(0.0));
    CHECK(lit(false, painted, 0.25F) == doctest::Approx(0.75).epsilon(0.005));
    CHECK(lit(false, renderer::ToonGeneric{}, 0.25F) == doctest::Approx(0.75).epsilon(0.005));
}

TEST_CASE("toon models reject a face without an SDF and hair with a flat highlight") {
    const RendererFixture f;
    const auto accepted = [&](const renderer::ToonModel& model) {
        return f.renderer->addMaterial(matte(renderer::ToonDesc{.model = model})).has_value();
    };
    CHECK(accepted(renderer::ToonHair{}));
    CHECK_FALSE(accepted(renderer::ToonFace{}));
    CHECK_FALSE(accepted(renderer::ToonHair{.primary = {.exponent = 0.5F}}));
}

} // namespace kagami::test
