// SPDX-License-Identifier: Apache-2.0
// Output-path tests (docs/prototype.md A5c, A10): ACES 2.0 against OpenColorIO references,
// neutrality of a white surface under a D65 sun, PQ test-pattern levels, bloom and flare
// energy conservation, depth of field and motion blur (docs/rendering.md §11).

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <numbers>
#include <vector>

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

/// Display bytes of `r` for ldr_flip (RGBA8 words, little-endian).
[[nodiscard]] std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& r) {
    std::vector<std::uint8_t> out;
    out.reserve(r.display.size() * 4);
    for (const std::uint32_t word : r.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            out.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return out;
}

/// A camera at the origin looking down -Z through an f/1, 50 mm lens focused at 1 m.
[[nodiscard]] renderer::CameraDesc lensCamera() {
    renderer::CameraDesc camera = cameraAt({});
    camera.ev100 = kUnitExposureEv;
    camera.fNumber = 1.0F;
    camera.focusDistance = 1.0F;
    return camera;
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

namespace {

/// An IEEE binary16 value.
[[nodiscard]] double halfToDouble(std::uint16_t h) {
    const std::uint32_t bits = h;
    const auto exponent = static_cast<int>((bits >> 10U) & 0x1FU);
    const auto mantissa = static_cast<int>(bits & 0x3FFU);
    const double sign = (bits & 0x8000U) != 0 ? -1.0 : 1.0;
    if (exponent == 0) {
        return sign * std::ldexp(mantissa, -24);
    }
    return sign * std::ldexp(1024 + mantissa, exponent - 25);
}

/// Channel c (0..2) of an scRGB (RGBA16F) display pixel.
[[nodiscard]] double scrgbAt(const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y,
                             std::size_t c) {
    const std::size_t word = (((std::size_t{y} * r.width) + x) * 2) + (c / 2);
    const auto bits = static_cast<std::uint16_t>(r.display.at(word) >> ((c % 2) * 16));
    return halfToDouble(bits);
}

} // namespace

TEST_CASE("scRGB: the test pattern reads back as nits / 80 within 0.5 %" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const renderer::CameraDesc camera = cameraAt({});
    const auto r = f.render({.camera = camera, .previousCamera = camera},
                            {.extent = kExtent,
                             .encoding = rhi::DisplayEncoding::Scrgb,
                             .readbacks = Readback::Display,
                             .testPattern = true});
    REQUIRE(r.display.size() == std::size_t{kExtent.width} * kExtent.height * 2);
    constexpr std::array kBands{100.0, 203.0, 400.0, 1000.0};
    for (std::size_t band = 0; band < kBands.size(); ++band) {
        const auto x = static_cast<std::uint32_t>((band * kExtent.width / 4) + (kExtent.width / 8));
        for (std::size_t c = 0; c < 3; ++c) {
            const double expected = kBands[band] / 80.0;
            const double value = scrgbAt(r, x, 48, c);
            CAPTURE(band);
            CAPTURE(c);
            CAPTURE(value);
            CHECK(std::abs(value - expected) <= 0.005 * expected);
        }
    }
}

TEST_CASE("scRGB: a Rec.2020 green outside Rec.709 encodes with negative red and blue" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId green = f.addMaterial({.emissive = {0.0F, 0.2F, 0.0F}});
    const renderer::Placement place = placeAt({}, {4.0F, 4.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = green, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const auto r = f.render({.camera = camera,
                             .previousCamera = camera,
                             .instances = instances,
                             .accumulation = renderer::Accumulation::Converge},
                            {.extent = kExtent,
                             .encoding = rhi::DisplayEncoding::Scrgb,
                             .readbacks = Readback::Display},
                            2);
    const std::uint32_t cx = kExtent.width / 2;
    const std::uint32_t cy = kExtent.height / 2;
    CAPTURE(scrgbAt(r, cx, cy, 0));
    CAPTURE(scrgbAt(r, cx, cy, 1));
    CAPTURE(scrgbAt(r, cx, cy, 2));
    CHECK(scrgbAt(r, cx, cy, 1) > 0.01);
    CHECK(scrgbAt(r, cx, cy, 0) < 0.0);
    CHECK(scrgbAt(r, cx, cy, 2) < 0.0);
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

TEST_CASE("DoF: a plane in focus keeps FLIP <= 0.01 against the image without DoF") {
    constexpr platform::Extent kDofExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId dim = f.addMaterial({.emissive = {0.1F, 0.1F, 0.1F}});
    const renderer::MaterialId bright = f.addMaterial({.emissive = {0.5F, 0.5F, 0.5F}});
    std::vector<renderer::InstanceDesc> instances;
    const renderer::Placement wall = placeAt({0.0, 0.0, -1.0}, {4.0F, 4.0F, 1.0F});
    instances.push_back({.mesh = quad, .material = dim, .current = wall, .previous = wall});
    for (int i = -4; i <= 4; ++i) { // 2 cm stripes, 1 mm in front of the wall.
        const renderer::Placement stripe = placeAt({0.08 * i, 0.0, -0.999}, {0.02F, 0.6F, 1.0F});
        instances.push_back(
            {.mesh = quad, .material = bright, .current = stripe, .previous = stripe});
    }
    renderer::FrameDesc frame{.camera = cameraAt({}),
                              .previousCamera = cameraAt({}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    frame.camera.ev100 = kUnitExposureEv;
    frame.previousCamera = frame.camera;
    const renderer::FrameTarget target{.extent = kDofExtent, .readbacks = Readback::Display};
    const auto sharp = f.render(frame, target);
    frame.camera = lensCamera();
    frame.previousCamera = frame.camera;
    const auto focused = f.render(frame, target);
    const double flip =
        meanFlip(displayBytes(sharp), displayBytes(focused), kDofExtent.width, kDofExtent.height);
    CAPTURE(flip);
    CHECK(flip <= 0.01);
}

TEST_CASE("DoF: far and near emitters blur by their CoC; an emitter in focus stays sharp") {
    constexpr platform::Extent kDofExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F}});
    // CoC radius scale 0.05 * 270 / (4 tan 0.5) = 6.2 px: the far emitter at 10 m blurs by 5.9 px,
    // the near one at 0.3 m by 15 px, the one at 1 m not at all.
    const std::array placements{placeAt({-0.2, 0.0, -1.0}, {0.1F, 0.1F, 1.0F}),
                                placeAt({3.0, 0.0, -10.0}, {1.0F, 1.0F, 1.0F}),
                                placeAt({0.0, 0.06, -0.3}, {0.02F, 0.02F, 1.0F})};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(placements.size());
    for (const renderer::Placement& p : placements) {
        instances.push_back({.mesh = quad, .material = emitter, .current = p, .previous = p});
    }
    renderer::FrameDesc frame{.camera = cameraAt({}),
                              .previousCamera = cameraAt({}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kDofExtent, .readbacks = Readback::Radiance};
    const auto sharp = f.render(frame, target);
    frame.camera = lensCamera();
    frame.previousCamera = frame.camera;
    const auto blurred = f.render(frame, target);
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kDofExtent.width) + x) * 4) + 1];
    };

    // In focus (around x = 191): every pixel of its neighborhood within 1 %.
    for (std::uint32_t y = 115; y < 155; ++y) {
        for (std::uint32_t x = 165; x < 215; ++x) {
            CAPTURE(x);
            CAPTURE(y);
            REQUIRE(std::abs(green(blurred, x, y) - green(sharp, x, y)) <=
                    0.01F * std::max(green(sharp, x, y), 1.0F));
        }
    }
    // Far (x from about 302): 3 px past its right edge, dark when sharp and lit when blurred.
    std::uint32_t farEdge = 260;
    while (green(sharp, farEdge + 1, 135) > 0.0F) {
        ++farEdge;
    }
    while (green(sharp, farEdge + 1, 135) == 0.0F && farEdge < 400) {
        ++farEdge;
    }
    while (green(sharp, farEdge + 1, 135) > 0.0F) {
        ++farEdge;
    }
    CAPTURE(farEdge);
    REQUIRE(farEdge < 400);
    CHECK(green(sharp, farEdge + 3, 135) == 0.0F);
    CHECK(green(blurred, farEdge + 3, 135) > 0.0F);
    // Near (around y = 86): 8 px above its top edge.
    std::uint32_t nearTop = 0;
    while (green(sharp, 240, nearTop) == 0.0F && nearTop < 120) {
        ++nearTop;
    }
    CAPTURE(nearTop);
    REQUIRE(nearTop > 20);
    REQUIRE(nearTop < 120);
    CHECK(green(sharp, 240, nearTop - 8) == 0.0F);
    CHECK(green(blurred, 240, nearTop - 8) > 0.0F);
}

TEST_CASE("Motion blur: a static scene is unchanged; a moving emitter smears along its motion, "
          "keeping its energy within 1 %") {
    constexpr platform::Extent kBlurExtent{.width = 480, .height = 270};
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId emitter = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F}});
    // 0.2 m at 3 m is about 16 px; the previous frame had it 0.4 m (about 33 px) to the left.
    const renderer::Placement now = placeAt({}, {0.2F, 0.2F, 1.0F});
    const renderer::Placement before = placeAt({-0.4, 0.0, 0.0}, {0.2F, 0.2F, 1.0F});
    std::array instances{
        renderer::InstanceDesc{.mesh = quad, .material = emitter, .current = now, .previous = now}};
    renderer::FrameDesc frame{.camera = cameraAt({0.0, 0.0, 3.0}),
                              .previousCamera = cameraAt({0.0, 0.0, 3.0}),
                              .instances = instances,
                              .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kBlurExtent, .readbacks = Readback::Radiance};
    const auto still = f.render(frame, target);
    frame.camera.shutterAngle = std::numbers::pi_v<float>; // 180 degrees: half the motion.
    const auto stillShutter = f.render(frame, target);
    CHECK(stillShutter.radiance == still.radiance);

    instances[0].previous = before;
    frame.camera.shutterAngle = 0.0F;
    const auto sharp = f.render(frame, target);
    frame.camera.shutterAngle = std::numbers::pi_v<float>;
    const auto blurred = f.render(frame, target);
    const auto green = [&](const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
        return r.radiance[(((std::size_t{y} * kBlurExtent.width) + x) * 4) + 1];
    };
    std::uint32_t right = 240;
    while (green(sharp, right + 1, 135) > 0.0F) {
        ++right;
    }
    std::uint32_t top = 135;
    while (green(sharp, 240, top - 1) > 0.0F) {
        --top;
    }
    CAPTURE(right);
    CAPTURE(top);
    // Along the motion: lit 6 px past the edge (the blur reaches about 8 px). Across it: unchanged.
    CHECK(green(sharp, right + 6, 135) == 0.0F);
    CHECK(green(blurred, right + 6, 135) > 0.0F);
    CHECK(green(blurred, 240, top - 3) == green(sharp, 240, top - 3));
    double sharpSum = 0.0;
    double blurredSum = 0.0;
    for (std::size_t i = 0; i < sharp.radiance.size(); i += 4) {
        sharpSum += sharp.radiance[i + 1];
        blurredSum += blurred.radiance[i + 1];
    }
    CAPTURE(sharpSum);
    CAPTURE(blurredSum);
    CHECK(std::abs(blurredSum - sharpSum) <= 0.01 * sharpSum);
}

} // namespace kagami::test
