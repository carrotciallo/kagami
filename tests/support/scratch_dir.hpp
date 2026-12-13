// SPDX-License-Identifier: Apache-2.0
#pragma once

// A scratch directory owned by one fixture: <parent>/kagami-<name>-<16 hex digits>, created
// atomically (an existing directory is never reused), removed with everything below it when
// the fixture ends. Concurrent test processes, even in other worktrees, never share one.

#include <cstdint>
#include <filesystem>
#include <format>
#include <random>
#include <string_view>
#include <system_error>

namespace kagami::test {

class ScratchDir {
public:
    explicit ScratchDir(std::string_view name, const std::filesystem::path& parent =
                                                   std::filesystem::temp_directory_path()) {
        std::filesystem::create_directories(parent); // "/tmp" is drive-relative on Windows.
        std::random_device entropy;
        for (;;) {
            const std::uint64_t tag = (std::uint64_t{entropy()} << 32U) | entropy();
            path_ = parent / std::format("kagami-{}-{:016x}", name, tag);
            if (std::filesystem::create_directory(path_)) { // False when it already exists.
                return;
            }
        }
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
    ScratchDir(ScratchDir&&) = delete;
    ScratchDir& operator=(ScratchDir&&) = delete;
    ~ScratchDir() {
        std::error_code error; // Best effort: a leftover lies under the temporary directory.
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace kagami::test
