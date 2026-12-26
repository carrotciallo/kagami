// SPDX-License-Identifier: Apache-2.0
#include "cooker_fixtures.hpp"
#include "exr.hpp"
#include "scratch_dir.hpp"
#include "sequence.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/camera_track.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::string_view kFirst = R"({
"position":[1,2,3],"rotation":[0,0,0,1],"verticalFov":1,
"focalLength":0.05,"focusDistance":12,"fNumber":3,"shutterAngle":1,"ev100":9})";
constexpr std::string_view kSecond = R"({
"position":[4,5,6],"rotation":[0.707106781,0,0,0.707106781],"verticalFov":0.7,
"focalLength":0.1,"focusDistance":5,"fNumber":0,"shutterAngle":0,"ev100":10,
"bladeCount":7,"tiltShift":[0.2,-0.1]})";

using runtime::parseCameraTrack;

TEST_CASE("a camera track holds every camera of its shots in order") {
    const auto result = parseCameraTrack(
        std::format(R"({{"version":1,"shots":[{{"frames":[{},{}]}},{{"frames":[{}]}}]}})", kFirst,
                    kSecond, kFirst));
    REQUIRE(result.has_value());
    CHECK(result->fps == 24.0);
    REQUIRE(result->shots.size() == 2);
    REQUIRE(result->shots[0].frames.size() == 2);
    REQUIRE(result->shots[1].frames.size() == 1);
    const runtime::Camera& c = result->shots[0].frames[1];
    CHECK(c.position.x == 4.0);
    CHECK(c.rotation.x == doctest::Approx(0.707106781));
    CHECK(c.verticalFov == doctest::Approx(0.7));
    CHECK(c.focalLength == doctest::Approx(0.1));
    CHECK(c.focusDistance == 5.0F);
    CHECK(c.fNumber == 0.0F);
    CHECK(c.shutterAngle == 0.0F);
    CHECK(c.ev100 == 10.0F);
    CHECK(c.bladeCount == 7);
    CHECK(c.tiltShift.x == doctest::Approx(0.2));
    CHECK(result->shots[1].frames[0].position.x == 1.0);
}

TEST_CASE("a camera track with an invalid later camera is rejected as a whole") {
    auto result = parseCameraTrack(std::format(
        R"({{"version":1,"fps":30,"shots":[{{"frames":[{}]}},{{"frames":[{{}}]}}]}})", kFirst));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.find("shots[1].frames[0].position") != std::string::npos);
}

TEST_CASE("a camera track rejects out-of-range fps and camera fields") {
    const auto make = [](std::string_view fps, std::string_view frame) {
        return std::format(R"({{"version":1,"fps":{},"shots":[{{"frames":[{}]}}]}})", fps, frame);
    };
    CHECK_FALSE(parseCameraTrack(make("0", kFirst)).has_value());
    CHECK_FALSE(parseCameraTrack(make("1001", kFirst)).has_value());
    CHECK_FALSE(
        parseCameraTrack(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,2],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7})"))
            .has_value());
    CHECK_FALSE(
        parseCameraTrack(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0.25,"shutterAngle":0,"ev100":7})"))
            .has_value());
    CHECK_FALSE(
        parseCameraTrack(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7,"bladeCount":2})"))
            .has_value());
    CHECK_FALSE(
        parseCameraTrack(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":4,"fNumber":0,"shutterAngle":0,"ev100":7,"tiltShift":[2,0]})"))
            .has_value());
    CHECK_FALSE(
        parseCameraTrack(
            make(
                "24",
                R"({"position":[0,0,0],"rotation":[0,0,0,1],"verticalFov":1,"focalLength":0.05,"focusDistance":0.05,"fNumber":2,"shutterAngle":0,"ev100":7})"))
            .has_value());
}

TEST_CASE("a cooked camera track is its source, post settings and suns of its shots included") {
    const std::string json = std::format(
        R"({{"version":1,"fps":30,"shots":[
{{"post":{{"bloom":1,"look":"agx"}},
"sun":{{"rotation":[1,0,0,0],"intensity":90000,"color":[1,0.9,0.8],"angularRadius":0.01}},
"frames":[{0},{1}]}},{{"frames":[{0}]}}]}})",
        kFirst, kSecond);
    const ScratchDir root("camera-track");
    const std::filesystem::path from = root.path() / "source";
    std::filesystem::create_directories(from);
    writeText(from / "film.track.json", json);
    writeText(from / "film.track.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "film"))));
    REQUIRE(cook(from, root.path() / "out").failed == 0);
    const auto source =
        mirror0::loadTrack((from / "film.track.json").string(), "/path-that-does-not-exist");
    const auto cooked = mirror0::loadTrack("film", root.path() / "out");
    REQUIRE(source.has_value());
    REQUIRE(cooked.has_value());
    CHECK(runtime::writeCameraTrack(*cooked) == runtime::writeCameraTrack(*source));
    const auto unknown = mirror0::loadTrack("other", root.path() / "out");
    REQUIRE_FALSE(unknown.has_value());
    CHECK((unknown.error().code == ErrorCode::NotFound));

    CHECK(cooked->fps == 30.0);
    REQUIRE(cooked->shots.size() == 2);
    const runtime::CameraTrack::Shot& first = cooked->shots[0];
    CHECK(first.frames.size() == 2);
    CHECK(first.post.bloom == 1.0F);
    CHECK_FALSE(first.post.vignette.has_value());
    CHECK(first.post.look == renderer::DrtLook::Agx);
    REQUIRE(first.sun.has_value());
    const runtime::CameraTrack::Sun sun = first.sun.value_or(runtime::CameraTrack::Sun{});
    CHECK(sun.rotation.x == 1.0F);
    CHECK(sun.light.kind == runtime::LightKind::Sun);
    CHECK(sun.light.intensity == 90000.0F);
    CHECK(sun.light.color.z == doctest::Approx(0.8));
    CHECK(sun.light.angularRadius == doctest::Approx(0.01));
    const runtime::CameraTrack::Shot& second = cooked->shots[1];
    CHECK_FALSE(second.post.look.has_value());
    CHECK_FALSE(second.sun.has_value());
}

TEST_CASE("a cut camera track file is rejected") {
    const auto track =
        parseCameraTrack(std::format(R"({{"version":1,"shots":[{{"frames":[{}]}}]}})", kFirst));
    REQUIRE(track.has_value());
    const std::vector<std::byte> bytes = runtime::writeCameraTrack(*track);
    REQUIRE(runtime::readCameraTrack(bytes).has_value());
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        CHECK_FALSE(runtime::readCameraTrack(std::span(bytes).first(size)).has_value());
    }
}

TEST_CASE("a camera track names an invalid shot setting") {
    const auto message = [](std::string_view settings) {
        const auto result = parseCameraTrack(
            std::format(R"({{"version":1,"shots":[{{{},"frames":[{}]}}]}})", settings, kFirst));
        REQUIRE_FALSE(result.has_value());
        return result.error().message;
    };
    CHECK(message(R"("post":{"blom":1})").contains("shots[0].post.blom"));
    CHECK(message(R"("post":{"bloom":1.5})").contains("shots[0].post.bloom"));
    CHECK(message(R"("post":{"look":"filmic"})").contains("shots[0].post.look"));
    CHECK(message(R"("post":1)").contains("shots[0].post"));
    CHECK(message(R"("sun":{"intensity":1})").contains("shots[0].sun.rotation"));
    CHECK(
        message(R"("sun":{"rotation":[0,0,0,1],"intensity":1,"color":[1,-1,1],"angularRadius":0})")
            .contains("shots[0].sun: light color"));
}

TEST_CASE("an EXR holds the header, the row offsets and the rows of R, G and B as floats") {
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    const std::array<float, 16> rgba{1.0F, 2.0F,  3.0F, 0.5F, 4.0F,  5.0F,  6.0F,      0.5F,
                                     7.0F, 80.0F, 9e5F, 0.5F, 10.0F, 11.0F, kInfinity, 0.5F};
    const auto bytes = app::encodeExr(2, 2, rgba);
    BinaryReader in(bytes);
    CHECK(in.u32() == 0x01312F76);
    CHECK(in.u32() == 2);
    // The file ends with two rows of an index, a size and 2 x 3 floats, after their offsets.
    constexpr std::size_t kRow = 8 + (6 * sizeof(float));
    const std::size_t rows = bytes.size() - (2 * kRow);
    BinaryReader tail{std::span(bytes).subspan(rows - 17)};
    CHECK(tail.u8() == 0); // The end of the header.
    CHECK(tail.u64() == rows);
    CHECK(tail.u64() == rows + kRow);
    constexpr std::array<std::array<float, 6>, 2> kRows{
        {{3.0F, 6.0F, 2.0F, 5.0F, 1.0F, 4.0F}, {9e5F, 0.0F, 80.0F, 11.0F, 7.0F, 10.0F}}};
    for (std::int32_t y = 0; y < 2; ++y) {
        CHECK(tail.i32() == y);
        CHECK(tail.u32() == 24);
        for (const float value : kRows.at(static_cast<std::size_t>(y))) {
            CHECK(tail.f32() == value);
        }
    }
    CHECK(tail.ok());
}

} // namespace
} // namespace kagami::test
