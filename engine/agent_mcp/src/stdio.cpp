// SPDX-License-Identifier: Apache-2.0
#include <kagami/agent_mcp/stdio.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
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

struct StdioTransport::Impl {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> lines;
    bool eof = false;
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
            const std::scoped_lock lock(mutex);
            lines.push_back(std::move(line));
        }
        cv.notify_one();
    }

    void appendChunk(std::string& pending, std::string_view chunk) {
        pending.append(chunk);
        std::size_t pos = 0;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            pushLine(line);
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

StdioTransport::StdioTransport() : impl_(std::make_unique<Impl>()) {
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
    const std::scoped_lock lock(impl_->mutex);
    return std::exchange(impl_->lines, {});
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
