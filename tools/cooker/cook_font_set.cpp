// SPDX-License-Identifier: Apache-2.0
#include "cook_font_set.hpp"

#include "json_members.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::FontSet;

[[nodiscard]] std::string_view textOf(const yyjson_val* value) {
    return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                : std::string_view{};
}

/// Calls `item(name, value, path)` for every member of the object `key`, which may be absent.
[[nodiscard]] Result<void> eachMember(const yyjson_val* json, const char* key, const auto& item) {
    const yyjson_val* object = yyjson_obj_get(json, key);
    if (object == nullptr) {
        return {};
    }
    if (!yyjson_is_obj(object)) {
        return invalid(key, "expected an object");
    }
    yyjson_obj_iter iter = yyjson_obj_iter_with(object);
    while (yyjson_val* name = yyjson_obj_iter_next(&iter)) {
        const std::string text(textOf(name));
        if (Result<void> done =
                item(text, yyjson_obj_iter_get_val(name), std::format("{}.{}", key, text));
            !done) {
            return done;
        }
    }
    return {};
}

/// Appends the faces that the list `key` of `object` names.
[[nodiscard]] Result<void> readChain(const yyjson_val* object, const char* key,
                                     const std::string& where,
                                     const std::vector<FontSet::Face>& faces,
                                     FontSet::Chain& chain) {
    return eachOf(object, key, where, [&](const yyjson_val* name, const std::string& path) {
        const auto face = std::ranges::find(faces, textOf(name), &FontSet::Face::name);
        if (face == faces.end()) {
            return Result<void>(invalid(path, "expected the name of a face"));
        }
        chain.push_back(static_cast<std::uint32_t>(face - faces.begin()));
        return Result<void>{};
    });
}

} // namespace

Result<FontSet> parseFontSet(const yyjson_val* json) {
    const Members m(json, "fontset", {"faces", "fallback", "locales"});
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    FontSet set;
    if (auto read = eachMember(json, "faces",
                               [&set](const std::string& name, const yyjson_val* value,
                                      const std::string& path) -> Result<void> {
                                   const auto guid = parseGuid(textOf(value));
                                   if (!guid) {
                                       return invalid(path, "expected the GUID of a font");
                                   }
                                   set.faces.push_back({.name = name, .font = *guid});
                                   return {};
                               });
        !read) {
        return std::unexpected(read.error());
    }
    if (auto read = readChain(json, "fallback", {}, set.faces, set.fallback); !read) {
        return std::unexpected(read.error());
    }
    const yyjson_val* locales = yyjson_obj_get(json, "locales");
    if (auto read = eachMember(json, "locales",
                               [&](const std::string& name, const yyjson_val*, const std::string&) {
                                   FontSet::Locale& locale = set.locales.emplace_back();
                                   locale.name = name;
                                   return readChain(locales, name.c_str(), "locales", set.faces,
                                                    locale.chain);
                               });
        !read) {
        return std::unexpected(read.error());
    }
    return runtime::validateFontSet(set).transform([&] { return std::move(set); });
}

std::vector<Guid> dependenciesOf(const FontSet& set) {
    std::vector<Guid> out;
    out.reserve(set.faces.size());
    for (const FontSet::Face& face : set.faces) {
        out.push_back(face.font);
    }
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

} // namespace kagami::cooker
