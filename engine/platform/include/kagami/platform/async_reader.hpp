// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace kagami::platform {

/// Polled, position-independent reads of regular files. Use the control methods from one thread.
/// The I/O workers never call into the application or wait on the engine job system.
class AsyncReader {
public:
    /// Handles and request IDs belong to the reader that issued them.
    enum class File : std::uint64_t {};
    enum class Request : std::uint64_t {};
    enum class Backend : std::uint8_t { Pread, IoUring, Iocp };

    struct Completion {
        Request request;
        Result<std::size_t> bytes;
    };

    [[nodiscard]] static Result<AsyncReader> create();
    AsyncReader(const AsyncReader&) = delete;
    AsyncReader& operator=(const AsyncReader&) = delete;
    AsyncReader(AsyncReader&&) noexcept;
    AsyncReader& operator=(AsyncReader&&) noexcept;
    /// Drains all accepted reads before returning. Any unpolled completions are discarded.
    ~AsyncReader();

    [[nodiscard]] Backend backend() const noexcept;
    [[nodiscard]] Result<File> open(const std::filesystem::path& path);
    /// Accepted requests keep the native file alive and still report normal results after close.
    /// A closed handle rejects submissions immediately.
    [[nodiscard]] Result<void> close(File file);

    /// Read at most destination.size() bytes. Short reads succeed and report their count.
    /// EOF (including offsets beyond EOF) and empty spans complete successfully with zero bytes.
    /// Invalid handles or ranges fail synchronously and produce no completion.
    /// Keep the span's storage alive and untouched until its completion is polled or the
    /// reader is destroyed. A failed I/O may have modified the destination.
    [[nodiscard]] Result<Request> read(File file, std::uint64_t offset,
                                       std::span<std::byte> destination);

    /// Append available completions in completion order without waiting for outstanding I/O.
    void poll(std::vector<Completion>& completions);

private:
    struct Impl;
    explicit AsyncReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::platform
