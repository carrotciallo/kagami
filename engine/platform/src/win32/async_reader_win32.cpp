// SPDX-License-Identifier: Apache-2.0
#include "../async_reader_impl.hpp"

#include <kagami/core/assert.hpp>

#include <array>
#include <format>
#include <span>

namespace kagami::platform {
namespace {

Result<std::size_t> readResult(DWORD size, DWORD error) {
    if (error == ERROR_HANDLE_EOF) {
        return std::size_t{0};
    }
    if (error != ERROR_SUCCESS) {
        return makeError(ErrorCode::Io, std::format("overlapped read failed (Win32 {})", error));
    }
    return static_cast<std::size_t>(size);
}

} // namespace

AsyncReader::Impl::NativeFile::~NativeFile() {
    if (handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
    }
}

AsyncReader::Impl::~Impl() {
    drain();
    if (port != nullptr) {
        CloseHandle(port);
    }
}

Result<void> AsyncReader::Impl::start() {
    port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (port == nullptr) {
        return makeError(ErrorCode::Platform,
                         std::format("CreateIoCompletionPort failed (Win32 {})", GetLastError()));
    }
    backend = Backend::Iocp;
    workers.emplace_back([this] { run(); });
    return {};
}

Result<std::shared_ptr<AsyncReader::Impl::NativeFile>>
AsyncReader::Impl::openFile(const std::filesystem::path& path) {
    auto file = std::make_shared<NativeFile>();
    file->handle = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (file->handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        const auto code = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                              ? ErrorCode::NotFound
                              : ErrorCode::Io;
        return makeError(code, std::format("async open failed (Win32 {})", error));
    }
    if (GetFileType(file->handle) != FILE_TYPE_DISK) {
        return makeError(ErrorCode::InvalidArgument, "async reader requires a regular file");
    }
    if (CreateIoCompletionPort(file->handle, port, 0, 0) == nullptr) {
        return makeError(ErrorCode::Platform,
                         std::format("file IOCP association failed (Win32 {})", GetLastError()));
    }
    return file;
}

void AsyncReader::Impl::run() {
    struct Operation : OVERLAPPED {
        Read* request = nullptr;
    };
    std::array<Read, kBatch> batch;
    std::array<Operation, kBatch> operations{};
    while (const auto count = take(batch)) {
        std::size_t submitted = 0;
        auto reads = std::span(batch).first(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto& request = reads[i];
            auto& operation = operations[i];
            operation = {};
            operation.request = &request;
            operation.Offset = static_cast<DWORD>(request.offset);
            operation.OffsetHigh = static_cast<DWORD>(request.offset >> 32U);
            const BOOL ok =
                ReadFile(request.file->handle, request.destination.data(),
                         static_cast<DWORD>(request.destination.size()), nullptr, &operation);
            const DWORD error = ok != 0 ? ERROR_SUCCESS : GetLastError();
            if (error == ERROR_SUCCESS || error == ERROR_IO_PENDING) {
                ++submitted;
            } else {
                complete(request.id, readResult(0, error));
                request = {};
            }
        }
        for (std::size_t i = 0; i < submitted; ++i) {
            DWORD size = 0;
            ULONG_PTR key = 0;
            OVERLAPPED* overlapped = nullptr;
            const BOOL ok = GetQueuedCompletionStatus(port, &size, &key, &overlapped, INFINITE);
            const DWORD error = ok != 0 ? ERROR_SUCCESS : GetLastError();
            KAGAMI_ASSERT(overlapped != nullptr,
                          "owned IOCP failed without returning an operation");
            auto& request = *static_cast<Operation*>(overlapped)->request;
            complete(request.id, readResult(size, error));
            request = {};
        }
    }
}

} // namespace kagami::platform
