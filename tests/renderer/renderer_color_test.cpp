// SPDX-License-Identifier: Apache-2.0
// Output-path tests (docs/prototype.md A5c, A10): ACES 2.0 against OpenColorIO references,
// DRT presets, AgX and vignette (docs/rendering.md §10.3, §11), neutrality of a white surface
// under a D65 sun, PQ test-pattern levels and scRGB encoding.

#include "renderer_fixtures.hpp"

#include <kagami/core/agx.hpp>
#include <kagami/core/color.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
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

struct GridOptions {
    rhi::DisplayEncoding encoding = rhi::DisplayEncoding::Sdr;
    std::optional<renderer::DisplayTransform> transform;
    float vignette = 0.0F;
    float emissionScale = 1.0F;
};

[[nodiscard]] renderer::FrameReadback renderEmissiveGrid(const RendererFixture& f,
                                                         const GridOptions& options) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    std::array<renderer::InstanceDesc, kAcesReferences.size()> instances{};
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const renderer::MaterialId material =
            f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                           .emissive = {kAcesReferences[i].emission[0] * options.emissionScale,
                                        kAcesReferences[i].emission[1] * options.emissionScale,
                                        kAcesReferences[i].emission[2] * options.emissionScale},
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
                                    .accumulation = renderer::Accumulation::Converge,
                                    .vignette = options.vignette};
    return f.render(frame, {.extent = kExtent,
                            .encoding = options.encoding,
                            .readbacks = Readback::Display,
                            .displayTransform = options.transform});
}

/// ST.2084 inverse EOTF: cd/m^2 -> 10-bit code.
[[nodiscard]] int pqEncode(double nits) {
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = 2523.0 / 4096.0 * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = 2413.0 / 4096.0 * 32.0;
    constexpr double kC3 = 2392.0 / 4096.0 * 32.0;
    const double y = std::pow(std::max(nits, 0.0) / 10000.0, kM1);
    return static_cast<int>(
        std::lround(1023.0 * std::pow((kC1 + (kC2 * y)) / (1.0 + (kC3 * y)), kM2)));
}

[[nodiscard]] int srgbEncode(double linear) {
    const double v = std::clamp(linear, 0.0, 1.0);
    const double encoded = v <= 0.0031308 ? 12.92 * v : (1.055 * std::pow(v, 1.0 / 2.4)) - 0.055;
    return static_cast<int>(std::lround(255.0 * encoded));
}

} // namespace

TEST_CASE("ACES 2.0 output transform matches OpenColorIO (SDR and HDR10)") {
    for (const auto encoding : {rhi::DisplayEncoding::Sdr, rhi::DisplayEncoding::Hdr10}) {
        const bool hdr = encoding == rhi::DisplayEncoding::Hdr10;
        CAPTURE(hdr);
        const RendererFixture f;
        const auto r = renderEmissiveGrid(f, {.encoding = encoding});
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

TEST_CASE("DRT presets: ACES 2.0 P3-D65 HDR 500/1000/2000/4000 matches OpenColorIO") {
    struct PresetReference {
        renderer::DrtPreset preset;
        std::array<std::array<int, 3>, 5> hdr; ///< 10-bit PQ codes, Rec.2020 encoding.
    };
    // PyOpenColorIO 2.6.0 builtins 'ACES-OUTPUT - ACES2065-1_to_CIE-XYZ-D65 -
    // HDR-{500,1000,2000,4000}nit-P3-D65_2.0' as above, for kAcesReferences 0, 2, 4, 5 and 6.
    constexpr std::array<std::size_t, 5> kIndices{0, 2, 4, 5, 6};
    constexpr std::array<PresetReference, 4> kPresets{{
        {renderer::DrtPreset::Hdr500,
         {{{329, 329, 329}, {615, 615, 615}, {441, 319, 294}, {379, 448, 330}, {275, 272, 480}}}},
        {renderer::DrtPreset::Hdr1000,
         {{{337, 337, 337}, {655, 655, 655}, {450, 328, 303}, {389, 459, 339}, {284, 282, 488}}}},
        {renderer::DrtPreset::Hdr2000,
         {{{344, 344, 344}, {685, 685, 685}, {457, 337, 312}, {399, 468, 348}, {294, 292, 494}}}},
        {renderer::DrtPreset::Hdr4000,
         {{{350, 350, 350}, {707, 707, 707}, {467, 339, 312}, {402, 477, 348}, {297, 295, 502}}}},
    }};
    const RendererFixture f;
    for (const PresetReference& preset : kPresets) {
        CAPTURE(static_cast<int>(preset.preset));
        const auto r = renderEmissiveGrid(
            f, {.encoding = rhi::DisplayEncoding::Hdr10,
                .transform = renderer::drtPreset(preset.preset, renderer::DrtLook::Aces, 0.0, {})});
        for (std::size_t k = 0; k < kIndices.size(); ++k) {
            const std::size_t i = kIndices[k];
            const std::array<int, 3> code = displayCode(r, kGridPixels[i % 3], kGridPixels[i / 3]);
            for (std::size_t c = 0; c < 3; ++c) {
                CAPTURE(i);
                CAPTURE(c);
                CHECK(std::abs(code[c] - preset.hdr[k][c]) <= 1);
            }
        }
    }
}

TEST_CASE("DRT presets: Matched clamps the display peak; SDR rejects an HDR transform") {
    using renderer::DrtLook;
    using renderer::DrtPreset;
    const auto bright = renderer::drtPreset(DrtPreset::Matched, DrtLook::Agx, 10000.0, {});
    CHECK(bright.peakNits == 4000.0F);
    CHECK(bright.limiting == color::kP3D65);
    CHECK(bright.look == DrtLook::Agx);
    const auto dim = renderer::drtPreset(DrtPreset::Matched, DrtLook::Aces, 250.0, color::kRec2020);
    CHECK(dim.peakNits == 400.0F);
    CHECK(dim.limiting == color::kRec2020);

    const RendererFixture f;
    const renderer::CameraDesc camera = cameraAt({});
    const auto hdr = renderer::drtPreset(DrtPreset::Hdr1000, DrtLook::Aces, 0.0, {});
    const auto result = f.renderer->renderFrame(
        {.camera = camera, .previousCamera = camera},
        {.extent = kExtent, .encoding = rhi::DisplayEncoding::Sdr, .displayTransform = hdr});
    REQUIRE_FALSE(result.has_value());
    CHECK((result.error().code == ErrorCode::InvalidArgument));
}

TEST_CASE("AgX: SDR and AgX-HDR output matches the CPU reference within one code") {
    const RendererFixture f;
    for (const auto encoding : {rhi::DisplayEncoding::Sdr, rhi::DisplayEncoding::Hdr10}) {
        const bool hdr = encoding == rhi::DisplayEncoding::Hdr10;
        CAPTURE(hdr);
        const auto preset = hdr ? renderer::DrtPreset::Hdr1000Rec2020 : renderer::DrtPreset::Sdr;
        const auto r = renderEmissiveGrid(
            f, {.encoding = encoding,
                .transform = renderer::drtPreset(preset, renderer::DrtLook::Agx, 0.0, {})});
        for (std::size_t i = 0; i < kAcesReferences.size(); ++i) {
            const auto& e = kAcesReferences[i].emission;
            const Vec3d scene = color::kRec709ToRec2020 * Vec3d{e[0], e[1], e[2]};
            const Vec3d sdr = color::rgbToRgb(color::kRec2020, color::kRec709) * color::agx(scene);
            const Vec3d nits = color::agxHdr(scene, 1000.0);
            const std::array expected =
                hdr ? std::array{pqEncode(nits.x), pqEncode(nits.y), pqEncode(nits.z)}
                    : std::array{srgbEncode(sdr.x), srgbEncode(sdr.y), srgbEncode(sdr.z)};
            const std::array<int, 3> code = displayCode(r, kGridPixels[i % 3], kGridPixels[i / 3]);
            for (std::size_t c = 0; c < 3; ++c) {
                CAPTURE(i);
                CAPTURE(c);
                CHECK(std::abs(code[c] - expected[c]) <= 1);
            }
        }
    }
}

TEST_CASE("Vignette: a corner pixel matches its emission scaled by cos^4; the center is kept") {
    const RendererFixture f;
    const auto plain = renderEmissiveGrid(f, {.encoding = rhi::DisplayEncoding::Hdr10});
    const auto vignetted =
        renderEmissiveGrid(f, {.encoding = rhi::DisplayEncoding::Hdr10, .vignette = 1.0F});
    // Pixel (19, 19) of the 96^2 target, 1 rad vertical field of view.
    const double slope = ((19.5 / 48.0) - 1.0) * std::tan(0.5);
    const double cosine2 = 1.0 / (1.0 + (2.0 * slope * slope));
    const auto scaled =
        renderEmissiveGrid(f, {.encoding = rhi::DisplayEncoding::Hdr10,
                               .emissionScale = static_cast<float>(cosine2 * cosine2)});
    const std::array<int, 3> corner = displayCode(vignetted, 19, 19);
    const std::array<int, 3> reference = displayCode(scaled, 19, 19);
    const std::array<int, 3> unscaled = displayCode(plain, 19, 19);
    for (std::size_t c = 0; c < 3; ++c) {
        CAPTURE(c);
        CHECK(std::abs(corner[c] - reference[c]) <= 1);
        CHECK(corner[c] < unscaled[c]);
    }
    // The center pixel is half a pixel off the axis: cos^4 = 1 - 2e-4, within one code.
    const std::array<int, 3> center = displayCode(vignetted, 48, 48);
    const std::array<int, 3> unvignetted = displayCode(plain, 48, 48);
    for (std::size_t c = 0; c < 3; ++c) {
        CHECK(std::abs(center[c] - unvignetted[c]) <= 1);
    }
}

} // namespace kagami::test
