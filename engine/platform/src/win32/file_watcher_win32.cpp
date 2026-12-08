// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/file_watcher.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>

#include <format>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

struct WatchState {
    std::vector<HANDLE> handles;
    std::unordered_set<std::filesystem::path> directories;
};

constexpr DWORD kChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                           FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                           FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_ATTRIBUTES;

[[nodiscard]] Result<void> addDirectory(WatchState& state,
                                        const std::filesystem::path& directory) {
    if (!state.directories.emplace(directory).second) {
        return {};
    }
    // Per-directory notifications (rather than subtree notifications) work on Wine as well as
    // Windows, and make newly-created directories observable after the next scan.
    const HANDLE handle = FindFirstChangeNotificationW(directory.c_str(), FALSE, kChanges);
    if (handle == INVALID_HANDLE_VALUE) {
        state.directories.erase(directory);
        return makeError(ErrorCode::Platform,
                         std::format("cannot watch {} (error {})", directory.string(), GetLastError()));
    }
    state.handles.push_back(handle);
    return {};
}

void scanNewDirectories(WatchState& state, const std::filesystem::path& root) {
    std::error_code error;
    for (auto it = std::filesystem::recursive_directory_iterator(root, error);
         !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        if (!it->is_directory(error)) {
            continue;
        }
        (void)addDirectory(state, it->path());
    }
}

void close(WatchState& state) noexcept {
    for (const HANDLE handle : state.handles) {
        FindCloseChangeNotification(handle);
    }
}

} // namespace

Result<FileWatcher> FileWatcher::create(const std::filesystem::path& root) {
    auto state = std::make_unique<WatchState>();
    auto added = addDirectory(*state, root);
    if (!added) {
        return std::unexpected(added.error());
    }
    scanNewDirectories(*state, root);
    return FileWatcher(root, reinterpret_cast<std::intptr_t>(state.release()));
}

FileWatcher::FileWatcher(FileWatcher&& other) noexcept
    : root_(std::move(other.root_)), handle_(std::exchange(other.handle_, -1)) {}

FileWatcher& FileWatcher::operator=(FileWatcher&& other) noexcept {
    if (this != &other) {
        if (handle_ != -1) {
            auto* state = reinterpret_cast<WatchState*>(handle_);
            close(*state);
            delete state;
        }
        root_ = std::move(other.root_);
        handle_ = std::exchange(other.handle_, -1);
    }
    return *this;
}

FileWatcher::~FileWatcher() {
    if (handle_ != -1) {
        auto* state = reinterpret_cast<WatchState*>(handle_);
        close(*state);
        delete state;
    }
}

bool FileWatcher::poll() {
    auto& state = *reinterpret_cast<WatchState*>(handle_);
    bool changed = false;
    for (const HANDLE handle : state.handles) {
        if (WaitForSingleObject(handle, 0) != WAIT_OBJECT_0) {
            continue;
        }
        changed = true;
        FindNextChangeNotification(handle);
    }
    if (changed) {
        scanNewDirectories(state, root_);
    }
    return changed;
}

} // namespace kagami::platform
