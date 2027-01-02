// SPDX-License-Identifier: Apache-2.0
// Radiance cache gates (docs/rendering.md §5.1): light that reaches the camera only after several
// bounces off one small, very bright patch.

#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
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
    // The error of one start varies by a third with its random sequence: with 8 starts the mean
    // still moved by 10 % from run to run.
    constexpr std::uint32_t kStarts = 48;
    constexpr std::uint32_t kEarly = 4;
    double reference = 0.0;
    for (const double l : truth) {
        reference += l;
    }
    REQUIRE(reference > 0.0);
    double earlyError = 0.0;
    double earlySquared = 0.0;
    for (std::uint32_t start = 1; start <= kStarts; ++start) {
        runTemporal(
            *f.device, *f.renderer, target, kEarly, [&](std::uint32_t) { return frame; },
            [&](std::uint32_t i) {
                return i == kEarly - 1 ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                const auto light = radianceLuminance(r);
                double energy = 0.0;
                for (const double l : light) {
                    energy += l;
                }
                const double error = blockError(light, truth);
                MESSAGE("sun ", sun, ", frame offset ", start * kFrames, ", frame 4 ratio ",
                        energy / reference, ", block error ", error);
                earlyError += error / kStarts;
                earlySquared += error * error / kStarts;
            },
            start * kFrames);
    }
    MESSAGE("sun ", sun, ", frame 4 block error stddev ",
            std::sqrt(std::max(0.0, earlySquared - (earlyError * earlyError))));
    return {.ratio = sum / reference, .early = earlyError};
}

} // namespace

TEST_CASE("R-GI: a small bright patch lights its room in full") {
    const PatchRoom room = renderPatchRoom(false);
    MESSAGE("patch-lit room: mean ratio " << room.ratio << ", early block error " << room.early);
    // 0.92 on RADV (2027-01-01): the network takes the rare rays that meet the patch for outliers.
    // 0.89 before the cache gave back what the bound of a ray takes (docs/rendering.md §5.2).
    CHECK(room.ratio >= 0.9);
    CHECK(room.ratio <= 1.04);
    CHECK(room.early <= 0.17); // 0.15, and 0.14 without the relief of surfaces (§7.5)
}

TEST_CASE("R-GI: a sun that does not reach the room costs it no light and little noise") {
    // The learned light selection races on the GPU, so runs differ. The cache holds few samples of
    // the patch, so the mean of the one long run wanders by some 5 %. On RADV (2027-01-01) the
    // ratio is 1.02 and the early error 0.15.
    const PatchRoom room = renderPatchRoom(true);
    MESSAGE("patch-lit room with a sun: mean ratio " << room.ratio << ", early block error "
                                                     << room.early);
    CHECK(room.ratio >= 0.9);
    CHECK(room.ratio <= 1.1);
    CHECK(room.early <= 0.17);
}

TEST_CASE("Converge disk cache separates driver builds with identical version strings") {
    rhi::AdapterInfo adapter{};
    reference_cache::Key original;
    original.add(adapter);
    adapter.pipelineCacheUuid.back() = 1;
    reference_cache::Key patched;
    patched.add(adapter);
    CHECK(original.hex() != patched.hex());
}

TEST_CASE("Converge disk cache keys fixture sources and frame settings") {
    const ScratchDir scratch("reference-cache");
    const auto fixture = scratch.path() / "fixture.hpp";
    std::ofstream(fixture) << "old fixture";
    const renderer::FrameDesc original{};
    const renderer::FrameTarget target{.extent = {16, 16}};
    unsigned renders = 0;
    const auto read = [&](const renderer::FrameDesc& frame, const renderer::FrameTarget& out) {
        reference_cache::Key key;
        reference_cache::addFrame(key, frame, out);
        key.addInput(scratch.path(), true);
        const auto path = scratch.path() / (key.hex() + ".bin");
        return reference_cache::get(path,
                                    [&] {
                                        return renderer::FrameReadback{
                                            .width = 16, .height = 16, .display = {++renders}};
                                    })
            .display.at(0);
    };
    const unsigned first = read(original, target);
    CHECK(first == 1);
    CHECK(read(original, target) == first);
    const auto checkChange = [&](const auto& change) {
        renderer::FrameDesc frame = original;
        change(frame);
        const unsigned before = renders;
        const unsigned updated = read(frame, target);
        CHECK(updated == before + 1);
        CHECK(read(frame, target) == updated);
    };
    checkChange([](auto& f) { f.camera.exposure = renderer::ExposureMode::Auto; });
    checkChange([](auto& f) {
        f.camera.exposure = renderer::ExposureMode::Auto;
        f.deltaSeconds = 0.1F;
    });
    checkChange([](auto& f) { f.camera.focalLength = 0.08F; });
    checkChange([](auto& f) { f.camera.fNumber = 2.8F; });
    checkChange([](auto& f) { f.camera.focusDistance = 2.0F; });
    checkChange([](auto& f) { f.camera.shutterAngle = 1.0F; });
    checkChange([](auto& f) { f.camera.bladeCount = 5; });
    checkChange([](auto& f) { f.camera.tiltShift = {0.1F, 0.2F}; });
    checkChange([](auto& f) { f.fog.density = 0.3F; });
    checkChange([](auto& f) { f.fog.heightFalloff = 0.2F; });
    checkChange([](auto& f) { f.fog.albedo = {0.5F, 0.5F, 0.5F}; });
    checkChange([](auto& f) { f.fog.g = 0.1F; });
    checkChange([](auto& f) { f.bloom = 0.1F; });
    checkChange([](auto& f) { f.flare = 0.2F; });
    checkChange([](auto& f) { f.vignette = 0.3F; });
    checkChange([](auto& f) { f.glare = 0.4F; });
    static constexpr std::array kDecals{renderer::DecalDesc{}};
    checkChange([](auto& f) { f.decals = kDecals; });
    const auto checkTarget = [&](const auto& change) {
        auto out = target;
        change(out);
        const unsigned before = renders;
        CHECK(read(original, out) == before + 1);
    };
    checkTarget([](auto& out) { out.testPattern = true; });
    checkTarget([](auto& out) {
        out.displayTransform = renderer::DisplayTransform{.look = renderer::DrtLook::Agx};
    });
    auto same = original;
    same.frameIndex = 42;
    same.resetHistory = true;
    same.giBlock = 4;
    CHECK(read(same, target) == first);
    auto sameTarget = target;
    sameTarget.displayTransform = renderer::DisplayTransform{};
    CHECK(read(original, sameTarget) == first);
    std::ofstream(fixture, std::ios::trunc) << "new fixture";
    const unsigned beforeFixture = renders;
    CHECK(read(original, target) == beforeFixture + 1);
}

TEST_CASE("Converge disk cache rerenders fog changes") {
    const ScratchDir scratch("converge-fog");
    const RendererFixture fixture;
    const renderer::FrameTarget target{.extent = {16, 16}};
    const auto id = fixture.addMaterial({.emissive = {20.0F, 0.0F, 0.0F}, .metallic = 0.0F});
    const auto placement = placeAt({0.0, 0.0, -2.0}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{.mesh = fixture.addMesh(makeQuad()),
                                                      .material = id,
                                                      .current = placement,
                                                      .previous = placement}};
    renderer::FrameDesc frame{.instances = instances};
    unsigned renders = 0;
    const auto read = [&] {
        reference_cache::Key key;
        reference_cache::addFrame(key, frame, target);
        return reference_cache::get(scratch.path() / (key.hex() + ".bin"), [&] {
            ++renders;
            return renderGateFrames(*fixture.device, *fixture.renderer, frame, target, 1,
                                    renderer::Accumulation::Converge, 0,
                                    renderer::Accumulation::Converge);
        });
    };
    const auto clear = read();
    REQUIRE_FALSE(clear.radiance.empty());
    CHECK(read().radiance == clear.radiance);
    CHECK(renders == 1);
    frame.fog.density = 0.3F;
    const auto fog = read();
    REQUIRE_FALSE(fog.radiance.empty());
    CHECK(read().radiance == fog.radiance);
    CHECK(renders == 2);
}

} // namespace kagami::test
