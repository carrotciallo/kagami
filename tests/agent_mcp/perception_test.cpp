// SPDX-License-Identifier: Apache-2.0
// Perception helpers and the JSON-RPC protocol layer (no GPU needed for either).
#include <kagami/agent_mcp/perception.hpp>
#include <kagami/agent_mcp/session.hpp>

#include <doctest/doctest.h>
#include <stb_image.h>
#include <yyjson.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <vector>

namespace kagami::agent_mcp {
namespace {

/// Gray RGBA radiance pixels with the given luminances (nits).
std::vector<float> grayPixels(const std::vector<float>& nits) {
    std::vector<float> rgba;
    for (const float y : nits) {
        rgba.insert(rgba.end(), {y, y, y, 1.0F});
    }
    return rgba;
}

struct ParsedReply {
    std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc{nullptr, &yyjson_doc_free};
    yyjson_val* root = nullptr;
};

ParsedReply parse(const std::string& text) {
    ParsedReply reply;
    reply.doc.reset(yyjson_read(text.data(), text.size(), YYJSON_READ_NOFLAG));
    REQUIRE(reply.doc != nullptr);
    reply.root = yyjson_doc_get_root(reply.doc.get());
    return reply;
}

/// Sends one message that must be answered and parses the reply.
ParsedReply exchange(Session& session, std::string_view message) {
    const auto reply = session.handle(message);
    REQUIRE(reply.has_value());
    return parse(reply.value_or(""));
}

} // namespace

TEST_CASE("luminance percentiles and the over-driven flag") {
    std::vector<float> nits(1000, 100.0F);
    for (std::size_t i = 0; i < 20; ++i) { // 2 % of the pixels far over white.
        nits[i] = 1e6F;
    }
    // EV100 10: exposure 1 / (1.2 * 1024); 100 nits is relative 0.08, 1e6 nits relative 814.
    const LuminanceStats bright = luminanceStats(grayPixels(nits), 10.0F);
    CHECK(bright.p50 == doctest::Approx(100.0).epsilon(1e-6));
    CHECK(bright.max == doctest::Approx(1e6).epsilon(1e-6));
    CHECK(bright.p99 == doctest::Approx(1e6).epsilon(1e-6));
    CHECK(bright.overdriven);

    nits.assign(1000, 100.0F);
    nits[0] = 1e6F; // A single hot pixel is reported as max but does not flag.
    const LuminanceStats normal = luminanceStats(grayPixels(nits), 10.0F);
    CHECK(normal.max == doctest::Approx(1e6).epsilon(1e-6));
    CHECK(normal.p99Relative == doctest::Approx(100.0 / (1.2 * 1024.0)).epsilon(1e-6));
    CHECK_FALSE(normal.overdriven);
    CHECK(normal.bandFractions.back() == doctest::Approx(0.001));

    // Non-finite radiance and extreme EV100 must still produce finite telemetry (no nth_element
    // UB).
    const std::vector<float> bad{std::numeric_limits<float>::quiet_NaN(),
                                 std::numeric_limits<float>::infinity(), 10.0F, 10.0F};
    const LuminanceStats sanitized = luminanceStats(grayPixels(bad), 200.0F);
    CHECK(std::isfinite(sanitized.p50));
    CHECK(std::isfinite(sanitized.p99));
    CHECK(std::isfinite(sanitized.max));
    CHECK(std::isfinite(sanitized.p99Relative));
    CHECK(sanitized.nonFinite == 2);
    CHECK(sanitized.bandFractions.back() == doctest::Approx(0.5));
    CHECK(std::isfinite(luminanceStats(grayPixels(bad), -20.0F).p99Relative));

    // Overflowed pixels count as the brightest, as false color paints them over-driven.
    nits.assign(1000, 10.0F);
    for (std::size_t i = 0; i < 50; ++i) {
        nits[i] = std::numeric_limits<float>::infinity();
    }
    const LuminanceStats overflowed = luminanceStats(grayPixels(nits), 10.0F);
    CHECK(overflowed.overdriven);
    CHECK(overflowed.nonFinite == 50);
    CHECK(overflowed.p50 == doctest::Approx(10.0).epsilon(1e-6));
}

TEST_CASE("false color bands follow exposure-relative luminance") {
    // EV100 = log2(1/1.2) makes the exposure exactly 1, so relative luminance equals nits.
    const auto ev = static_cast<float>(std::log2(1.0 / 1.2));
    const auto pixels = grayPixels({0.18F, 0.5F, 2.0F, 100.0F});
    const auto rgba = falseColor(pixels, ev);
    const auto bands = falseColorBands();
    const auto stats = luminanceStats(pixels, ev);
    const std::array expectedFractions{0.0, 0.0, 0.0, 0.25, 0.25, 0.25, 0.0, 0.25};
    CHECK(stats.bandFractions == expectedFractions);
    const auto colorOf = [&rgba](std::size_t pixel) {
        return std::array{rgba[pixel * 4], rgba[(pixel * 4) + 1], rgba[(pixel * 4) + 2]};
    };
    CHECK(colorOf(0) == bands[3].color); // Mid grey.
    CHECK(colorOf(1) == bands[4].color);
    CHECK(colorOf(2) == bands[5].color);
    CHECK(colorOf(3) == bands.back().color); // Over-driven.
}

TEST_CASE("PNG and base64 encoding round-trip") {
    const std::vector<std::uint8_t> rgba{255, 0, 0,   255, 0, 255, 0, 255,
                                         0,   0, 255, 255, 9, 8,   7, 255};
    const auto png = encodePng(2, 2, rgba);
    REQUIRE(png.has_value());
    int w = 0;
    int h = 0;
    int channels = 0;
    std::vector<stbi_uc> file(png->size());
    std::memcpy(file.data(), png->data(), png->size());
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decoded(
        stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &w, &h, &channels, 4),
        &stbi_image_free);
    REQUIRE(decoded != nullptr);
    CHECK(w == 2);
    CHECK(h == 2);
    CHECK(std::equal(rgba.begin(), rgba.end(), decoded.get()));

    const auto bytes = [](std::string_view s) {
        return std::as_bytes(std::span(s.data(), s.size()));
    };
    CHECK(base64(bytes("")).empty());
    CHECK(base64(bytes("f")) == "Zg==");
    CHECK(base64(bytes("fo")) == "Zm8=");
    CHECK(base64(bytes("foo")) == "Zm9v");
    CHECK(base64(bytes("foobar")) == "Zm9vYmFy");
}

TEST_CASE("JSON-RPC framing: initialize, tools/list, errors and notifications") {
    Session session({}, {}); // Protocol paths never touch the targets.
    const auto init = exchange(
        session,
        R"({"jsonrpc":"2.0","id":7,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})");
    CHECK(yyjson_get_int(yyjson_obj_get(init.root, "id")) == 7);
    const yyjson_val* result = yyjson_obj_get(init.root, "result");
    CHECK(std::string(yyjson_get_str(yyjson_obj_get(result, "protocolVersion"))) == "2025-06-18");

    CHECK_FALSE(session.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));

    const auto list = exchange(session, R"({"jsonrpc":"2.0","id":"a","method":"tools/list"})");
    const yyjson_val* tools = yyjson_obj_get(yyjson_obj_get(list.root, "result"), "tools");
    CHECK(yyjson_arr_size(tools) == 48); // Default policy: no AssetWrite (scene_save).

    const auto parseError = exchange(session, "{not json");
    CHECK(yyjson_get_int(yyjson_obj_get(yyjson_obj_get(parseError.root, "error"), "code")) ==
          -32700);
    const auto unknown = exchange(session, R"({"jsonrpc":"2.0","id":1,"method":"nope"})");
    CHECK(yyjson_get_int(yyjson_obj_get(yyjson_obj_get(unknown.root, "error"), "code")) == -32601);

    const auto badTool = exchange(
        session,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"no_such_tool"}})");
    CHECK(yyjson_get_bool(yyjson_obj_get(yyjson_obj_get(badTool.root, "result"), "isError")));

    // Non-object root and object without method must return -32600 with id null.
    const auto nonObj = exchange(session, "[1, 2, 3]");
    CHECK(yyjson_get_int(yyjson_obj_get(yyjson_obj_get(nonObj.root, "error"), "code")) == -32600);
    CHECK(yyjson_is_null(yyjson_obj_get(nonObj.root, "id")));
    const auto noMethod = exchange(session, R"({"jsonrpc":"2.0"})");
    CHECK(yyjson_get_int(yyjson_obj_get(yyjson_obj_get(noMethod.root, "error"), "code")) == -32600);
    CHECK(yyjson_is_null(yyjson_obj_get(noMethod.root, "id")));
}

} // namespace kagami::agent_mcp
