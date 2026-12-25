// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/agx.hpp>
#include <kagami/core/color.hpp>
#include <kagami/core/math.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace {

using doctest::Approx;

void checkVec(const kagami::Vec3& actual, const kagami::Vec3& expected, double eps = 1e-6) {
    CHECK(actual.x == Approx(expected.x).epsilon(eps));
    CHECK(actual.y == Approx(expected.y).epsilon(eps));
    CHECK(actual.z == Approx(expected.z).epsilon(eps));
}

void checkMatrix(const kagami::Mat3d& actual, const std::array<std::array<double, 3>, 3>& expected,
                 double tolerance) {
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            CAPTURE(i);
            CAPTURE(j);
            CHECK(std::abs(actual.m.at(i).at(j) - expected.at(i).at(j)) < tolerance);
        }
    }
}

} // namespace

TEST_CASE("Quaternion rotation follows the right-hand rule in a +Y-up frame") {
    const auto yaw90 = kagami::quatFromAxisAngle({0, 1, 0}, kagami::kPi / 2);
    // Turning left by 90 degrees about +Y moves the -Z forward axis onto -X.
    const kagami::Vec3 forward{0, 0, -1};
    const kagami::Vec3 rotated = kagami::rotate(yaw90, forward);
    CHECK(rotated.x == Approx(-1.0));
    CHECK(std::abs(rotated.y) < 1e-6);
    CHECK(std::abs(rotated.z) < 1e-6);

    const auto pitch = kagami::quatFromAxisAngle({1, 0, 0}, 0.3F);
    const auto combined = yaw90 * pitch; // pitch first, then yaw
    checkVec(kagami::rotate(combined, forward),
             kagami::rotate(yaw90, kagami::rotate(pitch, forward)));
    checkVec(kagami::rotate(kagami::conjugate(yaw90), rotated), forward);
}

TEST_CASE("Infinite reverse-Z projection maps near to 1 and infinity to 0") {
    const float nearPlane = 0.1F;
    const auto proj = kagami::makeInfiniteReverseZPerspective(1.0F, 16.0F / 9.0F, nearPlane);

    const auto atNear = proj * kagami::Vec4{0, 0, -nearPlane, 1};
    CHECK(atNear.z / atNear.w == Approx(1.0));
    const auto far = proj * kagami::Vec4{0, 0, -1.0e7F, 1};
    CHECK(far.z / far.w == Approx(0.0).epsilon(1e-6));
    CHECK(far.z / far.w > 0.0F);

    // Vulkan NDC +Y is down: a point above the view axis lands at negative NDC y.
    const auto above = proj * kagami::Vec4{0, 1, -5, 1};
    CHECK(above.y / above.w < 0.0F);
}

TEST_CASE("Orthographic reverse-Z projection maps its range to [1, 0] and keeps sizes") {
    const auto proj = kagami::makeReverseZOrthographic(4.0F, 2.0F, 0.5F, 100.0F);
    const auto atNear = proj * kagami::Vec4{0, 0, -0.5F, 1};
    CHECK(atNear.z == Approx(1.0));
    CHECK(atNear.w == 1.0F);
    CHECK((proj * kagami::Vec4{0, 0, -100.0F, 1}).z == Approx(0.0).epsilon(1e-6));
    for (const float depth : {-1.0F, -90.0F}) {
        // The upper right corner of a view 8 m wide and 4 m high; Vulkan NDC +Y is down.
        const auto corner = proj * kagami::Vec4{4, 2, depth, 1};
        CHECK(corner.x == Approx(1.0));
        CHECK(corner.y == Approx(-1.0));
    }
}

TEST_CASE("View matrix inverts the camera transform") {
    const auto rotation = kagami::quatFromAxisAngle(kagami::normalize(kagami::Vec3{1, 2, 3}), 0.7F);
    const kagami::Vec3 position{4, -2, 9};
    const auto view = kagami::makeViewMatrix(rotation, position);
    const auto world = kagami::makeRigidTransform(rotation, position);
    const auto product = view * world;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& row = product.rows.at(i);
        const std::array<float, 4> values{row.x, row.y, row.z, row.w};
        for (std::size_t j = 0; j < 4; ++j) {
            CHECK(values.at(j) == Approx(i == j ? 1.0 : 0.0).epsilon(1e-5));
        }
    }
}

TEST_CASE("Camera-relative conversion keeps millimetre precision 100 km from the origin") {
    const kagami::Vec3d camera{100'000.0, 25.0, -100'000.0};
    const kagami::Vec3d point{100'000.001, 25.5, -99'999.999};
    const kagami::Vec3 relative = kagami::toCameraRelative(point, camera);
    CHECK(relative.x == Approx(0.001).epsilon(1e-4));
    CHECK(relative.y == Approx(0.5));
    CHECK(relative.z == Approx(0.001).epsilon(1e-4));
}

TEST_CASE("Rec.709 to Rec.2020 matches ITU-R BT.2087") {
    checkMatrix(kagami::color::kRec709ToRec2020,
                {{{0.6274, 0.3293, 0.0433}, {0.0691, 0.9195, 0.0114}, {0.0164, 0.0880, 0.8956}}},
                1e-4);
}

TEST_CASE("Rec.2020 to AP0 matches the OpenColorIO ACES config (Bradford D65 -> ACES white)") {
    checkMatrix(kagami::color::kRec2020ToAp0,
                {{{0.679086, 0.157701, 0.163213},
                  {0.0460020, 0.859055, 0.0949433},
                  {-0.000573943, 0.0284678, 0.972106}}},
                1e-6);
}

TEST_CASE("XYZ to Rec.2020 matches the ITU-R BT.2020 primaries and D65 white") {
    checkMatrix(kagami::color::kXyzToRec2020,
                {{{1.7166512, -0.3556708, -0.2533663},
                  {-0.6666844, 1.6164812, 0.0157685},
                  {0.0176399, -0.0427706, 0.9421031}}},
                1e-6);
    const auto white =
        kagami::color::kXyzToRec2020 * kagami::color::xyToXyz(kagami::color::kWhiteD65);
    CHECK(white.x == Approx(1.0).epsilon(1e-9));
    CHECK(white.y == Approx(1.0).epsilon(1e-9));
    CHECK(white.z == Approx(1.0).epsilon(1e-9));
}

TEST_CASE("Color conversions preserve white") {
    const kagami::Vec3d white{1, 1, 1};
    for (const auto* matrix : {&kagami::color::kRec709ToRec2020, &kagami::color::kRec2020ToAp0}) {
        const auto out = *matrix * white;
        CHECK(out.x == Approx(1.0).epsilon(1e-9));
        CHECK(out.y == Approx(1.0).epsilon(1e-9));
        CHECK(out.z == Approx(1.0).epsilon(1e-9));
    }
}

TEST_CASE("AP0 RGB-to-XYZ matches SMPTE ST 2065-1") {
    checkMatrix(kagami::color::rgbToXyz(kagami::color::kAcesAp0),
                {{{0.9525523959, 0.0, 0.0000936786},
                  {0.3439664498, 0.7281660966, -0.0721325464},
                  {0.0, 0.0, 1.0088251844}}},
                1e-8);
}

TEST_CASE("Photometric conversions follow Charter §4") {
    using namespace kagami::color;
    CHECK(pointLightCandelaFromLumens(4.0 * kagami::kPiD) == Approx(1.0));
    // A 90-degree outer cone is a hemisphere: 2π sr.
    CHECK(spotLightCandelaFromLumens(2.0 * kagami::kPiD, kagami::kPiD / 2) == Approx(1.0));
    CHECK(emissiveNits(1.0, kPaperWhiteNits) == Approx(203.0));
}

namespace {
std::array<double, 3> components(kagami::Vec3d value) {
    return {value.x, value.y, value.z};
}

template <typename Map>
void checkAgxProperties(Map map, double peak) {
    std::array<double, 3> previous{};
    for (int i = 0; i <= 2048; ++i) {
        const double value = i == 0 ? 0.0 : std::exp2(-24.0 + (60.0 * i / 2048.0));
        const auto output = components(map(kagami::Vec3d{value, value, value}));
        CAPTURE(value);
        CAPTURE(peak);
        for (std::size_t c = 0; c < output.size(); ++c) {
            CHECK(std::isfinite(output.at(c)));
            CHECK(output.at(c) >= previous.at(c) - (1e-10 * peak));
            CHECK(output.at(c) >= 0.0);
            CHECK(output.at(c) <= peak);
        }
        CHECK(std::abs(output.at(0) - output.at(1)) < 1e-10 * peak);
        CHECK(std::abs(output.at(0) - output.at(2)) < 1e-10 * peak);
        previous = output;
    }
    CHECK(previous.at(0) == Approx(peak).epsilon(1e-9));

    // Ramp each input primary independently, including nonzero backgrounds. Check its
    // corresponding output channel; other channels may change with highlight desaturation.
    for (const double background : {0.0, 0.18, 1.0, 4.0}) {
        for (std::size_t c = 0; c < 3; ++c) {
            double last = 0.0;
            for (int i = 0; i <= 1024; ++i) {
                std::array<double, 3> input{background, background, background};
                input.at(c) = i == 0 ? 0.0 : std::exp2(-24.0 + (60.0 * i / 1024.0));
                const auto output =
                    components(map(kagami::Vec3d{input.at(0), input.at(1), input.at(2)}));
                CAPTURE(background);
                CAPTURE(c);
                CAPTURE(i);
                CAPTURE(peak);
                CHECK(output.at(c) >= last - (1e-10 * peak));
                for (const double channel : output) {
                    CHECK(std::isfinite(channel));
                    CHECK(channel >= 0.0);
                    CHECK(channel <= peak);
                }
                last = output.at(c);
            }
        }
    }
}
} // namespace

TEST_CASE("AgX shaper and sigmoid are bounded and monotone") {
    CHECK(kagami::color::agxLogShaper(0.0) == 0.0);
    CHECK(kagami::color::agxLogShaper(-1.0) == 0.0);
    CHECK(kagami::color::agxLogShaper(std::numeric_limits<double>::quiet_NaN()) == 0.0);
    CHECK(kagami::color::agxLogShaper(-std::numeric_limits<double>::infinity()) == 0.0);
    CHECK(kagami::color::agxLogShaper(std::numeric_limits<double>::infinity()) == 1.0);
    CHECK(kagami::color::agxSigmoid(0.0) == 0.0);
    CHECK(kagami::color::agxSigmoid(1.0) == 1.0);
    double previous = 0.0;
    for (int i = 0; i <= 4096; ++i) {
        const double output = kagami::color::agxSigmoid(i / 4096.0);
        CHECK(output >= previous);
        CHECK(output <= 1.0);
        previous = output;
    }
}

TEST_CASE("AgX preserves neutrals and monotonic primary ramps") {
    checkAgxProperties(kagami::color::agx, 1.0);
}

TEST_CASE("AgX HDR is neutral and monotone and converges to each display peak") {
    for (const double peak : {400.0, 1000.0, 4000.0}) {
        checkAgxProperties(
            [peak](kagami::Vec3d color) { return kagami::color::agxHdr(color, peak); }, peak);
    }
}

TEST_CASE("AgX HDR keeps its toe independent of peak and joins its shoulder continuously") {
    constexpr double kGray = 0.18;
    for (const double value : {0.0, 0.001, 0.01, kGray}) {
        const auto a = kagami::color::agxHdr({value, value, value}, 400);
        const auto b = kagami::color::agxHdr({value, value, value}, 4000);
        CHECK(a.x == Approx(b.x).epsilon(1e-10));
        CHECK(a.y == Approx(b.y).epsilon(1e-10));
        CHECK(a.z == Approx(b.z).epsilon(1e-10));
    }
    constexpr double kStep = 1e-6;
    const auto f = [](double value) {
        return kagami::color::agxHdr({value, value, value}, 1000).x;
    };
    const double left = (f(kGray) - f(kGray - kStep)) / kStep;
    const double right = (f(kGray + kStep) - f(kGray)) / kStep;
    CHECK(left == Approx(right).epsilon(1e-4));
}

TEST_CASE("AgX maps a NaN scene sample to finite black in SDR and HDR") {
    const kagami::Vec3d sample{std::numeric_limits<double>::quiet_NaN(), 0.18, 1.0};
    const auto sdr = kagami::color::agx(sample);
    CHECK(sdr.x == 0.0);
    CHECK(sdr.y == 0.0);
    CHECK(sdr.z == 0.0);
    for (const double peak : {400.0, 1000.0, 4000.0}) {
        const auto hdr = kagami::color::agxHdr(sample, peak);
        CHECK(hdr.x == 0.0);
        CHECK(hdr.y == 0.0);
        CHECK(hdr.z == 0.0);
    }
}
