// SPDX-License-Identifier: Apache-2.0
#pragma once

// Thin RAII and accessor helpers over yyjson for the MCP server.

#include <kagami/core/math.hpp>

#include <yyjson.h>

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::agent_mcp::json {

struct DocDeleter {
    void operator()(yyjson_doc* doc) const noexcept { yyjson_doc_free(doc); }
};
struct MutDocDeleter {
    void operator()(yyjson_mut_doc* doc) const noexcept { yyjson_mut_doc_free(doc); }
};
using Doc = std::unique_ptr<yyjson_doc, DocDeleter>;
using MutDoc = std::unique_ptr<yyjson_mut_doc, MutDocDeleter>;

[[nodiscard]] inline Doc parse(std::string_view text) {
    return Doc(yyjson_read(text.data(), text.size(), YYJSON_READ_NOFLAG));
}

[[nodiscard]] inline MutDoc makeDoc() {
    return MutDoc(yyjson_mut_doc_new(nullptr));
}

/// Serializes `root` (compact, one line as MCP stdio framing requires).
[[nodiscard]] inline std::string write(yyjson_mut_doc* doc, yyjson_mut_val* root) {
    yyjson_mut_doc_set_root(doc, root);
    std::size_t length = 0;
    char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &length);
    if (raw == nullptr) {
        return {};
    }
    std::string out(raw, length);
    std::free(raw); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): yyjson
                    // allocates with malloc.
    return out;
}

[[nodiscard]] inline std::optional<double> number(yyjson_val const* obj, const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    return yyjson_is_num(v) ? std::optional(yyjson_get_num(v)) : std::nullopt;
}

[[nodiscard]] inline std::optional<std::string_view> string(yyjson_val const* obj,
                                                            const char* key) {
    yyjson_val const* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) {
        return std::nullopt;
    }
    return std::string_view(yyjson_get_str(v), yyjson_get_len(v));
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
