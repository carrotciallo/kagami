// SPDX-License-Identifier: Apache-2.0
#include "process_editor.hpp"

#include <kagami/platform/process.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
// After the header that defines the types it uses.
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

constexpr DWORD kTerminateWaitMs = 2000;

[[nodiscard]] std::wstring utf8ToWide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::string wideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

/// Quotes one argument according to Microsoft's CommandLineToArgvW rules.
void appendQuotedArg(std::wstring& commandLine, std::wstring_view arg) {
    if (!commandLine.empty()) {
        commandLine += L' ';
    }
    const bool needsQuotes =
        arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needsQuotes) {
        commandLine.append(arg);
        return;
    }
    commandLine += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            commandLine.append((backslashes * 2) + 1, L'\\');
            commandLine += L'"';
            backslashes = 0;
        } else {
            commandLine.append(backslashes, L'\\');
            backslashes = 0;
            commandLine += ch;
        }
    }
    commandLine.append(backslashes * 2, L'\\');
    commandLine += L'"';
}

[[nodiscard]] std::wstring buildCommandLine(const std::filesystem::path& program,
                                            const std::vector<std::string>& args) {
    std::wstring commandLine;
    appendQuotedArg(commandLine, program.wstring());
    for (const std::string& arg : args) {
        appendQuotedArg(commandLine, utf8ToWide(arg));
    }
    return commandLine;
}

[[nodiscard]] std::optional<std::string> readEnvUtf8(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return std::nullopt;
    }
    std::wstring value(static_cast<std::size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) {
        return std::nullopt;
    }
    value.resize(written);
    return wideToUtf8(value);
}

[[nodiscard]] Result<void> spawnDetached(const std::filesystem::path& program,
                                         const std::vector<std::string>& args) {
    std::wstring commandLine = buildCommandLine(program, args);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    const BOOL ok = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE,
                                   DETACHED_PROCESS, nullptr, nullptr, &startup, &info);
    if (ok == FALSE) {
        const DWORD err = GetLastError();
        return makeError(
            err == ERROR_FILE_NOT_FOUND ? ErrorCode::NotFound : ErrorCode::Platform,
            std::format("CreateProcessW({}) failed (error {})", program.string(), err));
    }
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    return {};
}

} // namespace

struct ChildProcess::Impl {
    HANDLE process = nullptr;
    HANDLE outputRead = nullptr;
    std::optional<int> exitCode;

    void closeOutput() noexcept {
        if (outputRead != nullptr) {
            CloseHandle(outputRead);
            outputRead = nullptr;
        }
    }

    void closeProcess() noexcept {
        if (process != nullptr) {
            CloseHandle(process);
            process = nullptr;
        }
    }

    [[nodiscard]] std::optional<int> pollExit() noexcept {
        if (exitCode.has_value()) {
            return exitCode;
        }
        if (process == nullptr) {
            return std::nullopt;
        }
        if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            return std::nullopt;
        }
        DWORD code = 0;
        if (GetExitCodeProcess(process, &code) != FALSE) {
            exitCode = static_cast<int>(code);
        } else {
            exitCode = -1;
        }
        closeProcess();
        return exitCode;
    }

    void terminate() noexcept {
        if (process != nullptr && !pollExit().has_value()) {
            TerminateProcess(process, 1);
            WaitForSingleObject(process, kTerminateWaitMs);
            DWORD code = 1;
            if (GetExitCodeProcess(process, &code) != FALSE) {
                exitCode = static_cast<int>(code);
            } else {
                exitCode = 1;
            }
            closeProcess();
        }
        closeOutput();
    }
};

ChildProcess::ChildProcess(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

ChildProcess::ChildProcess(ChildProcess&& other) noexcept = default;

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
        terminate();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

ChildProcess::ChildProcess() noexcept = default;
ChildProcess::~ChildProcess() {
    terminate();
}

Result<ChildProcess> ChildProcess::spawn(const ProcessOptions& options) {
    if (options.program.empty()) {
        return makeError(ErrorCode::InvalidArgument, "program path must not be empty");
    }
    if (!options.workingDirectory.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_directory(options.workingDirectory, ec) || ec) {
            return makeError(ErrorCode::NotFound,
                             std::format("working directory does not exist: {}",
                                         options.workingDirectory.string()));
        }
    }

    HANDLE pipeRead = nullptr;
    HANDLE pipeWrite = nullptr;
    HANDLE nulRead = INVALID_HANDLE_VALUE;
    if (options.captureOutput) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (CreatePipe(&pipeRead, &pipeWrite, &sa, 0) == FALSE) {
            return makeError(ErrorCode::Platform,
                             std::format("CreatePipe failed (error {})", GetLastError()));
        }
        if (SetHandleInformation(pipeRead, HANDLE_FLAG_INHERIT, 0) == FALSE) {
            const DWORD err = GetLastError();
            CloseHandle(pipeRead);
            CloseHandle(pipeWrite);
            return makeError(ErrorCode::Platform,
                             std::format("SetHandleInformation failed (error {})", err));
        }
        nulRead = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    std::wstring commandLine = buildCommandLine(options.program, options.args);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    if (options.captureOutput) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = nulRead != INVALID_HANDLE_VALUE ? nulRead : nullptr;
        startup.hStdOutput = pipeWrite;
        startup.hStdError = pipeWrite;
    }

    const wchar_t* workDir =
        options.workingDirectory.empty() ? nullptr : options.workingDirectory.c_str();
    const DWORD flags = options.captureOutput ? CREATE_NO_WINDOW : 0;
    PROCESS_INFORMATION info{};
    const BOOL ok = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr,
                                   options.captureOutput ? TRUE : FALSE, flags, nullptr, workDir,
                                   &startup, &info);
    const DWORD err = ok == FALSE ? GetLastError() : 0;

    if (pipeWrite != nullptr) {
        CloseHandle(pipeWrite);
    }
    if (nulRead != INVALID_HANDLE_VALUE) {
        CloseHandle(nulRead);
    }
    if (ok == FALSE) {
        if (pipeRead != nullptr) {
            CloseHandle(pipeRead);
        }
        return makeError(
            err == ERROR_FILE_NOT_FOUND ? ErrorCode::NotFound : ErrorCode::Platform,
            std::format("CreateProcessW({}) failed (error {})", options.program.string(), err));
    }

    CloseHandle(info.hThread);
    auto impl = std::make_unique<Impl>();
    impl->process = info.hProcess;
    impl->outputRead = pipeRead;
    return ChildProcess(std::move(impl));
}

std::string ChildProcess::readOutput() {
    if (!impl_ || impl_->outputRead == nullptr) {
        return {};
    }
    std::string out;
    std::array<char, 4096> buffer{};
    for (;;) {
        DWORD available = 0;
        if (PeekNamedPipe(impl_->outputRead, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
            impl_->closeOutput();
            break;
        }
        if (available == 0) {
            break;
        }
        const DWORD toRead = std::min(available, static_cast<DWORD>(buffer.size()));
        DWORD readBytes = 0;
        if (ReadFile(impl_->outputRead, buffer.data(), toRead, &readBytes, nullptr) == FALSE ||
            readBytes == 0) {
            impl_->closeOutput();
            break;
        }
        out.append(buffer.data(), static_cast<std::size_t>(readBytes));
    }
    return out;
}

std::optional<int> ChildProcess::pollExit() {
    return impl_ ? impl_->pollExit() : std::nullopt;
}

void ChildProcess::terminate() {
    if (impl_) {
        impl_->terminate();
    }
}

Result<void> openInExternalEditor(const std::filesystem::path& file, std::uint32_t line,
                                  std::uint32_t column) {
    if (file.empty()) {
        return makeError(ErrorCode::InvalidArgument, "file path must not be empty");
    }
    for (const wchar_t* variable : {L"KAGAMI_CODE_EDITOR", L"VISUAL", L"EDITOR"}) {
        const auto value = readEnvUtf8(variable);
        if (!value || value->empty()) {
            continue;
        }
        if (const auto invocation = detail::buildEditorInvocation(*value, file, line, column)) {
            return spawnDetached(invocation->program, invocation->args);
        }
    }
    return openPath(file);
}

Result<void> openPath(const std::filesystem::path& path) {
    if (path.empty()) {
        return makeError(ErrorCode::InvalidArgument, "path must not be empty");
    }
    const HINSTANCE result =
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): Win32 ShellExecuteW contract
    if (reinterpret_cast<std::intptr_t>(result) <= 32) {
        return makeError(ErrorCode::Platform,
                         std::format("ShellExecuteW({}) failed", path.string()));
    }
    return {};
}

} // namespace kagami::platform
