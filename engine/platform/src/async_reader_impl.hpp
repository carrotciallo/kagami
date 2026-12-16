// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/async_reader.hpp>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <liburing.h>
#endif

namespace kagami::platform {

struct AsyncReader::Impl {
    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    struct NativeFile {
        NativeFile() = default;
        NativeFile(const NativeFile&) = delete;
        NativeFile& operator=(const NativeFile&) = delete;
        NativeFile(NativeFile&&) = delete;
        NativeFile& operator=(NativeFile&&) = delete;

#ifdef _WIN32
        HANDLE handle = INVALID_HANDLE_VALUE;
#else
        int handle = -1;
#endif
        ~NativeFile();
    };

    struct Read {
        Request id{};
        std::shared_ptr<NativeFile> file;
        std::uint64_t offset = 0;
        std::span<std::byte> destination;
    };

    static constexpr std::size_t kBatch = 64;

    Backend backend = Backend::Pread;
#ifdef _WIN32
    HANDLE port = nullptr;
#else
    io_uring ring{};
    bool ringReady = false;
#endif
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Read> pending;
    std::deque<Completion> finished;
    std::map<File, std::shared_ptr<NativeFile>> files;
    std::vector<std::thread> workers;
    std::uint64_t nextFile = 1;
    std::uint64_t nextRequest = 1;
    bool stopping = false;

    ~Impl();
    void drain();
    [[nodiscard]] Result<void> start();
#ifndef _WIN32
    [[nodiscard]] static Result<std::shared_ptr<NativeFile>>
    openFile(const std::filesystem::path& path);
    void runPread();
    void runUring();
    [[nodiscard]] std::size_t submitBatch(std::span<const Read> reads, int& submissionError);
    void reapBatch(std::span<Read> reads, std::size_t submitted);
#else
    [[nodiscard]] Result<std::shared_ptr<NativeFile>> openFile(const std::filesystem::path& path);
#endif
    [[nodiscard]] std::size_t take(std::span<Read> batch);
    void complete(Request request, Result<std::size_t> bytes);
    void run();
};

} // namespace kagami::platform
