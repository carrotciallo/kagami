// SPDX-License-Identifier: Apache-2.0
#pragma once

// Thin RAII and accessor helpers over yyjson for the MCP server.

#include <kagami/core/assert.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::agent_mcp::json {

using kagami::json::Doc;
using kagami::json::MutDoc;
using kagami::json::read;

[[nodiscard]] inline MutDoc makeDoc() {
    return MutDoc(yyjson_mut_doc_new(nullptr));
}

/// Serializes `root` (compact, one line as MCP stdio framing requires).
[[nodiscard]] inline std::string write(yyjson_mut_doc* doc, yyjson_mut_val* root) {
    yyjson_mut_doc_set_root(doc, root);
    return kagami::json::write(doc, YYJSON_WRITE_NOFLAG);
}

/// Serializes a read-only value compactly; empty only when yyjson runs out of memory.
[[nodiscard]] inline std::string write(yyjson_val const* value) {
    std::size_t length = 0;
    char* raw = yyjson_val_write(value, YYJSON_WRITE_NOFLAG, &length);
    if (raw == nullptr) {
        return {};
    }
    std::string out(raw, length);
    std::free(raw); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): yyjson
                    // allocates with malloc.
    return out;
}

/// Copies a JSON text into `doc` as a mutable value (nullptr if it does not parse).
[[nodiscard]] inline yyjson_mut_val* embed(yyjson_mut_doc* doc, std::string_view text) {
    const auto parsed = read(text);
    return parsed ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed->get())) : nullptr;
}

[[nodiscard]] inline std::optional<double> number(yyjson_val const* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    return yyjson_is_num(v) ? std::optional(yyjson_get_num(v)) : std::nullopt;
}

/// Number member already verified by catalog schema validation.
[[nodiscard]] inline double requireNumber(yyjson_val const* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    KAGAMI_ASSERT(yyjson_is_num(v), "schema-validated argument must be a number");
    return yyjson_get_num(v);
}

[[nodiscard]] inline std::optional<std::string_view> string(yyjson_val const* obj,
                                                            const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) {
        return std::nullopt;
    }
    return std::string_view(yyjson_get_str(v), yyjson_get_len(v));
}

/// String member already verified by catalog schema validation.
[[nodiscard]] inline std::string_view requireString(yyjson_val const* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    KAGAMI_ASSERT(yyjson_is_str(v), "schema-validated argument must be a string");
    return {yyjson_get_str(v), yyjson_get_len(v)};
}

/// Fixed-size numeric array.
template <std::size_t N>
[[nodiscard]] std::optional<std::array<double, N>> numbers(yyjson_val* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) != N) {
        return std::nullopt;
    }
    std::array<double, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        yyjson_val const* item = yyjson_arr_get(v, i);
        if (!yyjson_is_num(item)) {
            return std::nullopt;
        }
        out.at(i) = yyjson_get_num(item);
    }
    return out;
}

/// Fixed-size numeric array already verified by catalog schema validation.
template <std::size_t N>
[[nodiscard]] std::array<double, N> requireNumbers(yyjson_val const* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    KAGAMI_ASSERT(yyjson_is_arr(v) && yyjson_arr_size(v) == N,
                  "schema-validated argument must be a numeric array");
    std::array<double, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        yyjson_val const* item = yyjson_arr_get(v, i);
        KAGAMI_ASSERT(yyjson_is_num(item), "schema-validated array item must be a number");
        out.at(i) = yyjson_get_num(item);
    }
    return out;
}

[[nodiscard]] inline yyjson_mut_val* array(yyjson_mut_doc* doc,
                                           std::initializer_list<double> values) {
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (const double v : values) {
        yyjson_mut_arr_add_real(doc, arr, v);
    }
    return arr;
}

[[nodiscard]] inline yyjson_mut_val* vec3(yyjson_mut_doc* doc, const Vec3d& v) {
    return array(doc, {v.x, v.y, v.z});
}

[[nodiscard]] inline yyjson_mut_val* vec3(yyjson_mut_doc* doc, const Vec3& v) {
    return array(doc, {double{v.x}, double{v.y}, double{v.z}});
}

[[nodiscard]] inline yyjson_mut_val* quat(yyjson_mut_doc* doc, const Quat& q) {
    return array(doc, {double{q.x}, double{q.y}, double{q.z}, double{q.w}});
}

} // namespace kagami::agent_mcp::json
