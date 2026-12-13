// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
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
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

struct DirectoryWatch {
    std::filesystem::path path;
    HANDLE handle;
};

struct WatchState {
    std::vector<DirectoryWatch> watches;
    std::unordered_set<std::filesystem::path> directories;
};

constexpr DWORD kChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                           FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                           FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_ATTRIBUTES;

[[nodiscard]] Result<void> addDirectory(WatchState& state, const std::filesystem::path& directory) {
    if (!state.directories.emplace(directory).second) {
        return {};
    }
    const HANDLE handle = FindFirstChangeNotificationW(directory.c_str(), FALSE, kChanges);
    if (handle == INVALID_HANDLE_VALUE) {
        state.directories.erase(directory);
        return makeError(ErrorCode::NotFound, std::format("cannot watch {} (error {})",
                                                          directory.string(), GetLastError()));
    }
    state.watches.push_back({directory, handle});
    return {};
}

/// Watches every directory below `root` not yet watched; false when one could not be listed or
/// watched.
[[nodiscard]] bool scanDirectories(WatchState& state, const std::filesystem::path& root) {
    std::error_code error;
    bool complete = true;
    for (auto it = std::filesystem::recursive_directory_iterator(root, error);
         !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        std::error_code entryError;
        if (!it->is_directory(entryError)) {
            complete = complete && !entryError;
            continue;
        }
        if (!addDirectory(state, it->path())) {
            // Skip the directory, so an unreadable one does not end the walk over its siblings.
            complete = false;
            it.disable_recursion_pending();
        }
    }
    return complete && !error;
}

void pruneDirectories(WatchState& state) {
    std::error_code error;
    for (auto it = state.watches.begin(); it != state.watches.end();) {
        if (std::filesystem::is_directory(it->path, error) && !error) {
            ++it;
            continue;
        }
        FindCloseChangeNotification(it->handle);
        state.directories.erase(it->path);
        it = state.watches.erase(it);
        error.clear();
    }
}

void close(WatchState& state) noexcept {
    for (const DirectoryWatch& watch : state.watches) {
        FindCloseChangeNotification(watch.handle);
    }
}

[[nodiscard]] WatchState* stateOf(std::intptr_t handle) noexcept {
    // FileWatcher stores the platform-private state pointer as an opaque integer.
    return reinterpret_cast<WatchState*>(handle);
}

} // namespace

Result<FileWatcher> FileWatcher::create(const std::filesystem::path& root) {
    std::error_code error;
    if (!std::filesystem::is_directory(root, error) || error) {
        return makeError(ErrorCode::NotFound, std::format("cannot watch {}", root.string()));
    }
    auto state = std::make_unique<WatchState>();
    if (auto added = addDirectory(*state, root); !added) {
        return std::unexpected(added.error());
    }
    if (!scanDirectories(*state, root)) {
        close(*state);
        return makeError(ErrorCode::Platform,
                         std::format("cannot watch every directory below {}", root.string()));
    }
    // Store WatchState behind the platform-neutral opaque integer field.
    return FileWatcher(root, reinterpret_cast<std::intptr_t>(state.release()));
}

FileWatcher::FileWatcher(FileWatcher&& other) noexcept
    : root_(std::move(other.root_)), handle_(std::exchange(other.handle_, -1)),
      incomplete_(other.incomplete_) {}

FileWatcher& FileWatcher::operator=(FileWatcher&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (handle_ != -1) {
        WatchState* state = stateOf(handle_);
        close(*state);
        delete state;
    }
    root_ = std::move(other.root_);
    handle_ = std::exchange(other.handle_, -1);
    incomplete_ = other.incomplete_;
    return *this;
}

FileWatcher::~FileWatcher() {
    if (handle_ == -1) {
        return;
    }
    WatchState* state = stateOf(handle_);
    close(*state);
    delete state;
}

bool FileWatcher::poll() {
    KAGAMI_ASSERT(handle_ != -1, "poll() on a moved-from FileWatcher");
    WatchState& state = *stateOf(handle_);
    bool changed = false;
    for (const DirectoryWatch& watch : state.watches) {
        while (WaitForSingleObject(watch.handle, 0) == WAIT_OBJECT_0) {
            changed = true;
            if (FindNextChangeNotification(watch.handle) == FALSE) {
                changed = true;
                break;
            }
        }
    }
    pruneDirectories(state);
    // A directory watched only now may have changed while it was not: report it once more.
    const bool wasIncomplete = incomplete_;
    if (changed || incomplete_) {
        incomplete_ = !scanDirectories(state, root_);
    }
    return changed || wasIncomplete || incomplete_;
}

} // namespace kagami::platform
