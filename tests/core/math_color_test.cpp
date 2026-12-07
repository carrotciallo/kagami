// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/color.hpp>
#include <kagami/core/math.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>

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
