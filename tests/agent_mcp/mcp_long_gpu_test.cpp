// SPDX-License-Identifier: Apache-2.0
// Long validation run with MCP edits (A3), large-world precision (A11) and FLIP goldens of the
// room (A5d).
#include "ldr_flip.hpp"
#include "mcp_fixtures.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>
#include <stb_image.h>

#include <cmath>
#include <cstring>
#include <format>
#include <numbers>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;
/// Mean FLIP error tolerated against goldens and between the origin and 100 km renders.
constexpr float kFlipThreshold = 0.02F;

std::string cameraJson(const Vec3d& position, const Vec3d& target) {
    return std::format(R"({{"position":[{},{},{}],"target":[{},{},{}]}})", position.x, position.y,
                       position.z, target.x, target.y, target.z);
}

std::vector<std::uint8_t> displayBytes(const renderer::FrameReadback& frame) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(frame.display.size() * 4);
    for (const std::uint32_t w : frame.display) {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::uint8_t>(w >> shift));
        }
    }
    return bytes;
}

// Strip alpha once at the test boundary; the renderer/readback formats stay unchanged.
std::vector<std::uint8_t> rgbBytes(std::span<const std::uint8_t> rgba) {
    std::vector<std::uint8_t> rgb((rgba.size() / 4) * 3);
    for (std::size_t pixel = 0; pixel < rgba.size() / 4; ++pixel) {
        for (std::size_t channel = 0; channel < 3; ++channel) {
            rgb[(pixel * 3) + channel] = rgba[(pixel * 4) + channel];
        }
    }
    return rgb;
}

double meanFlip(std::span<const std::uint8_t> reference, std::span<const std::uint8_t> candidate) {
    const auto referenceRgb = rgbBytes(reference);
    const auto candidateRgb = rgbBytes(candidate);
    return value(ldr_flip::compare({kWidth, kHeight, std::span<const std::uint8_t>(referenceRgb)},
                                   {kWidth, kHeight, std::span<const std::uint8_t>(candidateRgb)}),
                 "LDR-FLIP comparison")
        .mean;
}

/// Converged (1/N) render of the current view.
renderer::FrameReadback converge(McpRoom& room, std::uint32_t frames,
                                 renderer::Readback readbacks) {
    renderer::FrameReadback last;
    for (std::uint32_t i = 0; i < frames; ++i) {
        last = value(room.session.renderView(i + 1 == frames ? readbacks : renderer::Readback::None,
                                             {0, 0}, renderer::Accumulation::Converge, i == 0),
                     "renderView");
    }
    return last;
}

} // namespace

TEST_CASE("A3: long run with camera path, spinning object and MCP edits") {
    const bool gpuAssisted = validationFromEnvironment() == rhi::ValidationMode::GpuAssisted;
    const int frames = gpuAssisted ? 120 : 1000;
    McpRoom room;
    room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));
    const std::uint64_t spot = room.entity("spot");
    std::uint64_t spawned = 0;
    for (int f = 0; f < frames; ++f) {
        // Move the camera every 10 frames so intermediate frames exercise temporal reprojection
        // without resetting history.
        if (f % 10 == 0) {
            const double a = 0.01 * f;
            room.call("camera_look_at",
                      cameraJson({2.0 * std::sin(a), 1.6, 2.0 * std::cos(a)}, {0.0, 1.0, 0.0}));
        }
        switch (f % 40) {
        case 5:
            room.call("txn_begin");
            spawned = static_cast<std::uint64_t>(
                room.call(
                        "entity_spawn",
                        R"({"asset":"Avocado","components":{"Transform":{"position":[0,1,0],"scale":[3,3,3]}}})")
                    .number("id"));
            room.call("txn_commit");
            break;
        case 12: {
            const double yaw = (f % 360) * std::numbers::pi / 180.0;
            room.call(
                "transform_set",
                std::format(
                    R"({{"id":{},"value":{{"position":[0.5,1.2,-0.5],"rotation":[0,{},0,{}],"scale":[3,3,3]}}}})",
                    spawned, std::sin(0.5 * yaw), std::cos(0.5 * yaw)));
            break;
        }
        case 19:
            // Point-light candela from 2000-2600 lm.
            room.call("light_set",
                      std::format(R"({{"id":{},"value":{{"intensity":{}}}}})", spot,
                                  (2000 + ((f % 7) * 100)) / (4.0 * std::numbers::pi)));
            break;
        case 26:
            room.call("txn_begin");
            room.call("entity_remove", std::format(R"({{"id":{}}})", spawned));
            room.call("light_set", std::format(R"({{"id":{},"value":{{"intensity":1}}}})", spot));
            // Render the uncommitted state before rolling back (ticks stay paused in txn).
            room.frame();
            room.call("txn_rollback");
            REQUIRE(room.world.registry().alive(runtime::entityFromPacked(spawned)));
            break;
        case 33:
            room.call("entity_remove", std::format(R"({{"id":{}}})", spawned));
            break;
        default:
            break;
        }
        room.frame(f % 100 == 99 ? renderer::Readback::Radiance | renderer::Readback::Pick
                                 : renderer::Readback::None,
                   {kWidth / 2, kHeight / 2});
    }
    // Every outer frame ticks once; the inner frame during case 26's open transaction stays paused.
    CHECK(room.world.tickIndex() == static_cast<std::uint64_t>(frames));
}

TEST_CASE("A11: the room 100 km away matches the origin render and motion vectors") {
    struct Result {
        std::vector<std::uint8_t> display;
        std::vector<float> motion;
    };
    const auto render = [](const Vec3d& origin) {
        McpRoom room(origin);
        room.world.setPaused(true); // Only the camera moves.
        room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));
        room.call("camera_look_at",
                  cameraJson(origin + Vec3d{0.3, 1.6, 3.4}, origin + Vec3d{0.0, 1.0, 0.0}));
        Result result;
        result.display = displayBytes(converge(room, 64, renderer::Readback::Display));
        // Exercise both camera motion and spinning-object motion over multiple steps.
        room.world.setPaused(false);
        for (int step = 0; step < 3; ++step) {
            room.world.tick();
            const double t = 0.02 * (step + 1);
            room.call("camera_look_at",
                      cameraJson(origin + Vec3d{0.3 + t, 1.6 - (0.3 * t), 3.4 - (2.0 * t)},
                                 origin + Vec3d{t, 1.0, 0.0}));
            const auto moved =
                value(room.session.renderView(step == 2 ? renderer::Readback::Motion
                                                        : renderer::Readback::None,
                                              {0, 0}, renderer::Accumulation::Temporal, false),
                      "renderView");
            if (step == 2) {
                result.motion = moved.motion;
            }
        }
        return result;
    };
    const Result near = render({});
    const Result far = render({100'000.0, 0.0, 0.0});
    const double flip = meanFlip(near.display, far.display);
    MESSAGE("A11 mean FLIP " << flip);
    CHECK(flip <= kFlipThreshold);
    REQUIRE(near.motion.size() == far.motion.size());
    REQUIRE(near.motion.size() % 2 == 0);
    float maxDiff = 0.0F;
    float maxMotion = 0.0F;
    for (std::size_t i = 0; i < near.motion.size(); i += 2) {
        maxDiff = std::max(maxDiff, std::hypot(near.motion[i] - far.motion[i],
                                               near.motion[i + 1] - far.motion[i + 1]));
        maxMotion = std::max(maxMotion, std::hypot(near.motion[i], near.motion[i + 1]));
    }
    MESSAGE("A11 max motion " << maxMotion << " px, max difference " << maxDiff << " px");
    CHECK(maxMotion > 1.0F); // The camera really moved.
    CHECK(maxDiff <= 0.01F);
}

TEST_CASE("A5d: FLIP goldens of three room views") {
    // KAGAMI_UPDATE_GOLDENS=1 rewrites tests/data/goldens after a deliberate rendering change.
    const bool update = environmentValue("KAGAMI_UPDATE_GOLDENS") == "1";
    const std::array<std::pair<Vec3d, Vec3d>, 3> views{{
        {{0.0, 1.6, 3.6}, {0.0, 1.2, -4.0}},  // Down the room towards the window.
        {{2.2, 1.4, 2.8}, {-1.5, 0.6, -1.5}}, // Across the plinths.
        {{-2.0, 1.2, -2.5}, {1.6, 0.9, 1.0}}, // Back towards the spinning BoomBox.
    }};
    McpRoom room;
    room.world.setPaused(true);
    room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));
    for (std::size_t v = 0; v < views.size(); ++v) {
        room.call("camera_look_at", cameraJson(views.at(v).first, views.at(v).second));
        // 512 frames: the reference takes one light-selection sample per vertex (docs/rendering.md
        // §4.1), so it needs twice the frames of a sample-every-light estimator for the same noise.
        const auto rgba = displayBytes(converge(room, 512, renderer::Readback::Display));
        const std::string path = std::format("{}/room_view{}.png", KAGAMI_GOLDEN_DIR, v);
        if (update) {
            const auto png = value(agent_mcp::encodePng(kWidth, kHeight, rgba), "encodePng");
            unwrap(platform::writeFileAtomic(path, png), "writeFileAtomic");
            continue;
        }
        const auto file = value(platform::readFile(path), "readFile golden");
        std::vector<stbi_uc> bytes(file.size());
        std::memcpy(bytes.data(), file.data(), file.size());
        int w = 0;
        int h = 0;
        int channels = 0;
        const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> golden(
            stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels,
                                  4),
            &stbi_image_free);
        REQUIRE(golden != nullptr);
        REQUIRE(w == static_cast<int>(kWidth));
        REQUIRE(h == static_cast<int>(kHeight));
        const double flip = meanFlip(std::span(golden.get(), rgba.size()), rgba);
        MESSAGE("golden view " << v << " mean FLIP " << flip);
        CHECK(flip <= kFlipThreshold);
    }
}

} // namespace kagami::test
