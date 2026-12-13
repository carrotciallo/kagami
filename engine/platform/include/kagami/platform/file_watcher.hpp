// SPDX-License-Identifier: Apache-2.0
#pragma once

// Recursive change notification for a directory tree (inotify / Win32 change notifications),
// used by the asset cooker's watch mode.

#include <kagami/core/error.hpp>

#include <cstdint>
#include <filesystem>
#include <utility>

namespace kagami::platform {

class FileWatcher {
public:
    /// Watches `root` and every directory below it, including ones created later. Fails when
    /// any directory below `root` cannot be watched.
    [[nodiscard]] static Result<FileWatcher> create(const std::filesystem::path& root);

    FileWatcher(FileWatcher&& other) noexcept;
    FileWatcher& operator=(FileWatcher&& other) noexcept;
    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;
    ~FileWatcher();

    /// Non-blocking: true when anything below the root changed since the previous call. While a
    /// directory created later cannot be watched, it keeps returning true (retrying each call),
    /// so the caller rescans instead of missing its changes.
    [[nodiscard]] bool poll();

private:
    FileWatcher(std::filesystem::path root, std::intptr_t handle) noexcept
        : root_(std::move(root)), handle_(handle) {}

    std::filesystem::path root_;
    std::intptr_t handle_ = -1; ///< inotify descriptor or change-notification HANDLE.
    bool incomplete_ = false;   ///< Some directory below the root is not watched.
};

} // namespace kagami::platform
