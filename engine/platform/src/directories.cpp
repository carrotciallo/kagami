// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/directories.hpp>

#include <algorithm>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shlobj.h>
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace kagami::platform {
namespace {

/// An id becomes the name of a directory, so it is a plain name on every system.
bool validId(std::string_view id) {
    const auto plain = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '-' || c == '_';
    };
    return !id.empty() && id.size() <= 128 && id.front() != '.' && id.back() != '.' &&
           std::ranges::all_of(id, plain);
}

#ifdef _WIN32
Result<UserDirectories> systemDirectories(std::string_view id) {
    PWSTR folder = nullptr;
    const HRESULT found =
        SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &folder);
    const std::filesystem::path local = SUCCEEDED(found) ? folder : L"";
    CoTaskMemFree(folder);
    if (local.empty()) {
        return makeError(ErrorCode::Platform, "the user has no local application data folder");
    }
    const std::filesystem::path base = local / id;
    return UserDirectories{
        .config = base / "config", .data = base / "data", .cache = base / "cache"};
}
#else
/// A relative path in these variables counts as unset (XDG Base Directory Specification).
std::filesystem::path absoluteFromEnvironment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing in the engine changes the environment
    const char* value = std::getenv(name);
    const std::filesystem::path path = value != nullptr ? value : "";
    return path.is_absolute() ? path : std::filesystem::path{};
}

Result<UserDirectories> systemDirectories(std::string_view id) {
    const std::filesystem::path home = absoluteFromEnvironment("HOME");
    UserDirectories out{.config = absoluteFromEnvironment("XDG_CONFIG_HOME"),
                        .data = absoluteFromEnvironment("XDG_DATA_HOME"),
                        .cache = absoluteFromEnvironment("XDG_CACHE_HOME")};
    for (const auto& [path, fallback] :
         {std::pair{&out.config, ".config"}, {&out.data, ".local/share"}, {&out.cache, ".cache"}}) {
        if (path->empty() && home.empty()) {
            return makeError(ErrorCode::NotFound, "HOME is not set to an absolute path");
        }
        *path = (path->empty() ? home / fallback : *path) / id;
    }
    return out;
}
#endif

} // namespace

Result<std::filesystem::path> executableDirectory() {
#ifdef _WIN32
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return makeError(ErrorCode::Platform, "GetModuleFileNameW failed");
        }
        if (length < path.size()) { // Otherwise it was cut off.
            path.resize(length);
            return std::filesystem::path(path).parent_path();
        }
        path.resize(path.size() * 2);
    }
#else
    std::error_code error;
    const std::filesystem::path program = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return makeError(ErrorCode::Platform, "cannot read /proc/self/exe: " + error.message());
    }
    return program.parent_path();
#endif
}

Result<UserDirectories> userDirectories(std::string_view id, const std::filesystem::path& root) {
    if (!validId(id)) {
        return makeError(ErrorCode::InvalidArgument,
                         "not an application id: \"" + std::string(id) + "\"");
    }
    auto out = root.empty() ? systemDirectories(id)
                            : Result<UserDirectories>(UserDirectories{.config = root / "config",
                                                                      .data = root / "data",
                                                                      .cache = root / "cache"});
    if (!out) {
        return out;
    }
    for (const std::filesystem::path* directory : {&out->config, &out->data, &out->cache}) {
        std::error_code error;
        std::filesystem::create_directories(*directory, error);
        if (error) {
            return makeError(ErrorCode::Io, "cannot create the directory " + directory->string() +
                                                ": " + error.message());
        }
    }
    return out;
}

} // namespace kagami::platform
