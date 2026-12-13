// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/platform/file_watcher.hpp>

#include <sys/inotify.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <span>
#include <system_error>
#include <utility>

namespace kagami::platform {
namespace {

constexpr std::uint32_t kEvents =
    IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
constexpr std::uint32_t kAppeared = IN_CREATE | IN_MOVED_TO;
constexpr std::uint32_t kIsDirectory = IN_ISDIR;

/// Adds a watch for every directory below `root` (re-adding one is harmless); false when a
/// directory could not be listed or watched.
[[nodiscard]] bool watchSubdirectories(int fd, const std::filesystem::path& root) {
    std::error_code error;
    bool complete = true;
    for (auto it = std::filesystem::recursive_directory_iterator(root, error);
         !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        std::error_code entryError;
        if (!it->is_directory(entryError)) {
            complete = complete && !entryError;
            continue;
        }
        if (inotify_add_watch(fd, it->path().c_str(), kEvents) < 0) {
            // Skip the directory, so an unreadable one does not end the walk over its siblings.
            complete = false;
            it.disable_recursion_pending();
        }
    }
    return complete && !error;
}

} // namespace

Result<FileWatcher> FileWatcher::create(const std::filesystem::path& root) {
    std::error_code rootError;
    if (!std::filesystem::is_directory(root, rootError) || rootError) {
        return makeError(ErrorCode::NotFound, std::format("cannot watch {}", root.string()));
    }
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        return makeError(ErrorCode::Platform,
                         std::format("inotify_init1: {}", std::system_category().message(errno)));
    }
    if (inotify_add_watch(fd, root.c_str(), kEvents) < 0) {
        const int error = errno;
        close(fd);
        return makeError(ErrorCode::NotFound, std::format("cannot watch {}: {}", root.string(),
                                                          std::system_category().message(error)));
    }
    if (!watchSubdirectories(fd, root)) {
        close(fd);
        return makeError(ErrorCode::Platform,
                         std::format("cannot watch every directory below {}", root.string()));
    }
    return FileWatcher(root, fd);
}

FileWatcher::FileWatcher(FileWatcher&& other) noexcept
    : root_(std::move(other.root_)), handle_(std::exchange(other.handle_, -1)),
      incomplete_(other.incomplete_) {}

FileWatcher& FileWatcher::operator=(FileWatcher&& other) noexcept {
    std::swap(root_, other.root_);
    std::swap(handle_, other.handle_);
    std::swap(incomplete_, other.incomplete_);
    return *this;
}

FileWatcher::~FileWatcher() {
    if (handle_ >= 0) {
        close(static_cast<int>(handle_));
    }
}

bool FileWatcher::poll() {
    KAGAMI_ASSERT(handle_ >= 0, "poll() on a moved-from FileWatcher");
    const int fd = static_cast<int>(handle_);
    alignas(inotify_event) std::array<char, 4096> buffer{};
    bool changed = false;
    bool newDirectory = false;
    bool overflow = false;
    for (;;) {
        const ssize_t length = read(fd, buffer.data(), buffer.size());
        if (length <= 0) {
            break;
        }
        changed = true;
        const std::span<const char> events(buffer.data(), static_cast<std::size_t>(length));
        for (std::size_t offset = 0; offset + sizeof(inotify_event) <= events.size();) {
            inotify_event event{};
            std::memcpy(&event, events.subspan(offset).data(), sizeof(event));
            overflow |= (event.mask & IN_Q_OVERFLOW) != 0;
            newDirectory |= (event.mask & kIsDirectory) != 0 && (event.mask & kAppeared) != 0;
            offset += sizeof(inotify_event) + event.len;
        }
    }
    // A directory watched only now may have changed while it was not: report it once more.
    const bool wasIncomplete = incomplete_;
    if (newDirectory || overflow || incomplete_) {
        incomplete_ = !watchSubdirectories(fd, root_);
    }
    return changed || wasIncomplete || incomplete_;
}

} // namespace kagami::platform
