// SPDX-License-Identifier: Apache-2.0
#include "../async_reader_impl.hpp"

#include <kagami/core/assert.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <span>
#include <string_view>

namespace kagami::platform {
namespace {

Result<std::size_t> readResult(std::int64_t value) {
    if (value < 0) {
        return makeError(ErrorCode::Io, std::format("async read failed (errno {})", -value));
    }
    return static_cast<std::size_t>(value);
}

} // namespace

AsyncReader::Impl::NativeFile::~NativeFile() {
    if (handle >= 0) {
        ::close(handle);
    }
}

AsyncReader::Impl::~Impl() {
    drain();
    if (ringReady) {
        io_uring_queue_exit(&ring);
    }
}

Result<void> AsyncReader::Impl::start() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): selection occurs before the I/O workers start.
    const char* selected = std::getenv("KAGAMI_IO");
    const std::string_view mode = selected != nullptr ? selected : "";
    if (mode != "pread") {
        const int result = io_uring_queue_init(kBatch, &ring, 0);
        if (result == 0) {
            ringReady = true;
            backend = Backend::IoUring;
        } else if (mode == "io_uring") {
            return makeError(ErrorCode::Platform,
                             std::format("io_uring_queue_init failed (errno {})", -result));
        }
    }
    workers.emplace_back([this] { run(); });
    if (!ringReady) {
        workers.emplace_back([this] { run(); });
    }
    return {};
}

Result<std::shared_ptr<AsyncReader::Impl::NativeFile>>
AsyncReader::Impl::openFile(const std::filesystem::path& path) {
    auto file = std::make_shared<NativeFile>();
    // O_NONBLOCK keeps a path to a FIFO from blocking open before fstat rejects it.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open without O_CREAT needs no mode.
    file->handle = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (file->handle < 0) {
        const int error = errno;
        return makeError(error == ENOENT || error == ENOTDIR ? ErrorCode::NotFound : ErrorCode::Io,
                         std::format("async open failed (errno {})", error));
    }
    struct stat info{};
    if (fstat(file->handle, &info) != 0) {
        return makeError(ErrorCode::Io, std::format("fstat failed (errno {})", errno));
    }
    if (!S_ISREG(info.st_mode)) {
        return makeError(ErrorCode::InvalidArgument, "async reader requires a regular file");
    }
    return file;
}

void AsyncReader::Impl::run() {
    if (ringReady) {
        runUring();
    } else {
        runPread();
    }
}

void AsyncReader::Impl::runPread() {
    std::array<Read, 1> batch;
    while (take(batch) != 0) {
        const Read& read = batch.front();
        const auto readOnce = [&] {
            return pread(read.file->handle, read.destination.data(), read.destination.size(),
                         static_cast<off_t>(read.offset));
        };
        auto size = readOnce();
        while (size < 0 && errno == EINTR) {
            size = readOnce();
        }
        complete(read.id, readResult(size < 0 ? -errno : size));
        batch.front() = {};
    }
}

std::size_t AsyncReader::Impl::submitBatch(std::span<const Read> reads, int& submissionError) {
    for (std::size_t i = 0; i < reads.size(); ++i) {
        const Read& request = reads[i];
        auto* sqe = io_uring_get_sqe(&ring);
        KAGAMI_ASSERT(sqe != nullptr, "io_uring batch exceeds ring capacity");
        io_uring_prep_read(sqe, request.file->handle, request.destination.data(),
                           static_cast<unsigned>(request.destination.size()), request.offset);
        io_uring_sqe_set_data64(sqe, i);
    }

    std::size_t submitted = 0;
    while (submitted < reads.size()) {
        const int result = io_uring_submit(&ring);
        if (result == -EINTR) {
            continue;
        }
        if (result <= 0) {
            submissionError = result == 0 ? -EIO : result;
            break;
        }
        submitted += static_cast<std::size_t>(result);
    }
    return submitted;
}

void AsyncReader::Impl::reapBatch(std::span<Read> reads, std::size_t submitted) {
    for (std::size_t i = 0; i < submitted; ++i) {
        io_uring_cqe* cqe = nullptr;
        int result = io_uring_wait_cqe(&ring, &cqe);
        while (result == -EINTR || result == -EAGAIN) {
            result = io_uring_wait_cqe(&ring, &cqe);
        }
        KAGAMI_ASSERT(result == 0 && cqe != nullptr, "owned io_uring completion queue failed");
        auto& read = reads[io_uring_cqe_get_data64(cqe)];
        complete(read.id, readResult(cqe->res));
        io_uring_cqe_seen(&ring, cqe);
        read = {};
    }
}

void AsyncReader::Impl::runUring() {
    std::array<Read, kBatch> batch;
    int submissionError = 0;
    while (const auto count = take(batch)) {
        const auto reads = std::span(batch).first(count);
        const auto submitted = submissionError == 0 ? submitBatch(reads, submissionError) : 0;
        reapBatch(reads, submitted);
        // SQPOLL is disabled. After a failed submit this thread leaves any unsent SQEs alone
        // and returns the failure for those requests and any new reads.
        for (Read& request : reads.subspan(submitted)) {
            complete(request.id, readResult(submissionError));
            request = {};
        }
    }
}

} // namespace kagami::platform
