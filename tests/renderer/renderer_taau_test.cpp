// SPDX-License-Identifier: Apache-2.0
// TAAU at the edges of what moves (docs/rendering.md §7.2), upscaled from scale 0.6 at 480x270
// against Converge of the same instants. Everything glows: no noise of the lighting hides the edges.

#include "denoise_gate.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kFrames = 48;

struct Images {
    std::vector<double> reference;
    std::vector<double> temporal;
};

/// The last of kFrames frames `at(i, previous frame)`, in luminance.
template <typename At> Images lastFrame(const RendererFixture& f, const At& at) {
    const renderer::FrameTarget target{.extent = kGateExtent};
    Images out;
    out.reference = radianceLuminance(
        renderConverge(*f.device, *f.renderer, at(kFrames - 1, kFrames - 1), target, 64));
    runTemporal(
        *f.device, *f.renderer, target, kFrames,
        [&](std::uint32_t i) {
            renderer::FrameDesc frame = at(i, i == 0 ? 0 : i - 1);
            frame.upscaling = renderer::Taau{.renderScale = 0.6F};
            return frame;
        },
        [](std::uint32_t i) {
            return i + 1 == kFrames ? renderer::Readback::Radiance : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            CHECK(nonFinite(r) == 0);
            out.temporal = radianceLuminance(r);
        });
    return out;
}

renderer::MaterialId glowing(const RendererFixture& f, float radiance) {
    return f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                          .emissive = {radiance, radiance, radiance},
                          .metallic = 0.0F});
}

} // namespace

// The motion of a mirror's pixels is that of its image. The side of the frame that is farther away
// than the glass took it for its own, lost its history and went dark while the mirror turned.
TEST_CASE("TAAU: the frame of a turning mirror keeps its light") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MaterialId mirror = f.addMaterial(
        {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
    const renderer::MaterialId glow = glowing(f, 4.0F);
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0}, 0.8F);
    std::array<renderer::InstanceDesc, 3> instances{};
    const auto at = [&](std::uint32_t i, std::uint32_t previous) {
        const auto part = [](std::uint32_t frame, float x, const Vec3& size) {
            const Quat turn =
                quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F + (0.01F * static_cast<float>(frame)));
            const Vec3 p = rotate(turn, {x, 0.0F, 0.0F});
            return placeAt({p.x, p.y, p.z}, size, turn);
        };
        const auto instance = [&](renderer::MeshId mesh, renderer::MaterialId material, float x,
                                  const Vec3& size) {
            return renderer::InstanceDesc{.mesh = mesh,
                                          .material = material,
                                          .current = part(i, x, size),
                                          .previous = part(previous, x, size)};
        };
        instances = {instance(quad, mirror, 0.0F, {1.6F, 1.6F, 1.0F}),
                     instance(box, glow, 0.815F, {0.03F, 1.6F, 0.03F}),
                     instance(box, glow, -0.815F, {0.03F, 1.6F, 0.03F})};
        return renderer::FrameDesc{.camera = camera,
                                   .previousCamera = camera,
                                   .instances = instances,
                                   .environment = {.radiance = {0.1F, 0.1F, 0.1F}}};
    };
    const auto [reference, temporal] = lastFrame(f, at);
    // Over the rows of the glass, on each half of the image: the light beyond the surroundings'.
    const auto light = [](const std::vector<double>& image, bool right) {
        double sum = 0.0;
        for (std::size_t y = kGateExtent.height / 3; y < 2 * kGateExtent.height / 3; ++y) {
            for (std::size_t x = 0; x < kGateExtent.width; ++x) {
                if ((x >= kGateExtent.width / 2) == right) {
                    sum += std::max(image[(y * kGateExtent.width) + x] - 0.2, 0.0);
                }
            }
        }
        return sum;
    };
    const double farther = light(temporal, true) / light(reference, true);
    const double nearer = light(temporal, false) / light(reference, false);
    MESSAGE("TAAU, frame of a turning mirror: " << farther << " of the light of its farther side, "
                                                << nearer << " of its nearer one");
    CHECK(farther >= 0.75); // 0.83; 0.38 with the motion of the image.
    CHECK(nearer >= 0.75);
}

// The variance clip lets the history of what moved away through where its light lies between those of
// the background's pixels.
TEST_CASE("TAAU: a fast object leaves no trail on a striped background") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const std::array stripes{glowing(f, 0.1F), glowing(f, 1.0F)};
    const renderer::MaterialId gray = glowing(f, 0.5F);
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0}, 0.8F);
    constexpr std::size_t kStripes = 60;
    constexpr double kWidth = 0.04;
    std::vector<renderer::InstanceDesc> instances(kStripes + 1);
    for (std::size_t n = 0; n < kStripes; ++n) {
        const renderer::Placement p = placeAt(
            {0.0, kWidth * (static_cast<double>(n) - (0.5 * kStripes)), 0.0}, {8.0F, 0.04F, 1.0F});
        instances[n] = {
            .mesh = quad, .material = stripes.at(n % 2), .current = p, .previous = p};
    }
    constexpr double kStep = 0.04; // Per frame, about 4 pixels.
    const auto xAt = [](std::uint32_t frame) { return -1.0 + (kStep * frame); };
    const auto at = [&](std::uint32_t i, std::uint32_t previous) {
        instances.back() = {.mesh = quad,
                            .material = gray,
                            .current = placeAt({xAt(i), 0.0, 0.2}, {0.8F, 1.2F, 1.0F}),
                            .previous = placeAt({xAt(previous), 0.0, 0.2}, {0.8F, 1.2F, 1.0F})};
        return renderer::FrameDesc{
            .camera = camera, .previousCamera = camera, .instances = instances};
    };
    const auto [reference, temporal] = lastFrame(f, at);
    // RMS error by the frames since the object left a column.
    const double scale = 0.5 * kGateExtent.height / std::tan(0.4);
    const auto edge = [&](std::uint32_t frame) {
        return (0.5 * kGateExtent.width) + ((xAt(frame) - 0.4) * scale / 2.8);
    };
    const auto error = [&](double from, double to) {
        double sum = 0.0;
        double count = 0.0;
        for (std::size_t y = kGateExtent.height / 3; y < 2 * kGateExtent.height / 3; ++y) {
            for (auto x = static_cast<std::size_t>(from); x < static_cast<std::size_t>(to); ++x) {
                const std::size_t i = (y * kGateExtent.width) + x;
                sum += (temporal[i] - reference[i]) * (temporal[i] - reference[i]);
                count += 1.0;
            }
        }
        return std::sqrt(sum / count);
    };
    const double uncovered = error(edge(kFrames - 5), edge(kFrames - 1) - 2.0);
    const double settled = error(edge(kFrames - 45), edge(kFrames - 30));
    MESSAGE("TAAU, RMS error where an object left within 4 frames: "
            << uncovered << ", within 1: " << error(edge(kFrames - 2), edge(kFrames - 1) - 1.0)
            << ", 30 frames ago: " << settled);
    CHECK(uncovered <= 0.2); // 0.16; 0.24 without TAAU's test for uncovered surfaces.
}

} // namespace kagami::test
