// SPDX-License-Identifier: Apache-2.0
#include "process_editor.hpp"

#include <kagami/platform/process.hpp>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

constexpr int kTerminateGraceMs = 200;

[[nodiscard]] int decodeWaitStatus(int status) noexcept {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

[[nodiscard]] bool setNonBlocking(int fd) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl
    return ::fcntl(fd, F_SETFL,
                   static_cast<int>(static_cast<unsigned>(flags) |
                                    static_cast<unsigned>(O_NONBLOCK))) == 0;
}

/// Spawns a detached process via double-fork so it never leaves a zombie behind, while still
/// reporting synchronous exec failures through a close-on-exec error pipe.
[[nodiscard]] Result<void> spawnDetached(const std::filesystem::path& program,
                                         const std::vector<std::string>& args) {
    if (program.empty()) {
        return makeError(ErrorCode::InvalidArgument, "program path must not be empty");
    }
    std::vector<std::string> owned;
    owned.reserve(args.size() + 1);
    owned.push_back(program.string());
    for (const std::string& arg : args) {
        owned.push_back(arg);
    }
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& item : owned) {
        argv.push_back(item.data());
    }
    argv.push_back(nullptr);

    std::array<int, 2> errPipe{-1, -1};
    if (::pipe2(errPipe.data(), O_CLOEXEC) != 0) {
        return makeError(ErrorCode::Platform,
                         std::format("pipe2 failed: {}", std::system_category().message(errno)));
    }

    const pid_t first = ::fork();
    if (first < 0) {
        const int err = errno;
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        return makeError(ErrorCode::Platform,
                         std::format("fork failed: {}", std::system_category().message(err)));
    }
    if (first == 0) {
        ::close(errPipe[0]);
        (void)::setsid();
        const pid_t second = ::fork();
        if (second < 0) {
            const int err = errno;
            [[maybe_unused]] const ssize_t ignored = ::write(errPipe[1], &err, sizeof(err));
            ::_exit(127);
        }
        if (second > 0) {
            ::_exit(0);
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open
        const int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            (void)::dup2(devNull, STDIN_FILENO);
            (void)::dup2(devNull, STDOUT_FILENO);
            (void)::dup2(devNull, STDERR_FILENO);
            if (devNull > STDERR_FILENO) {
                ::close(devNull);
            }
        }
        ::execvp(owned.front().c_str(), argv.data());
        const int err = errno;
        [[maybe_unused]] const ssize_t ignored = ::write(errPipe[1], &err, sizeof(err));
        ::_exit(127);
    }

    ::close(errPipe[1]);
    int status = 0;
    while (::waitpid(first, &status, 0) < 0 && errno == EINTR) {
    }

    int childErr = 0;
    ssize_t n = -1;
    for (;;) {
        n = ::read(errPipe[0], &childErr, sizeof(childErr));
        if (n >= 0 || errno != EINTR) {
            break;
        }
    }
    ::close(errPipe[0]);

    if (n > 0 && static_cast<std::size_t>(n) == sizeof(childErr)) {
        return makeError(childErr == ENOENT ? ErrorCode::NotFound : ErrorCode::Platform,
                         std::format("failed to launch {}: {}", program.string(),
                                     std::system_category().message(childErr)));
    }
    return {};
}

} // namespace

struct ChildProcess::Impl {
    pid_t pid = -1;
    int outputFd = -1;
    std::optional<int> exitCode;

    void closeOutput() noexcept {
        if (outputFd >= 0) {
            ::close(outputFd);
            outputFd = -1;
        }
    }

    [[nodiscard]] std::optional<int> pollExit() noexcept {
        if (exitCode.has_value()) {
            return exitCode;
        }
        if (pid <= 0) {
            return std::nullopt;
        }
        for (;;) {
            int status = 0;
            const pid_t waited = ::waitpid(pid, &status, WNOHANG);
            if (waited == 0) {
                return std::nullopt;
            }
            if (waited == pid) {
                pid = -1;
                exitCode = decodeWaitStatus(status);
                return exitCode;
            }
            if (errno == EINTR) {
                continue;
            }
            pid = -1;
            exitCode = -1;
            return exitCode;
        }
    }

    void terminate() noexcept {
        if (pid > 0 && !pollExit().has_value()) {
            (void)::kill(pid, SIGTERM);
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(kTerminateGraceMs);
            while (pid > 0 && !pollExit().has_value()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    (void)::kill(pid, SIGKILL);
                    int status = 0;
                    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    }
                    pid = -1;
                    exitCode = decodeWaitStatus(status);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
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

namespace {

[[nodiscard]] Result<std::array<int, 2>> openOutputPipe(bool capture) {
    std::array<int, 2> outputPipe{-1, -1};
    if (!capture) {
        return outputPipe;
    }
    if (::pipe2(outputPipe.data(), O_CLOEXEC) != 0) {
        return makeError(ErrorCode::Platform,
                         std::format("pipe2 failed: {}", std::system_category().message(errno)));
    }
    if (!setNonBlocking(outputPipe[0])) {
        const int err = errno;
        ::close(outputPipe[0]);
        ::close(outputPipe[1]);
        return makeError(ErrorCode::Platform, std::format("fcntl(O_NONBLOCK) failed: {}",
                                                          std::system_category().message(err)));
    }
    return outputPipe;
}

void closePipeEnds(std::array<int, 2> pipeEnds) noexcept {
    if (pipeEnds[0] >= 0) {
        ::close(pipeEnds[0]);
    }
    if (pipeEnds[1] >= 0) {
        ::close(pipeEnds[1]);
    }
}

[[nodiscard]] Result<void> configureSpawnActions(posix_spawn_file_actions_t& actions,
                                                 const ProcessOptions& options,
                                                 std::array<int, 2> outputPipe) {
    (void)::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!options.workingDirectory.empty()) {
        const int rc =
            ::posix_spawn_file_actions_addchdir_np(&actions, options.workingDirectory.c_str());
        if (rc != 0) {
            return makeError(ErrorCode::Platform,
                             std::format("posix_spawn_file_actions_addchdir_np failed: {}",
                                         std::system_category().message(rc)));
        }
    }
    if (options.captureOutput) {
        (void)::posix_spawn_file_actions_adddup2(&actions, outputPipe[1], STDOUT_FILENO);
        (void)::posix_spawn_file_actions_adddup2(&actions, outputPipe[1], STDERR_FILENO);
        (void)::posix_spawn_file_actions_addclose(&actions, outputPipe[0]);
        (void)::posix_spawn_file_actions_addclose(&actions, outputPipe[1]);
    }
    return {};
}

} // namespace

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

    const auto outputPipe = openOutputPipe(options.captureOutput);
    if (!outputPipe) {
        return std::unexpected(outputPipe.error());
    }

    posix_spawn_file_actions_t actions{};
    if (const int rc = ::posix_spawn_file_actions_init(&actions); rc != 0) {
        closePipeEnds(*outputPipe);
        return makeError(ErrorCode::Platform,
                         std::format("posix_spawn_file_actions_init failed: {}",
                                     std::system_category().message(rc)));
    }
    const auto cleanupActions = [&] noexcept { ::posix_spawn_file_actions_destroy(&actions); };

    if (auto configured = configureSpawnActions(actions, options, *outputPipe); !configured) {
        cleanupActions();
        closePipeEnds(*outputPipe);
        return std::unexpected(configured.error());
    }

    std::vector<std::string> owned;
    owned.reserve(options.args.size() + 1);
    owned.push_back(options.program.string());
    for (const std::string& arg : options.args) {
        owned.push_back(arg);
    }
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& item : owned) {
        argv.push_back(item.data());
    }
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc =
        ::posix_spawnp(&pid, options.program.c_str(), &actions, nullptr, argv.data(), environ);
    cleanupActions();
    if (options.captureOutput) {
        ::close((*outputPipe)[1]);
    }
    if (rc != 0) {
        if (options.captureOutput) {
            ::close((*outputPipe)[0]);
        }
        return makeError(rc == ENOENT ? ErrorCode::NotFound : ErrorCode::Platform,
                         std::format("posix_spawnp({}) failed: {}", options.program.string(),
                                     std::system_category().message(rc)));
    }

    auto impl = std::make_unique<Impl>();
    impl->pid = pid;
    impl->outputFd = (*outputPipe)[0];
    return ChildProcess(std::move(impl));
}

std::string ChildProcess::readOutput() {
    if (!impl_ || impl_->outputFd < 0) {
        return {};
    }
    std::string out;
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t n = ::read(impl_->outputFd, buffer.data(), buffer.size());
        if (n > 0) {
            out.append(buffer.data(), static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            impl_->closeOutput();
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            impl_->closeOutput();
        }
        break;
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
    for (const char* variable : {"KAGAMI_CODE_EDITOR", "VISUAL", "EDITOR"}) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing in the engine changes the environment
        const char* value = std::getenv(variable);
        if (value == nullptr || *value == '\0') {
            continue;
        }
        if (const auto invocation = detail::buildEditorInvocation(value, file, line, column)) {
            return spawnDetached(invocation->program, invocation->args);
        }
    }
    return openPath(file);
}

Result<void> openPath(const std::filesystem::path& path) {
    if (path.empty()) {
        return makeError(ErrorCode::InvalidArgument, "path must not be empty");
    }
    return spawnDetached("xdg-open", {path.string()});
}

} // namespace kagami::platform
