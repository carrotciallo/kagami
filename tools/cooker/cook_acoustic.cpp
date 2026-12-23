// SPDX-License-Identifier: Apache-2.0
#include "cook_acoustic.hpp"

#include <kagami/core/json.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <algorithm>
#include <cstddef>
#include <format>

namespace kagami::cooker {
namespace {

/// Schema names start with a capital and are ASCII.
[[nodiscard]] std::string presetName(std::string_view name) {
    std::string lower(name);
    lower.front() = static_cast<char>(lower.front() - 'A' + 'a');
    return lower;
}

[[nodiscard]] Result<std::uint32_t> preset(const yyjson_val* value) {
    if (!yyjson_is_str(value)) {
        return makeError(ErrorCode::InvalidArgument, "expected the name of an acoustic preset");
    }
    return acousticPreset({yyjson_get_str(value), yyjson_get_len(value)});
}

} // namespace

Result<std::uint32_t> acousticPreset(std::string_view name) {
    std::string known;
    for (const reflect::EnumValue& value : gpu::reflection::kAcousticValues) {
        const std::string candidate = presetName(value.name);
        if (candidate == name) {
            return static_cast<std::uint32_t>(value.value);
        }
        known += known.empty() ? candidate : ", " + candidate;
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("unknown acoustic preset '{}' (one of {})", name, known));
}

Result<void> applyAcoustic(const yyjson_val* overrides, std::span<const std::string> names,
                           std::span<runtime::cooked::Material> materials) {
    if (overrides == nullptr) {
        return {};
    }
    if (!yyjson_is_obj(overrides)) {
        const auto all = preset(overrides);
        if (!all) {
            return makeError(all.error().code, "acoustic: " + all.error().message);
        }
        for (runtime::cooked::Material& material : materials) {
            material.acoustic = *all;
        }
        return {};
    }
    yyjson_obj_iter iter = yyjson_obj_iter_with(overrides);
    while (yyjson_val* key = yyjson_obj_iter_next(&iter)) {
        const std::string name(yyjson_get_str(key), yyjson_get_len(key));
        const auto matches = std::ranges::count(names, name);
        if (name.empty() || matches != 1) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("acoustic.{}: {} model materials have this name (need one)", name,
                            name.empty() ? 0 : matches));
        }
        const auto one = preset(yyjson_obj_iter_get_val(key));
        if (!one) {
            return makeError(one.error().code,
                             std::format("acoustic.{}: {}", name, one.error().message));
        }
        const auto index = std::ranges::find(names, name) - names.begin();
        materials[static_cast<std::size_t>(index)].acoustic = *one;
    }
    return {};
}

} // namespace kagami::cooker
