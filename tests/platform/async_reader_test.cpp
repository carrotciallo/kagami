// SPDX-License-Identifier: Apache-2.0
#include "scratch_dir.hpp"

#include <kagami/platform/async_reader.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using namespace kagami;
using platform::AsyncReader;

std::vector<AsyncReader::Completion> waitFor(AsyncReader& reader, std::size_t count) {
    using namespace std::chrono_literals;
    std::vector<AsyncReader::Completion> completed;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        reader.poll(completed);
        if (completed.size() >= count) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(completed.size() == count);
    return completed;
}

} // namespace

TEST_CASE("async file reader reports its actual backend") {
    auto reader = AsyncReader::create();
    if (!reader) {
        INFO(reader.error().message);
    }
    REQUIRE(reader.has_value());
#ifdef _WIN32
    CHECK(reader->backend() == AsyncReader::Backend::Iocp);
#else
    // NOLINTNEXTLINE(concurrency-mt-unsafe): tests never mutate the environment.
    const char* requested = std::getenv("KAGAMI_IO");
    const std::string_view mode = requested == nullptr ? "" : requested;
    if (mode == "io_uring") {
        CHECK(reader->backend() == AsyncReader::Backend::IoUring);
    } else if (mode == "pread") {
        CHECK(reader->backend() == AsyncReader::Backend::Pread);
    }
#endif
}

TEST_CASE("async file reads handle EOF, empty spans and invalid arguments") {
    const test::ScratchDir root("async-read");
    auto reader = AsyncReader::create();
    REQUIRE(reader.has_value());
    auto missing = reader->open(root.path() / "missing");
    REQUIRE_FALSE(missing.has_value());
    CHECK((missing.error().code == ErrorCode::NotFound));

    const auto path = root.path() / "data";
    const std::array data{std::byte{13}, std::byte{21}, std::byte{34}};
    REQUIRE(platform::writeFileAtomic(path, data).has_value());
    auto file = reader->open(path);
    REQUIRE(file.has_value());
    std::array<std::byte, 8> endBuffer{};
    std::array<std::byte, 8> pastBuffer{};
    std::array<std::byte, 8> partialBuffer{};
    auto end = reader->read(*file, data.size(), endBuffer);
    auto past = reader->read(*file, data.size() + 10, pastBuffer);
    auto partial = reader->read(*file, 1, partialBuffer);
    auto empty = reader->read(*file, 0, {});
    REQUIRE(end.has_value());
    REQUIRE(past.has_value());
    REQUIRE(partial.has_value());
    REQUIRE(empty.has_value());
    CHECK_FALSE(reader->read(*file, UINT64_MAX, {}).has_value());
    REQUIRE(reader->close(*file).has_value());
    CHECK_FALSE(reader->close(*file).has_value());
    CHECK_FALSE(reader->read(*file, 0, {}).has_value());

    for (const auto& result : waitFor(*reader, 4)) {
        REQUIRE(result.bytes.has_value());
        if (result.request == *partial) {
            CHECK(*result.bytes == 2);
            CHECK(partialBuffer[0] == data[1]);
            CHECK(partialBuffer[1] == data[2]);
            CHECK(partialBuffer[2] == std::byte{});
        } else {
            CHECK(*result.bytes == 0);
            CHECK((result.request == *end || result.request == *past || result.request == *empty));
        }
    }
}

TEST_CASE("async reader interleaves 1000 reads and drains closed files") {
    constexpr std::size_t kFiles = 5;
    constexpr std::size_t kRequests = 1000;
    constexpr std::size_t kWidth = 127;
    std::vector<std::array<std::byte, kWidth>> outputs(kRequests);
    const test::ScratchDir root("async-read-batch");
    auto reader = AsyncReader::create();
    REQUIRE(reader.has_value());

    std::array<std::array<std::byte, 65536>, kFiles> files{};
    std::array<AsyncReader::File, kFiles> handles{};
    for (std::size_t file = 0; file < files.size(); ++file) {
        const auto path = root.path() / std::format("input-{}", file);
        for (std::size_t i = 0; i < files[file].size(); ++i) {
            files[file][i] = static_cast<std::byte>(((i * 31) + (i >> 8U) + (file * 53)) % 256);
        }
        REQUIRE(platform::writeFileAtomic(path, files[file]).has_value());
        auto handle = reader->open(path);
        REQUIRE(handle.has_value());
        handles[file] = *handle;
    }

    const auto offset = [&](std::size_t index) {
        return (index * 1019) % (files.front().size() - kWidth);
    };
    std::unordered_map<AsyncReader::Request, std::size_t> outstanding;
    for (std::size_t index = 0; index < kRequests; ++index) {
        auto request = reader->read(handles[index % kFiles], offset(index), outputs[index]);
        REQUIRE(request.has_value());
        REQUIRE(outstanding.emplace(*request, index).second);
    }
    for (const auto file : handles) {
        REQUIRE(reader->close(file).has_value());
    }
    for (const auto& completion : waitFor(*reader, kRequests)) {
        const auto request = outstanding.extract(completion.request);
        REQUIRE_FALSE(request.empty());
        REQUIRE(completion.bytes.has_value());
        CHECK(*completion.bytes == kWidth);
        const std::size_t index = request.mapped();
        CHECK(std::ranges::equal(outputs[index],
                                 std::span(files[index % kFiles]).subspan(offset(index), kWidth)));
    }
    CHECK(outstanding.empty());
}

TEST_CASE("async reader destruction waits for accepted requests") {
    std::array<std::byte, 16> result{};
    const test::ScratchDir root("async-read-drain");
    std::array<std::byte, 16> input{};
    input.fill(std::byte{42});
    const auto path = root.path() / "data";
    REQUIRE(platform::writeFileAtomic(path, input).has_value());
    {
        auto reader = AsyncReader::create();
        REQUIRE(reader.has_value());
        auto file = reader->open(path);
        REQUIRE(file.has_value());
        REQUIRE(reader->read(*file, 0, result).has_value());
    }
    CHECK(result == input);
}
