// SPDX-License-Identifier: Apache-2.0
#include "security.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <string>
#include <system_error>
#include <vector>

namespace kagami::agent_mcp {
namespace {

constexpr std::string_view kTempPrefix = "/tmp/kagami-";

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

namespace {

/// The canonical form of an existing root directory.
[[nodiscard]] Result<std::filesystem::path> realDirectory(std::string_view path,
                                                          const std::filesystem::path& root) {
    std::error_code error;
    std::filesystem::path real = std::filesystem::canonical(root, error);
    if (error) {
        return denied(path, "its root directory does not exist");
    }
    return real;
}

/// The canonical /tmp/kagami-<name> root of an absolute sandbox path. The root must be a real
/// directory directly inside /tmp, not a symbolic link that leads elsewhere.
[[nodiscard]] Result<std::filesystem::path> tempRoot(std::string_view path,
                                                     const std::filesystem::path& given) {
    namespace fs = std::filesystem;
    if (!path.starts_with(kTempPrefix)) {
        return denied(path, "absolute paths must be under /tmp/kagami-*");
    }
    if (std::ranges::distance(given) < 4) {
        return denied(path, "it must name a file inside a /tmp/kagami-* directory");
    }
    const fs::path root =
        *std::next(given.begin(), 0) / *std::next(given.begin(), 1) / *std::next(given.begin(), 2);
    std::error_code error;
    if (fs::symlink_status(root, error).type() != fs::file_type::directory) {
        return denied(path, "its root is not a directory");
    }
    auto real = realDirectory(path, root);
    if (real && real->parent_path() != fs::canonical(root.parent_path(), error)) {
        return denied(path, "its root resolves outside /tmp");
    }
    return real;
}

} // namespace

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
    // A leading '/' marks a sandbox path on every platform (on Windows it is drive-relative).
    const bool temp = path.starts_with('/');
    if (!temp && projectRoot.empty()) {
        return denied(path, "relative paths need a project root");
    }
    const auto realRoot = temp ? tempRoot(path, given) : realDirectory(path, projectRoot);
    if (!realRoot) {
        return std::unexpected(realRoot.error());
    }
    std::error_code error;
    const fs::path target = temp ? given : projectRoot / given;
    const fs::path realParent = fs::canonical(target.parent_path(), error);
    if (error) {
        return denied(path, "its directory does not exist");
    }
    if (realParent != *realRoot && !inside(realParent, *realRoot)) {
        return denied(path, "it resolves outside its root");
    }
    fs::path file = realParent / target.filename();
    const fs::file_type type = fs::symlink_status(file, error).type();
    if (type != fs::file_type::not_found && type != fs::file_type::regular) {
        return denied(path, "it exists and is not a regular file");
    }
    return file;
}

namespace {

[[nodiscard]] Result<bool> verifyAssetParentLinks(std::string_view relativePath,
                                                  const std::filesystem::path& realRoot,
                                                  const std::filesystem::path& parentPath,
                                                  std::filesystem::path& outResolvedParent) {
    namespace fs = std::filesystem;
    std::error_code error;
    fs::path probe = realRoot;
    for (const fs::path& segment : parentPath) {
        probe /= segment;
        const fs::file_type type = fs::symlink_status(probe, error).type();
        if (type == fs::file_type::not_found) { // Sets `error` too.
            return false;
        }
        if (error) {
            return denied(relativePath, "cannot inspect parent directory");
        }
        const fs::path resolved = fs::canonical(probe, error);
        if (error) {
            return denied(relativePath, "parent directory resolves to a broken link");
        }
        if (resolved != realRoot && !inside(resolved, realRoot)) {
            return denied(relativePath, "it resolves outside its root");
        }
        probe = resolved;
    }
    outResolvedParent = std::move(probe);
    return true;
}

[[nodiscard]] Result<void> checkAssetPathSyntax(std::string_view relativePath) {
    const bool allowed = !relativePath.empty() && std::ranges::all_of(relativePath, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == '/' || c == '-';
    });
    if (!allowed) {
        return denied(relativePath, "only [A-Za-z0-9._/-] are allowed");
    }
    if (relativePath.starts_with('/') || relativePath.ends_with('/') ||
        relativePath.contains("//")) {
        return denied(relativePath, "must be a clean relative file path inside the project root");
    }
    const std::filesystem::path given(relativePath);
    for (const std::filesystem::path& part : given) {
        if (part == ".." || part == ".") {
            return denied(relativePath, "relative traversal segments are not allowed");
        }
    }
    std::string ext = given.extension().string();
    std::ranges::transform(ext, ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    constexpr std::array<std::string_view, 9> kAllowedExtensions{
        ".glb", ".vrm", ".png", ".jpg", ".hdr", ".wav", ".ies", ".luau", ".json"};
    if (!std::ranges::contains(kAllowedExtensions, ext)) {
        return denied(relativePath,
                      "extension must be one of .glb, .vrm, .png, .jpg, .hdr, .wav, .ies, .luau, "
                      ".json");
    }
    return {};
}

} // namespace

Result<std::string> resolveAssetPath(std::string_view relativePath,
                                     const std::filesystem::path& projectRoot) {
    namespace fs = std::filesystem;
    if (projectRoot.empty()) {
        return denied(relativePath, "asset import requires a project root");
    }
    if (auto ok = checkAssetPathSyntax(relativePath); !ok) {
        return std::unexpected(ok.error());
    }
    const fs::path given(relativePath);
    const auto realRoot = realDirectory(relativePath, projectRoot);
    if (!realRoot) {
        return std::unexpected(realRoot.error());
    }

    fs::path resolvedParent;
    const auto prefixExists =
        verifyAssetParentLinks(relativePath, *realRoot, given.parent_path(), resolvedParent);
    if (!prefixExists) {
        return std::unexpected(prefixExists.error());
    }
    if (*prefixExists) {
        std::error_code error;
        const fs::path target = resolvedParent / given.filename();
        const fs::file_type type = fs::symlink_status(target, error).type();
        if (error && type != fs::file_type::not_found) {
            return denied(relativePath, "cannot inspect target path");
        }
        if (type != fs::file_type::not_found && type != fs::file_type::regular) {
            return denied(relativePath, "target exists and is not a regular file");
        }
    }
    return given.lexically_normal().generic_string();
}

} // namespace kagami::agent_mcp
