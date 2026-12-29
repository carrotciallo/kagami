// SPDX-License-Identifier: Apache-2.0
#pragma once

// Child process spawning with non-blocking output capture and external editor / OS path launch
// (RFC 0006 ED3, ED7). Uses only OS-native process APIs (POSIX libc / Win32 kernel32 & shell32).

#include <kagami/core/error.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kagami::platform {

struct ProcessOptions {
    std::filesystem::path program;
    std::vector<std::string> args;
    std::filesystem::path workingDirectory;
    bool captureOutput = true;
};

class ChildProcess {
public:
    ChildProcess() noexcept;
    ~ChildProcess();
    ChildProcess(ChildProcess&& other) noexcept;
    ChildProcess& operator=(ChildProcess&& other) noexcept;
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    [[nodiscard]] static Result<ChildProcess> spawn(const ProcessOptions& options);

    /// Non-blocking drain of merged stdout and stderr produced since the previous call.
    [[nodiscard]] std::string readOutput();
    /// Non-blocking check for exit; returns the exit code once the process has terminated.
    [[nodiscard]] std::optional<int> pollExit();
    /// Terminates a still-running child and reaps it cleanly. Safe to call repeatedly.
    void terminate();

    [[nodiscard]] bool valid() const noexcept { return impl_ != nullptr; }

private:
    struct Impl;
    explicit ChildProcess(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

/// Opens `file` in the user's preferred external code editor (`KAGAMI_CODE_EDITOR`, `VISUAL`,
/// `EDITOR`), formatting line/column jump arguments for common editors, or falls back to the OS
/// default handler.
[[nodiscard]] Result<void> openInExternalEditor(const std::filesystem::path& file,
                                                std::uint32_t line = 0, std::uint32_t column = 0);

/// Opens a file or directory with the OS default handler (`xdg-open` on Linux, `ShellExecuteW`
/// on Windows).
[[nodiscard]] Result<void> openPath(const std::filesystem::path& path);

} // namespace kagami::platform
