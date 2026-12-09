// SPDX-License-Identifier: Apache-2.0
#include <kagami/agent_mcp/stdio.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace kagami::agent_mcp {

namespace {

/// Lines the reader queues before it stops reading until poll() drains them (backpressure).
constexpr std::size_t kMaxQueuedLines = 256;

} // namespace

struct StdioTransport::Impl {
    std::mutex mutex;
    std::condition_variable cv;    ///< A line was queued or stdin closed.
    std::condition_variable space; ///< poll() drained the queue, or the transport is closing.
    std::vector<std::string> lines;
    bool eof = false;
    bool closing = false;
    std::size_t maxLineBytes = 0;
    bool discarding = false; ///< The current line already exceeds maxLineBytes.
    std::thread reader;
#ifdef _WIN32
    std::atomic<bool> stopping{false};
    std::atomic<bool> finished{false};
    std::atomic<HANDLE> readerHandle{nullptr};
#else
    int wakeFd = -1;
#endif

    void pushLine(std::string& line) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            return;
        }
        {
            std::unique_lock lock(mutex);
            space.wait(lock, [this] { return lines.size() < kMaxQueuedLines || closing; });
            if (closing) {
                return;
            }
            lines.push_back(std::move(line));
        }
        cv.notify_one();
    }

    /// Splits `chunk` into lines. A line keeps at most maxLineBytes + 1 bytes, so the session
    /// still sees (and refuses) an oversize message while the rest is dropped unbuffered.
    void appendChunk(std::string& pending, std::string_view chunk) {
        for (;;) {
            const std::size_t newline = chunk.find('\n');
            const std::string_view part = chunk.substr(0, newline);
            if (!discarding) {
                const std::size_t room = maxLineBytes + 1 - pending.size();
                pending.append(part.substr(0, room));
                discarding = part.size() > room;
            }
            if (newline == std::string_view::npos) {
                return;
            }
            pushLine(pending);
            pending.clear();
            discarding = false;
            chunk.remove_prefix(newline + 1);
        }
    }

    void markEof(std::string& pending) {
        if (!pending.empty()) {
            pushLine(pending);
            pending.clear();
        }
        {
            const std::scoped_lock lock(mutex);
            eof = true;
        }
        cv.notify_all();
    }

#ifndef _WIN32
    [[nodiscard]] bool readChunk(std::string& pending, std::array<char, 4096>& buffer) {
        const ssize_t n = ::read(STDIN_FILENO, buffer.data(), buffer.size());
        if (n < 0) {
            return errno == EINTR;
        }
        if (n == 0) {
            return false;
        }
        appendChunk(pending, std::string_view(buffer.data(), static_cast<std::size_t>(n)));
        return true;
    }

    void runPosix() {
        constexpr auto kReadable = static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                                   static_cast<unsigned>(POLLERR);
        std::string pending;
        std::array<char, 4096> buffer{};
        for (;;) {
            std::array<pollfd, 2> fds{{
                {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0},
                {.fd = wakeFd, .events = POLLIN, .revents = 0},
            }};
            const nfds_t count = wakeFd >= 0 ? 2 : 1;
            const int ready = ::poll(fds.data(), count, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (count == 2 &&
                (static_cast<unsigned>(fds[1].revents) & static_cast<unsigned>(POLLIN)) != 0U) {
                break;
            }
            if ((static_cast<unsigned>(fds[0].revents) & kReadable) != 0U &&
                !readChunk(pending, buffer)) {
                break;
            }
        }
        markEof(pending);
    }
#endif
};

StdioTransport::StdioTransport(std::size_t maxLineBytes) : impl_(std::make_unique<Impl>()) {
    impl_->maxLineBytes = maxLineBytes;
#ifdef _WIN32
    impl_->reader = std::thread([impl = impl_.get()] {
        const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        std::string pending;
        HANDLE readerHandle = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                            &readerHandle, 0, FALSE, DUPLICATE_SAME_ACCESS) == 0) {
            impl->markEof(pending);
            impl->finished.store(true, std::memory_order_release);
            return;
        }
        impl->readerHandle.store(readerHandle, std::memory_order_release);
        std::array<char, 4096> buffer{};
        while (!impl->stopping.load(std::memory_order_acquire) && input != nullptr &&
               input != INVALID_HANDLE_VALUE) {
            DWORD bytesRead = 0;
            const BOOL ok = ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()),
                                     &bytesRead, nullptr);
            if (ok == 0 || bytesRead == 0) {
                break;
            }
            impl->appendChunk(pending, std::string_view(buffer.data(), bytesRead));
        }
        impl->markEof(pending);
        impl->finished.store(true, std::memory_order_release);
    });
#else
    impl_->wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    impl_->reader = std::thread([impl = impl_.get()] { impl->runPosix(); });
#endif
}

StdioTransport::~StdioTransport() {
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->closing = true;
    }
    impl_->space.notify_all();
#ifdef _WIN32
    impl_->stopping.store(true, std::memory_order_release);
    if (impl_->reader.joinable()) {
        while (!impl_->finished.load(std::memory_order_acquire)) {
            if (const HANDLE handle = impl_->readerHandle.load(std::memory_order_acquire)) {
                CancelSynchronousIo(handle);
            }
            Sleep(1);
        }
        impl_->reader.join();
        if (const HANDLE handle = impl_->readerHandle.load(std::memory_order_acquire)) {
            CloseHandle(handle);
        }
    }
#else
    if (impl_->wakeFd >= 0) {
        const std::uint64_t one = 1;
        [[maybe_unused]] const ssize_t written = ::write(impl_->wakeFd, &one, sizeof(one));
    }
    if (impl_->reader.joinable()) {
        impl_->reader.join();
    }
    if (impl_->wakeFd >= 0) {
        ::close(impl_->wakeFd);
    }
#endif
}

std::vector<std::string> StdioTransport::poll() {
    std::vector<std::string> lines;
    {
        const std::scoped_lock lock(impl_->mutex);
        lines = std::exchange(impl_->lines, {});
    }
    impl_->space.notify_one();
    return lines;
}

void StdioTransport::wait() {
    std::unique_lock lock(impl_->mutex);
    impl_->cv.wait(lock, [this] { return !impl_->lines.empty() || impl_->eof; });
}

bool StdioTransport::closed() {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->eof && impl_->lines.empty();
}

void StdioTransport::send(std::string_view line) {
    std::cout << line << '\n' << std::flush;
}

} // namespace kagami::agent_mcp
