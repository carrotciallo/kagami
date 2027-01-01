// SPDX-License-Identifier: Apache-2.0
// MCP tools against the rendered room: transactions (A6) and perception (A8).
#include "mcp_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;

/// Looks straight up at the ceiling panel light from 1.7 m below it.
std::string lookAtPanel(const Vec3d& origin) {
    return std::format(R"({{"position":[{},{},{}],"target":[{},{},{}]}})", origin.x - 1.2,
                       origin.y + 1.3, origin.z + 0.5, origin.x - 1.2, origin.y + 3.0,
                       origin.z + 0.5001);
}

/// Exit point of a ray from inside the room's interior box ([-3,3] x [0,3] x [-4,4]).
Vec3d roomExit(const Vec3d& o, const Vec3d& d) {
    double t = std::numeric_limits<double>::infinity();
    const std::array<std::array<double, 2>, 3> bounds{{{-3.0, 3.0}, {0.0, 3.0}, {-4.0, 4.0}}};
    const std::array origin{o.x, o.y, o.z};
    const std::array direction{d.x, d.y, d.z};
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (direction.at(axis) > 0.0) {
            t = std::min(t, (bounds.at(axis)[1] - origin.at(axis)) / direction.at(axis));
        } else if (direction.at(axis) < 0.0) {
            t = std::min(t, (bounds.at(axis)[0] - origin.at(axis)) / direction.at(axis));
        }
    }
    return {o.x + (t * d.x), o.y + (t * d.y), o.z + (t * d.z)};
}

} // namespace

TEST_CASE("animator tools take only clips of the model") {
    McpRoom room;
    const std::uint64_t boombox = room.entity("BoomBox"); // A rigid model.
    room.reject("animator_set", std::format(R"({{"id":{},"value":{{"clip":"run"}}}})", boombox));
    CHECK(room.world.registry().get<runtime::Animator>(runtime::entityFromPacked(boombox)) ==
          nullptr);
    room.reject("entity_spawn", R"({"asset":"BoomBox","components":{"Animator":{"clip":"run"}}})");
    // An entity without a model accepts any name, and the tool adds the component.
    const auto prop = room.call("entity_spawn", R"({"name":"prop","components":{}})");
    room.call("animator_set", std::format(R"({{"id":{},"value":{{"clip":"run","speed":2}}}})",
                                          static_cast<std::uint64_t>(prop.number("id"))));
}

TEST_CASE("render_settings reads and changes how the session renders" *
          doctest::test_suite("gpu-smoke")) {
    McpRoom room;
    room.call("view_capture", R"({"width":320,"height":180})");
    const auto settings = [&](std::string_view arguments) {
        const auto reply = room.call("render_settings", arguments);
        return std::tuple(std::string(yyjson_get_str(reply.get("quality"))),
                          reply.number("render_scale"), reply.number("frame_rate"));
    };
    CHECK(settings("{}") == std::tuple("High", 1.0, 60.0));
    CHECK(settings(R"({"quality":"Low","render_scale":0.5})") == std::tuple("Low", 0.5, 60.0));
    room.frame();
    room.frame();
    CHECK(settings(R"({"render_scale":0,"frame_rate":120})") == std::tuple("Low", 0.0, 120.0));
    room.frame();
    CHECK(settings(R"({"quality":"Ultra"})") == std::tuple("Ultra", 0.0, 120.0));
    room.frame();
    const auto upscaler = [&](std::string_view arguments) {
        return std::string(yyjson_get_str(room.call("render_settings", arguments).get("upscaler")));
    };
    CHECK(upscaler("{}") == "OIDN");
    if (room.renderer->upscalerAvailable(renderer::Upscaler::DlssRr)) {
        CHECK(upscaler(R"({"upscaler":"DLSS-RR"})") == "DLSS-RR");
        room.frame();
        CHECK(upscaler(R"({"render_scale":0.5})") == "DLSS-RR"); // Kept.
        room.frame();
    } else {
        room.reject("render_settings", R"({"upscaler":"DLSS-RR"})");
        CHECK(upscaler(R"({"render_scale":0.5})") == "OIDN");
    }
    CHECK(settings(R"({"render_scale":0})") == std::tuple("Ultra", 0.0, 120.0));
    room.reject("render_settings", R"({"upscaler":"oidn"})");
    // A call that fails changes nothing.
    room.reject("render_settings", R"({"quality":"Low","render_scale":0.3})");
    room.reject("render_settings", R"({"quality":"low"})");
    room.reject("render_settings", R"({"frame_rate":10})");
    CHECK(settings("{}") == std::tuple("Ultra", 0.0, 120.0));
    CHECK(room.world.journal().empty());
}

TEST_CASE("A6: rollback restores the hash; commit is captured and resets history" *
          doctest::test_suite("gpu-smoke")) {
    McpRoom room;
    for (int i = 0; i < 10; ++i) {
        room.frame();
    }
    const std::uint64_t before = room.world.stateHash();
    const std::uint64_t boombox = room.entity("BoomBox");
    const std::uint64_t panel = room.entity("panel");

    room.call("txn_begin");
    const auto spawned = room.call(
        "entity_spawn",
        R"({"asset":"Avocado","components":{"Transform":{"position":[0,1,0],"scale":[2,2,2]}}})");
    room.call("transform_set",
              std::format(R"({{"id":{},"value":{{"position":[0,0.5,2]}}}})", boombox));
    room.call("light_set", std::format(R"({{"id":{},"value":{{"intensity":100}}}})", panel));
    room.call("entity_remove", std::format(R"({{"id":{}}})", room.entity("spot")));
    room.reject("light_set", std::format(R"({{"id":{},"value":{{"intensity":-1}}}})", panel));
    CHECK(room.world.stateHash() != before);
    CHECK(room.world.registry().alive(
        runtime::entityFromPacked(static_cast<std::uint64_t>(spawned.number("id")))));
    room.frame();                        // Edits are live while the transaction is open...
    CHECK(room.world.tickIndex() == 10); // ...but ticks pause.
    room.call("txn_rollback");
    CHECK(room.world.stateHash() == before);

    // Accumulate history looking at the 1500-nit panel, then switch it off in a transaction.
    room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));
    room.call("camera_look_at", lookAtPanel({}));
    for (int i = 0; i < 20; ++i) {
        room.frame();
    }
    // Captures converge through the reference path tracer; the dark view needs 256 frames to
    // keep the unbounded-bounce fireflies out of the p99 compared below.
    const auto lit = room.call("view_capture", R"({"accumulate_frames":64})");
    CHECK(lit.get("luminance_nits") != nullptr);
    const double litP99 = yyjson_get_num(yyjson_obj_get(lit.get("luminance_nits"), "p99"));
    CHECK(litP99 > 1000.0);
    for (int i = 0; i < 20; ++i) {
        room.frame();
    }
    room.call("txn_begin");
    room.call("light_set", std::format(R"({{"id":{},"value":{{"intensity":0}}}})", panel));
    room.call("txn_commit");
    // The very next frame carries no pre-commit history: the black proxy shows no trace of the
    // 1500 nits accumulated over the previous frames.
    const auto next = room.frame(renderer::Readback::Radiance);
    CHECK(luminance(next, kWidth / 2, kHeight / 2) < 1.0);
    const auto dark = room.call("view_capture", R"({"accumulate_frames":256})");
    CHECK(yyjson_get_num(yyjson_obj_get(dark.get("luminance_nits"), "p99")) < 0.5 * litP99);
    CHECK(room.world.journal().size() == 2); // set_camera and the committed light edit.
}

TEST_CASE("A8: picks land within 1 mm, at the origin and 100 km away" *
          doctest::test_suite("gpu-smoke")) {
    for (const Vec3d origin : {Vec3d{}, Vec3d{100'000.0, 0.0, 0.0}}) {
        McpRoom room(origin);
        const std::uint64_t roomId = room.entity("room");
        const std::uint64_t bottleId = room.entity("WaterBottle");
        // Keep the room and WaterBottle (at -X, -Z, behind the room-wall camera frustum).
        // Snapshot: entity_remove mutates the registry being listed.
        std::vector<runtime::Entity> snapshot;
        std::ranges::copy(room.world.registry().entities(), std::back_inserter(snapshot));
        for (const runtime::Entity e : snapshot) {
            if (e.packed() != roomId && e.packed() != bottleId) {
                room.call("entity_remove", std::format(R"({{"id":{}}})", e.packed()));
            }
        }
        const Vec3d eye{0.4, 1.5, 0.3};
        room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));
        room.call("camera_set", R"({"value":{"verticalFov":1.7453292519943295}})");
        room.call("camera_look_at",
                  std::format(R"({{"position":[{},{},{}],"target":[{},{},{}]}})", origin.x + eye.x,
                              origin.y + eye.y, origin.z + eye.z, origin.x + 3.0, origin.y + 0.5,
                              origin.z + 4.0));
        const runtime::Camera& camera = room.world.camera();
        const double tanHalf = std::tan(0.5 * double{camera.verticalFov});
        const double aspect = double{kWidth} / kHeight;
        int probes = 0;
        for (std::uint32_t j = 0; j < 4; ++j) {
            for (std::uint32_t i = 0; i < 5; ++i) {
                const double u = (i + 0.5) / 5.0;
                const double v = (j + 0.5) / 4.0;
                const auto pick = room.call("view_pick", std::format(R"({{"u":{},"v":{}}})", u, v));
                REQUIRE(yyjson_get_bool(pick.get("hit")));
                CHECK(static_cast<std::uint64_t>(pick.number("entity")) == roomId);
                const auto px = static_cast<std::uint32_t>(u * kWidth);
                const auto py = static_cast<std::uint32_t>(v * kHeight);
                const Vec3 local{
                    static_cast<float>((((2.0 * (px + 0.5)) / kWidth) - 1.0) * tanHalf * aspect),
                    static_cast<float>((1.0 - ((2.0 * (py + 0.5)) / kHeight)) * tanHalf), -1.0F};
                const Vec3 d = rotate(camera.rotation, local);
                const Vec3d expected =
                    origin + roomExit(camera.position - origin, Vec3d{d.x, d.y, d.z});
                const Vec3d got = pick.vec3("world_position");
                const double error =
                    std::hypot(got.x - expected.x, got.y - expected.y, got.z - expected.z);
                INFO("probe " << i << "," << j << " error " << error << " m");
                CHECK(error < 1e-3);
                ++probes;
            }
        }
        CHECK(probes == 20);

        // Also verify picking the extra entity returns its exact id at origin and 100 km.
        const runtime::Entity bottle = runtime::entityFromPacked(bottleId);
        const runtime::Registry& registry = room.world.registry();
        const auto* model = registry.get<runtime::Model>(bottle);
        const auto* transform = registry.get<runtime::Transform>(bottle);
        REQUIRE(model != nullptr);
        REQUIRE(transform != nullptr);
        const auto assetIndex = room.assets.find(model->asset);
        REQUIRE(assetIndex.has_value());
        const runtime::Asset& bottleAsset = room.assets.at(assetIndex.value_or(0));
        const Vec3 localCenter = (bottleAsset.boundsMin + bottleAsset.boundsMax) * 0.5F;
        const Vec3 scaled{localCenter.x * transform->scale.x, localCenter.y * transform->scale.y,
                          localCenter.z * transform->scale.z};
        const Vec3 rotated = rotate(transform->rotation, scaled);
        const Vec3d target = transform->position + Vec3d{rotated.x, rotated.y, rotated.z};
        room.call("camera_set", R"({"value":{"verticalFov":0.7853981633974483}})");
        room.call("camera_look_at",
                  std::format(R"({{"position":[{},{},{}],"target":[{},{},{}]}})", target.x,
                              target.y, target.z + 0.8, target.x, target.y, target.z));
        const auto entityPick = room.call("view_pick", R"({"u":0.5,"v":0.5})");
        REQUIRE(yyjson_get_bool(entityPick.get("hit")));
        CHECK(static_cast<std::uint64_t>(entityPick.number("entity")) == bottleId);
    }
}

TEST_CASE("A8: p99 telemetry flags an over-driven emissive but not the normal room" *
          doctest::test_suite("gpu-smoke")) {
    McpRoom room;
    const auto normal =
        room.call("view_capture", R"({"accumulate_frames":16,"width":320,"height":180})");
    CHECK_FALSE(yyjson_get_bool(normal.get("overdriven")));
    room.call("camera_look_at", lookAtPanel({}));
    const auto panelView = room.call("view_capture", R"({"accumulate_frames":4})");
    CHECK_FALSE(yyjson_get_bool(panelView.get("overdriven")));
    room.call("light_set",
              std::format(R"({{"id":{},"value":{{"intensity":1e6}}}})", room.entity("panel")));
    const auto hot = room.call("view_capture", R"({"accumulate_frames":4})");
    CHECK(yyjson_get_bool(hot.get("overdriven")));
    CHECK(hot.number("p99_relative") > 32.0);
}

TEST_CASE("A8: exposure telemetry finds a panel covering less than one percent" *
          doctest::test_suite("gpu-smoke")) {
    McpRoom room;
    const auto panel = room.entity("panel");
    room.call("camera_look_at", lookAtPanel({}));
    room.call("camera_set", R"({"value":{"ev100":7,"verticalFov":1.0}})");
    const auto hotFraction = [](const ToolJson& view) {
        const yyjson_val* legend = view.get("false_color_legend");
        REQUIRE(yyjson_arr_size(legend) > 0);
        return yyjson_get_num(yyjson_obj_get(yyjson_arr_get_last(legend), "fraction"));
    };
    constexpr std::string_view kCapture = R"({"accumulate_frames":16,"width":320,"height":180})";
    const auto normal = room.call("view_capture", kCapture);
    CHECK(hotFraction(normal) == 0.0);
    CHECK_FALSE(yyjson_get_bool(normal.get("overdriven")));

    room.call(
        "light_set",
        std::format(R"({{"id":{},"value":{{"size":[0.05,0.05],"intensity":60000}}}})", panel));
    const auto hot = room.call("view_capture", kCapture);
    CHECK_FALSE(yyjson_get_bool(hot.get("overdriven")));
    CHECK(hotFraction(hot) > 0.0);
    CHECK(hotFraction(hot) < 0.01);

    room.call("camera_look_at", R"({"position":[0,1.3,0],"target":[0,1.3,-1]})");
    const auto scene = room.call("scene_describe");
    const yyjson_val* sources = scene.get("light_sources");
    bool found = false;
    for (std::size_t i = 0; i < yyjson_arr_size(sources); ++i) {
        const yyjson_val* source = yyjson_arr_get(sources, i);
        if (yyjson_get_uint(yyjson_obj_get(source, "entity")) == panel) {
            CHECK(yyjson_get_num(yyjson_obj_get(source, "luminance_nits")) == 60000);
            CHECK(yyjson_get_num(yyjson_obj_get(source, "luminance_relative")) ==
                  doctest::Approx(60000.0 / 153.6));
            found = true;
        }
    }
    CHECK(found);
}

} // namespace kagami::test
