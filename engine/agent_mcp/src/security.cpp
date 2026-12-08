// SPDX-License-Identifier: Apache-2.0
#include "security.hpp"

#include <algorithm>
#include <format>
#include <string>
#include <system_error>
#include <vector>

namespace kagami::agent_mcp {
namespace {

constexpr std::string_view kShellCharacters = "`$;|&<>\\";
constexpr std::string_view kTempPrefix = "/tmp/kagami-";

[[nodiscard]] bool shellLike(std::string_view text) {
    return std::ranges::any_of(text, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20U || byte == 0x7FU || kShellCharacters.contains(c);
    });
}

/// `text` in double quotes with quotes, backslashes and control bytes escaped (libstdc++ 14
/// has no "{:?}").
[[nodiscard]] std::string quoted(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20U || byte == 0x7FU) {
            out += std::format("\\x{:02x}", byte);
        } else {
            out += c;
        }
    }
    return out + '"';
}

[[nodiscard]] std::unexpected<Error> denied(std::string_view path, std::string_view why) {
    return makeError(ErrorCode::InvalidArgument,
                     std::format("path {} rejected: {}", quoted(path), why));
}

/// `path` lies inside `root` (both absolute and free of symbolic links).
[[nodiscard]] bool inside(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto [rootEnd, pathAt] = std::ranges::mismatch(root, path);
    return rootEnd == root.end() && pathAt != path.end();
}

} // namespace

std::optional<std::string> rejectShellLike(yyjson_val* value, yyjson_val const* program) {
    // Iterative: argument nesting depth is caller-controlled.
    std::vector<yyjson_val*> pending{value};
    while (!pending.empty()) {
        const yyjson_val* current = pending.back();
        pending.pop_back();
        if (yyjson_is_str(current) && current != program) {
            const std::string_view text(yyjson_get_str(current), yyjson_get_len(current));
            if (shellLike(text)) {
                return std::format("argument text {} holds a control character or one of {}",
                                   quoted(text), kShellCharacters);
            }
            continue;
        }
        if (yyjson_is_arr(current)) {
            yyjson_val* item = nullptr;
            yyjson_arr_iter iter = yyjson_arr_iter_with(current);
            while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
                pending.push_back(item);
            }
            continue;
        }
        if (yyjson_is_obj(current)) {
            yyjson_val* key = nullptr;
            yyjson_obj_iter iter = yyjson_obj_iter_with(current);
            while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
                pending.push_back(key);
                pending.push_back(yyjson_obj_iter_get_val(key));
            }
        }
    }
    return std::nullopt;
}

Result<std::filesystem::path> resolveWritePath(std::string_view path,
                                               const std::filesystem::path& projectRoot) {
    namespace fs = std::filesystem;
    const bool allowed = !path.empty() && std::ranges::all_of(path, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == '/' || c == '-';
    });
    if (!allowed) {
        return denied(path, "only [A-Za-z0-9._/-] are allowed");
    }
    if (!path.ends_with(".json")) {
        return denied(path, "must end in .json");
    }
    const fs::path given(path);
    if (std::ranges::any_of(given, [](const fs::path& part) { return part == ".."; })) {
        return denied(path, "\"..\" is not allowed");
    }
    fs::path root;
    if (given.is_absolute()) {
        if (!path.starts_with(kTempPrefix)) {
            return denied(path, "absolute paths must be under /tmp/kagami-*");
        }
        // The /tmp/kagami-<name> directory itself is the root.
        root = *std::next(given.begin(), 0) / *std::next(given.begin(), 1) /
               *std::next(given.begin(), 2);
    } else {
        if (projectRoot.empty()) {
            return denied(path, "relative paths need a project root");
        }
        root = projectRoot;
    }
    std::error_code error;
    const fs::path realRoot = fs::canonical(root, error);
    if (error) {
        return denied(path, "its root directory does not exist");
    }
    const fs::path target = given.is_absolute() ? given : projectRoot / given;
    const fs::path realParent = fs::canonical(target.parent_path(), error);
    if (error) {
        return denied(path, "its directory does not exist");
    }
    if (realParent != realRoot && !inside(realParent, realRoot)) {
        return denied(path, "it resolves outside its root");
    }
    fs::path file = realParent / target.filename();
    if (fs::is_symlink(file, error)) {
        return denied(path, "it is a symbolic link");
    }
    return file;
}

} // namespace kagami::agent_mcp
