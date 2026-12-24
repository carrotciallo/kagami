// SPDX-License-Identifier: Apache-2.0
#pragma once

// Strict reading of hand-written JSON objects (metas, recipes) for the cooker.

#include <kagami/core/error.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {

[[nodiscard]] inline std::string_view asText(std::span<const std::byte> bytes) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): UTF-8 bytes viewed as chars.
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] inline Result<json::Doc> parseJson(std::span<const std::byte> bytes,
                                                 const std::string& what) {
    auto doc = json::read(asText(bytes));
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: {}", what, doc.error().message));
    }
    return doc;
}

/// Optional members of one hand-written JSON object. Absent members keep their defaults; the
/// first unknown key or wrongly typed member is kept in `error`, so a typo fails the cook instead
/// of silently cooking with a default.
struct Members {
    const yyjson_val* object;
    std::string path;
    std::optional<std::string> error;

    Members(const yyjson_val* json, std::string where,
            std::initializer_list<std::string_view> allowed)
        : object(json), path(std::move(where)) {
        if (object != nullptr && !yyjson_is_obj(object)) {
            error = std::format("{}: expected an object", path);
        } else if (auto key = json::unknownKey(object, allowed)) {
            error = std::format("{}: unknown key '{}'", path, *key);
        }
    }

    [[nodiscard]] std::string_view text(const char* key) {
        const yyjson_val* value = yyjson_obj_get(object, key);
        if (value != nullptr && !yyjson_is_str(value)) {
            expected(key, "a string");
        }
        return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                    : std::string_view{};
    }

    [[nodiscard]] float number(const char* key, float fallback) {
        return numbers<1>(key, {fallback})[0];
    }

    /// N > 1 reads an array of N numbers; N == 1 a single number.
    template <std::size_t N, typename T = float>
    [[nodiscard]] std::array<T, N> numbers(const char* key, std::array<T, N> fallback) {
        const yyjson_val* value = yyjson_obj_get(object, key);
        if (value == nullptr) {
            return fallback;
        }
        if constexpr (N == 1) {
            if (!yyjson_is_num(value)) {
                expected(key, "a number");
                return fallback;
            }
            return {static_cast<T>(yyjson_get_num(value))};
        } else {
            std::array<T, N> out{};
            for (std::size_t i = 0; i < N; ++i) {
                const yyjson_val* element = yyjson_arr_get(value, i);
                if (!yyjson_is_arr(value) || yyjson_arr_size(value) != N ||
                    !yyjson_is_num(element)) {
                    expected(key, std::format("an array of {} numbers", N));
                    return fallback;
                }
                out.at(i) = static_cast<T>(yyjson_get_num(element));
            }
            return out;
        }
    }

    [[nodiscard]] bool flag(const char* key, bool fallback) {
        const yyjson_val* value = yyjson_obj_get(object, key);
        if (value != nullptr && !yyjson_is_bool(value)) {
            expected(key, "true or false");
        }
        return yyjson_is_bool(value) ? yyjson_get_bool(value) : fallback;
    }

    [[nodiscard]] Vec3 vec3(const char* key, const Vec3& fallback) {
        const auto v = numbers<3>(key, {fallback.x, fallback.y, fallback.z});
        return {v[0], v[1], v[2]};
    }

    /// The recorded error, or success.
    [[nodiscard]] Result<void> result() const {
        if (error) {
            return makeError(ErrorCode::InvalidArgument, *error);
        }
        return {};
    }

private:
    void expected(const char* key, std::string_view what) {
        if (!error) {
            error = std::format("{}.{}: expected {}", path, key, what);
        }
    }
};

/// An error in a hand-written file, at `path` in it.
[[nodiscard]] inline std::unexpected<Error> invalid(const std::string& path,
                                                    std::string_view message) {
    return makeError(ErrorCode::InvalidArgument, std::format("{}: {}", path, message));
}

/// Calls `item(value, path)` for every element of the array `key` of `object`; no such member is
/// an empty array.
[[nodiscard]] inline Result<void> eachOf(const yyjson_val* object, const char* key,
                                         const std::string& where, auto&& item) {
    const yyjson_val* array = yyjson_obj_get(object, key);
    const std::string path = where.empty() ? key : std::format("{}.{}", where, key);
    if (array != nullptr && !yyjson_is_arr(array)) {
        return invalid(path, "expected a list");
    }
    for (std::size_t i = 0; i < yyjson_arr_size(array); ++i) {
        if (Result<void> done = item(yyjson_arr_get(array, i), std::format("{}[{}]", path, i));
            !done) {
            return done;
        }
    }
    return {};
}

} // namespace kagami::cooker
