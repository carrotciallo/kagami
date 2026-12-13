// SPDX-License-Identifier: Apache-2.0
// Output-path tests (docs/prototype.md A5c, A10): ACES 2.0 against OpenColorIO references,
// neutrality of a white surface under a D65 sun, PQ test-pattern levels, and bloom and flare
// energy conservation (docs/rendering.md §11).

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 96, .height = 96};
/// EV100 whose exposure 1 / (1.2 * 2^EV100) is exactly 1.
constexpr float kUnitExposureEv = -0.26303440583379F; // -log2(1.2)

struct AcesReference {
    std::array<float, 3> emission; ///< Linear Rec.709 scene radiance at exposure 1.
    std::array<int, 3> sdr;        ///< 8-bit sRGB code of the SDR 100 nit Rec.709 output.
    std::array<int, 3> hdr;        ///< 10-bit PQ code of the HDR10 1000 nit Rec.2020 output.
};

// PyOpenColorIO 2.6.0 builtins 'ACES-OUTPUT - ACES2065-1_to_CIE-XYZ-D65 -
// {SDR-100nit-REC709, HDR-1000nit-REC2020}_2.0' on the Bradford-adapted AP0 of each emission;
// XYZ converted to the display primaries, Y = 1 at 100 cd/m^2, then sRGB / ST.2084 encoded.
constexpr std::array<AcesReference, 9> kAcesReferences{{
    {{0.18F, 0.18F, 0.18F}, {89, 89, 89}, {337, 337, 337}},
    {{1.0F, 1.0F, 1.0F}, {180, 180, 180}, {526, 526, 526}},
    {{4.0F, 4.0F, 4.0F}, {229, 229, 229}, {655, 655, 655}},
    {{0.02F, 0.02F, 0.02F}, {10, 10, 10}, {110, 110, 110}},
    {{0.8F, 0.1F, 0.1F}, {183, 68, 68}, {450, 328, 303}},
    {{0.1F, 0.6F, 0.1F}, {78, 157, 77}, {389, 459, 339}},
    {{0.05F, 0.1F, 0.9F}, {37, 60, 195}, {284, 282, 488}},
    {{2.0F, 1.5F, 0.2F}, {217, 201, 131}, {581, 570, 459}},
    {{16.0F, 8.0F, 4.0F}, {251, 242, 236}, {719, 705, 688}},
}};

[[nodiscard]] std::array<int, 3> displayCode(const renderer::FrameReadback& r, std::uint32_t x,
                                             std::uint32_t y) {
    const std::uint32_t word = r.display[(std::size_t{y} * r.width) + x];
    if (r.encoding == rhi::DisplayEncoding::Hdr10) {
        return {static_cast<int>(word & 0x3FFU), static_cast<int>((word >> 10U) & 0x3FFU),
                static_cast<int>((word >> 20U) & 0x3FFU)};
    }
    return {static_cast<int>(word & 0xFFU), static_cast<int>((word >> 8U) & 0xFFU),
            static_cast<int>((word >> 16U) & 0xFFU)};
}

/// ST.2084 EOTF: 10-bit code -> cd/m^2.
[[nodiscard]] double pqDecode(int code) {
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = 2523.0 / 4096.0 * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = 2413.0 / 4096.0 * 32.0;
    constexpr double kC3 = 2392.0 / 4096.0 * 32.0;
    const double e = std::pow(static_cast<double>(code) / 1023.0, 1.0 / kM2);
    return 10000.0 * std::pow(std::max(e - kC1, 0.0) / (kC2 - (kC3 * e)), 1.0 / kM1);
}

/// Pixel centers of a 3x3 grid of 0.8 m quads at x, y in {-1, 0, 1}, seen from 3 m away.
constexpr std::array<std::uint32_t, 3> kGridPixels{19, 48, 77};

[[nodiscard]] renderer::FrameReadback renderEmissiveGrid(const RendererFixture& f,
                                                         rhi::DisplayEncoding encoding) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    std::array<renderer::InstanceDesc, kAcesReferences.size()> instances{};
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const renderer::MaterialId material =
            f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                           .emissive = kAcesReferences[i].emission,
                           .metallic = 0.0F});
        const std::size_t columnIndex = i % 3;
        const std::size_t rowIndex = i / 3;
        const double column = static_cast<double>(columnIndex) - 1.0;
        const double row = 1.0 - static_cast<double>(rowIndex);
        const renderer::Placement place = placeAt({column, row, 0.0}, {0.8F, 0.8F, 1.0F});
        instances[i] = {.mesh = quad, .material = material, .current = place, .previous = place};
    }
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    camera.ev100 = kUnitExposureEv;
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .directLighting = false,
                                    .indirectLighting = false,
                                    .accumulation = renderer::Accumulation::Converge};
    return f.render(frame,
                    {.extent = kExtent, .encoding = encoding, .readbacks = Readback::Display});
}

} // namespace

TEST_CASE("ACES 2.0 output transform matches OpenColorIO (SDR and HDR10)") {
    for (const auto encoding : {rhi::DisplayEncoding::Sdr, rhi::DisplayEncoding::Hdr10}) {
        const bool hdr = encoding == rhi::DisplayEncoding::Hdr10;
        CAPTURE(hdr);
        const RendererFixture f;
        const auto r = renderEmissiveGrid(f, encoding);
        for (std::size_t i = 0; i < kAcesReferences.size(); ++i) {
            const std::array<int, 3> code = displayCode(r, kGridPixels[i % 3], kGridPixels[i / 3]);
            const std::array<int, 3>& expected =
                hdr ? kAcesReferences[i].hdr : kAcesReferences[i].sdr;
            for (std::size_t c = 0; c < 3; ++c) {
                CAPTURE(i);
                CAPTURE(c);
                // One code of tolerance: float vs. OCIO's reference math and rounding.
                CHECK(std::abs(code[c] - expected[c]) <= 1);
            }
        }
    }
}

TEST_CASE("A5c: a white surface under a D65 sun stays neutral in 8-bit SDR") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial({.metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = white, .current = place, .previous = place}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 2.0F}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    camera.ev100 = kUnitExposureEv;
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Display}, 2);
    const std::array<int, 3> code = displayCode(r, 48, 48);
    CHECK(code[0] > 40); // Mid-tone, not black or clipped.
    CHECK(code[0] < 240);
    CHECK(std::max({std::abs(code[0] - code[1]), std::abs(code[1] - code[2]),
                    std::abs(code[0] - code[2])}) <= 1);
}

TEST_CASE("A10: the HDR10 test pattern decodes to 100/203/400/1000 cd/m^2 within 2 %") {
    const RendererFixture f;
    const renderer::CameraDesc camera = cameraAt({});
    const auto r = f.render({.camera = camera, .previousCamera = camera},
                            {.extent = kExtent,
                             .encoding = rhi::DisplayEncoding::Hdr10,
                             .readbacks = Readback::Display,
                             .testPattern = true});
    constexpr std::array kBands{100.0, 203.0, 400.0, 1000.0};
    for (std::size_t band = 0; band < kBands.size(); ++band) {
        const auto x = static_cast<std::uint32_t>((band * kExtent.width / 4) + (kExtent.width / 8));
        for (const int code : displayCode(r, x, 48)) {
            CAPTURE(band);
            CHECK(std::abs(pqDecode(code) - kBands[band]) <= 0.02 * kBands[band]);
        }
    }
}

TEST_CASE("Bloom conserves the mean scene radiance within 1 % and spreads a bright emitter") {
    // 480x270 runs odd levels (135, 17, 9, 5). Far smaller images lose energy that the coarsest
    // levels smear past the border.
    constexpr platform::Extent kBloomExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {1000.0F, 1000.0F, 1000.0F}});
    const renderer::Placement place = placeAt({}, {0.2F, 0.2F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kBloomExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target);
    frame.bloom = 0.5F;
    const auto bloomed = f.render(frame, target);
    REQUIRE(plain.radiance.size() == bloomed.radiance.size());

    double plainSum = 0.0;
    double bloomedSum = 0.0;
    for (std::size_t i = 0; i < plain.radiance.size(); i += 4) {
        plainSum += plain.radiance[i + 1];
        bloomedSum += bloomed.radiance[i + 1];
    }
    CAPTURE(plainSum);
    CAPTURE(bloomedSum);
    CHECK(plainSum > 0.0);
    CHECK(std::abs(bloomedSum - plainSum) <= 0.01 * plainSum);

    // The emitter spans about 16 px. 24 px off its edge: black without bloom, lit by its halo with
    // it; the emitter's center loses energy to the halo.
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kBloomExtent.width) + x) * 4) + 1];
    };
    CHECK(green(plain, 240 + 32, 135) == 0.0F);
    CHECK(green(bloomed, 240 + 32, 135) > 0.0F);
    CHECK(green(bloomed, 240, 135) < green(plain, 240, 135));
}

TEST_CASE("Flare ghosts keep the scene radiance within 1 % and mirror an off-axis emitter") {
    constexpr platform::Extent kFlareExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {1000.0F, 1000.0F, 1000.0F}});
    // About 60 px right of the center: ghosts at -120, -60, -30 and +36 px stay on screen.
    const renderer::Placement place = placeAt({0.73, 0.0, 0.0}, {0.2F, 0.2F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = emitter, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kFlareExtent, .readbacks = Readback::Radiance};
    const auto plain = f.render(frame, target);
    frame.flare = 0.5F;
    const auto flared = f.render(frame, target);
    REQUIRE(plain.radiance.size() == flared.radiance.size());

    double plainSum = 0.0;
    double flaredSum = 0.0;
    for (std::size_t i = 0; i < plain.radiance.size(); i += 4) {
        plainSum += plain.radiance[i + 1];
        flaredSum += flared.radiance[i + 1];
    }
    CAPTURE(plainSum);
    CAPTURE(flaredSum);
    CHECK(plainSum > 0.0);
    CHECK(std::abs(flaredSum - plainSum) <= 0.01 * plainSum);

    // The s = -1 ghost mirrors the emitter through the center; the emitter loses energy to it.
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kFlareExtent.width) + x) * 4) + 1];
    };
    CHECK(green(plain, 240 - 60, 135) == 0.0F);
    CHECK(green(flared, 240 - 60, 135) > 0.0F);
    CHECK(green(flared, 240 + 60, 135) < green(plain, 240 + 60, 135));
}

} // namespace kagami::test
