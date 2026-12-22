// SPDX-License-Identifier: Apache-2.0
// Radiance cache gates (docs/rendering.md §5.1): light that reaches the camera only after several
// bounces off one small, very bright patch.

#include "denoise_gate.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

/// RMS error of the 8x8 block means of `image` over the mean of `truth`: blotches, not grain.
[[nodiscard]] double blockError(std::span<const double> image, std::span<const double> truth) {
    constexpr std::size_t kBlock = 8;
    constexpr std::size_t kColumns = kGateExtent.width / kBlock;
    constexpr std::size_t kRows = kGateExtent.height / kBlock;
    std::vector<double> error(kColumns * kRows);
    double mean = 0.0;
    for (std::size_t y = 0; y < kRows * kBlock; ++y) {
        for (std::size_t x = 0; x < kColumns * kBlock; ++x) {
            const std::size_t i = (y * kGateExtent.width) + x;
            error.at((y / kBlock * kColumns) + (x / kBlock)) += image[i] - truth[i];
            mean += truth[i];
        }
    }
    double squares = 0.0;
    for (const double e : error) {
        squares += e * e;
    }
    return std::sqrt(squares * static_cast<double>(error.size())) / mean;
}

struct PatchRoom {
    double ratio; ///< Mean radiance over the reference's, frames 97 to 128.
    double early; ///< blockError of the fourth frame, mean of kStarts random sequences.
};

/// With `sun`, a directional light outside that never reaches the room.
[[nodiscard]] PatchRoom renderPatchRoom(bool sun) {
    // A spot's 0.2 m patch at about 500 times the exposed white is the room's only light, like the
    // sun through a narrow window. Capping cache deposits at 64 lost 10 % of it.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 1.0F});
    const Vec3 x{1.0F, 0.0F, 0.0F};
    const Vec3 y{0.0F, 1.0F, 0.0F};
    constexpr Vec3 kWall{2.02F, 2.02F, 1.0F};
    const std::array walls{placeAt({0.0, -1.0, 0.0}, kWall, quatFromAxisAngle(x, -0.5F * kPi)),
                           placeAt({0.0, 1.0, 0.0}, kWall, quatFromAxisAngle(x, 0.5F * kPi)),
                           placeAt({0.0, 0.0, -1.0}, kWall),
                           placeAt({-1.0, 0.0, 0.0}, kWall, quatFromAxisAngle(y, 0.5F * kPi)),
                           placeAt({1.0, 0.0, 0.0}, kWall, quatFromAxisAngle(y, -0.5F * kPi)),
                           placeAt({0.0, 0.0, 1.0}, kWall, quatFromAxisAngle(y, kPi))};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(walls.size());
    for (const renderer::Placement& p : walls) {
        instances.push_back({.mesh = quad, .material = white, .current = p, .previous = p});
    }
    const renderer::LightDesc spot{.type = renderer::LightType::Spot,
                                   .placement = placeAt({0.6, 0.9, 0.6}, {1.0F, 1.0F, 1.0F},
                                                        quatFromAxisAngle(x, -0.5F * kPi)),
                                   .intensity = 8000.0F,
                                   .innerConeAngle = 0.05F,
                                   .outerConeAngle = 0.055F};
    const renderer::LightDesc outside{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle(x, -0.4F * kPi)),
        .intensity = 50.0F};
    const std::array lights{spot, outside};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.9});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = std::span(lights).first(sun ? 2 : 1),
                                    .environment = {.radiance = {0.0F, 0.0F, 0.0F}}};
    const renderer::FrameTarget target{.extent = kGateExtent,
                                       .readbacks = renderer::Readback::Radiance};
    const std::vector<double> truth =
        radianceLuminance(renderConverge(*f.device, *f.renderer, frame, target, 4096));
    constexpr std::uint32_t kFrames = 128;
    constexpr std::uint32_t kTail = 32;
    double sum = 0.0;
    runTemporal(
        *f.device, *f.renderer, target, kFrames, [&](std::uint32_t) { return frame; },
        [&](std::uint32_t i) {
            return i >= kFrames - kTail ? renderer::Readback::Radiance : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            for (const double l : radianceLuminance(r)) {
                sum += l / kTail;
            }
        });
    // The error of one start varies by a third with its random sequence.
    constexpr std::uint32_t kStarts = 8;
    constexpr std::uint32_t kEarly = 4;
    double earlyError = 0.0;
    for (std::uint32_t start = 1; start <= kStarts; ++start) {
        runTemporal(
            *f.device, *f.renderer, target, kEarly, [&](std::uint32_t) { return frame; },
            [&](std::uint32_t i) {
                return i == kEarly - 1 ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                earlyError += blockError(radianceLuminance(r), truth) / kStarts;
            },
            start * kFrames);
    }
    double reference = 0.0;
    for (const double l : truth) {
        reference += l;
    }
    return {.ratio = sum / reference, .early = earlyError};
}

} // namespace

TEST_CASE("R-GI: a small bright patch lights its room in full") {
    const PatchRoom room = renderPatchRoom(false);
    MESSAGE("patch-lit room: mean ratio " << room.ratio << ", early block error " << room.early);
    CHECK(room.ratio >= 0.96);
    CHECK(room.ratio <= 1.04);
    // 0.112 on RADV; 0.135 without the widest À-Trous steps of the first frames.
    CHECK(room.early <= 0.122);
}

TEST_CASE("R-GI: NEE learns to leave out a sun that does not reach the room") {
    // The learned selection races on the GPU, so runs differ: early errors of 0.117 to 0.121 on
    // RADV, and 0.143 with the frame-wide selection. The cache holds few samples of the patch, so
    // the mean of the one long run wanders by some 5 %.
    const PatchRoom room = renderPatchRoom(true);
    MESSAGE("patch-lit room with a sun: mean ratio " << room.ratio << ", early block error "
                                                     << room.early);
    CHECK(room.ratio >= 0.9);
    CHECK(room.ratio <= 1.1);
    CHECK(room.early <= 0.13);
}

} // namespace kagami::test
