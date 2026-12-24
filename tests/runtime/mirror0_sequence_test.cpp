// SPDX-License-Identifier: Apache-2.0
#include "sequence.hpp"

#include <doctest/doctest.h>

#include <format>
#include <string_view>

namespace {

constexpr std::string_view kFirst = R"({
"position":[1,2,3],"rotation":[0,0,0,1],"verticalFov":1,
"focalLength":0.05,"focusDistance":12,"fNumber":3,"shutterAngle":1,"ev100":9})";
constexpr std::string_view kSecond = R"({
"position":[4,5,6],"rotation":[0.707106781,0,0,0.707106781],"verticalFov":0.7,
"focalLength":0.1,"focusDistance":5,"fNumber":0,"shutterAngle":0,"ev100":10,
"bladeCount":7,"tiltShift":[0.2,-0.1]})";

TEST_CASE("Sequence parses every camera in submission order and marks only shot boundaries") {
    auto result = kagami::mirror0::parseSequence(
        std::format(R"({{"version":1,"shots":[{{"frames":[{},{}]}},{{"frames":[{}]}}]}})", kFirst,
                    kSecond, kFirst));
    REQUIRE(result.has_value());
    CHECK(result->fps == 24.0);
    REQUIRE(result->frames.size() == 3);
    CHECK(result->frames[0].cut);
    CHECK_FALSE(result->frames[1].cut);
    CHECK(result->frames[2].cut);
    const auto& c = result->frames[1].camera;
    CHECK(c.position.x == 4.0);
    CHECK(c.rotation.x == doctest::Approx(0.707106781));
    CHECK(c.verticalFov == doctest::Approx(0.7));
    CHECK(c.focalLength == doctest::Approx(0.1));
    CHECK(c.focusDistance == 5.0F);
    CHECK(c.fNumber == 0.0F);
    CHECK(c.shutterAngle == 0.0F);
    CHECK(c.ev100 == 10.0F);
    CHECK(c.bladeCount == 7);
    CHECK(c.tiltShift[0] == doctest::Approx(0.2));
    CHECK(result->frames[2].camera.position.x == 1.0);
}

TEST_CASE("Sequence rejects invalid later cameras rather than using a partial track") {
    auto result = kagami::mirror0::parseSequence(std::format(
        R"({{"version":1,"fps":30,"shots":[{{"frames":[{}]}},{{"frames":[{{}}]}}]}})", kFirst));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("shots[1].frames[0].position") != std::string::npos);
}

TEST_CASE("Sequence rejects out-of-range fps and camera fields") {
    const auto make = [](std::string_view fps, std::string_view frame) {
        return std::format(R"({{"version":1,"fps":{},"shots":[{{"frames":[{}]}}]}})", fps, frame);
    };
    CHECK_FALSE(kagami::mirror0::parseSequence(make("0", kFirst)).has_value());
    CHECK_FALSE(kagami::mirror0::parseSequence(make("1001", kFirst)).has_value());
    CHECK_FALSE(
        kagami::mirror0::parseSequence(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,2],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7})"))
            .has_value());
    CHECK_FALSE(
        kagami::mirror0::parseSequence(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0.25,"shutterAngle":0,"ev100":7})"))
            .has_value());
    CHECK_FALSE(
        kagami::mirror0::parseSequence(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7,"bladeCount":2})"))
            .has_value());
    CHECK_FALSE(
        kagami::mirror0::parseSequence(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7,"tiltShift":[2,0]})"))
            .has_value());
    CHECK_FALSE(
        kagami::mirror0::parseSequence(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":0.05,"fNumber":2,"shutterAngle":0,"ev100":7})"))
            .has_value());
}
} // namespace
