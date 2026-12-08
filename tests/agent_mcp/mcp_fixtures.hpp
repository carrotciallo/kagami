// SPDX-License-Identifier: Apache-2.0
#pragma once

// The Mirror-0 room behind an MCP session, rendering offscreen under validation.

#include "renderer_fixtures.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/mirror_scene.hpp>

#include <doctest/doctest.h>
#include <yyjson.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace kagami::test {

/// A parsed tool result; `root` is the structured JSON object.
struct ToolJson {
    std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc{nullptr, &yyjson_doc_free};
    yyjson_val* root = nullptr;

    [[nodiscard]] yyjson_val* get(const char* key) const { return yyjson_obj_get(root, key); }
    [[nodiscard]] double number(const char* key) const { return yyjson_get_num(get(key)); }
    [[nodiscard]] Vec3d vec3(const char* key) const {
        const yyjson_val* v = get(key);
        return {yyjson_get_num(yyjson_arr_get(v, 0)), yyjson_get_num(yyjson_arr_get(v, 1)),
                yyjson_get_num(yyjson_arr_get(v, 2))};
    }
};

inline constexpr std::uint64_t kTickNs = (1'000'000'000ULL / runtime::World::kTicksPerSecond) + 1;

struct McpRoom : RendererFixture {
    runtime::AssetLibrary assets;
    runtime::World world;
    runtime::FrameBuilder builder;
    agent_mcp::Session session;

    explicit McpRoom(Vec3d origin = {})
        : world(value(
              runtime::loadMirrorScene(
                  *renderer, assets, {.modelDirectory = KAGAMI_SAMPLE_MODEL_DIR, .origin = origin}),
              "loadMirrorScene")),
          builder(value(runtime::FrameBuilder::create(*renderer), "FrameBuilder::create")),
          session({.device = device.get(),
                   .renderer = renderer.get(),
                   .world = &world,
                   .assets = &assets,
                   .builder = &builder}) {}

    /// Calls a tool that must succeed and returns its structured result.
    ToolJson call(std::string_view tool, std::string_view arguments = "{}") {
        const agent_mcp::ToolOutput output = session.callTool(tool, arguments);
        INFO(tool << " " << arguments << " -> " << output.json);
        REQUIRE_FALSE(output.isError);
        ToolJson parsed;
        parsed.doc.reset(yyjson_read(output.json.data(), output.json.size(), YYJSON_READ_NOFLAG));
        REQUIRE(parsed.doc != nullptr);
        parsed.root = yyjson_doc_get_root(parsed.doc.get());
        return parsed;
    }

    /// A tool call that must be rejected.
    void reject(std::string_view tool, std::string_view arguments) {
        INFO(tool << " " << arguments);
        CHECK(session.callTool(tool, arguments).isError);
    }

    /// One simulated and rendered frame at the session extent.
    renderer::FrameReadback frame(renderer::Readback readbacks = renderer::Readback::None,
                                  std::array<std::uint32_t, 2> pickPixel = {0, 0}) {
        world.advance(kTickNs);
        return value(
            session.renderView(readbacks, pickPixel, renderer::Accumulation::Temporal, false),
            "renderView");
    }

    /// Packed handle of the entity named `name` (the id MCP tools take).
    [[nodiscard]] std::uint64_t entity(std::string_view name) const {
        for (const runtime::Entity e : world.registry().entities()) {
            if (runtime::nameOf(world.registry(), e) == name) {
                return e.packed();
            }
        }
        FAIL("no entity named " << name);
        return 0;
    }
};

/// Rec.2020 luminance of one RGBA radiance pixel.
inline double luminance(const renderer::FrameReadback& frame, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * frame.width) + x) * 4;
    return (0.2627 * frame.radiance.at(i)) + (0.678 * frame.radiance.at(i + 1)) +
           (0.0593 * frame.radiance.at(i + 2));
}

} // namespace kagami::test
