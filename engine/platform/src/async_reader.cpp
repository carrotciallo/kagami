// SPDX-License-Identifier: Apache-2.0
#include "async_reader_impl.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <system_error>
#include <utility>

namespace kagami::platform {

AsyncReader::AsyncReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AsyncReader::AsyncReader(AsyncReader&&) noexcept = default;
AsyncReader& AsyncReader::operator=(AsyncReader&&) noexcept = default;
AsyncReader::~AsyncReader() = default;

Result<AsyncReader> AsyncReader::create() {
    auto impl = std::make_unique<Impl>();
    try {
        if (auto started = impl->start(); !started) {
            return std::unexpected(started.error());
        }
    } catch (const std::system_error& error) {
        return makeError(ErrorCode::Platform, error.what());
    }
    return AsyncReader(std::move(impl));
}

AsyncReader::Backend AsyncReader::backend() const noexcept {
    return impl_->backend;
}

Result<AsyncReader::File> AsyncReader::open(const std::filesystem::path& path) {
#ifdef _WIN32
    auto native = impl_->openFile(path);
#else
    auto native = Impl::openFile(path);
#endif
    if (!native) {
        return std::unexpected(native.error());
    }
    const auto file = static_cast<File>(impl_->nextFile++);
    impl_->files.emplace(file, std::move(*native));
    return file;
}

Result<void> AsyncReader::close(File file) {
    if (impl_->files.erase(file) != 1) {
        return makeError(ErrorCode::InvalidArgument, "async reader: file is closed or unknown");
    }
    return {};
}

Result<AsyncReader::Request> AsyncReader::read(File file, std::uint64_t offset,
                                               std::span<std::byte> destination) {
    const auto handle = impl_->files.find(file);
    if (handle == impl_->files.end()) {
        return makeError(ErrorCode::InvalidArgument, "async reader: file is closed or unknown");
    }
    // Linux caps a single read at MAX_RW_COUNT. This common limit also fits in a DWORD.
    constexpr std::size_t kMaxRead = 0x7fff0000U;
    constexpr std::uint64_t kMaxOffset = std::numeric_limits<std::int64_t>::max();
    if (destination.size() > kMaxRead || offset > kMaxOffset - destination.size()) {
        return makeError(ErrorCode::InvalidArgument, "async reader: byte range is too large");
    }
    const auto request = static_cast<Request>(impl_->nextRequest++);
    if (destination.empty()) {
        impl_->complete(request, std::size_t{0});
        return request;
    }
    {
        const std::scoped_lock lock(impl_->mutex);
        impl_->pending.push_back({request, handle->second, offset, destination});
    }
    impl_->ready.notify_one();
    return request;
}

void AsyncReader::poll(std::vector<Completion>& completions) {
    std::deque<Completion> available;
    {
        const std::scoped_lock lock(impl_->mutex);
        available.swap(impl_->finished);
    }
    std::ranges::move(available, std::back_inserter(completions));
}

void AsyncReader::Impl::drain() {
    {
        const std::scoped_lock lock(mutex);
        stopping = true;
    }
    ready.notify_all();
    for (auto& worker : workers) {
        worker.join();
    }
}

std::size_t AsyncReader::Impl::take(std::span<Read> batch) {
    std::unique_lock lock(mutex);
    ready.wait(lock, [this] { return stopping || !pending.empty(); });
    const auto count = std::min(batch.size(), pending.size());
    for (Read& read : batch.first(count)) {
        read = std::move(pending.front());
        pending.pop_front();
    }
    return count;
}

void AsyncReader::Impl::complete(Request request, Result<std::size_t> bytes) {
    const std::scoped_lock lock(mutex);
    finished.push_back({.request = request, .bytes = std::move(bytes)});
}

} // namespace kagami::platform
