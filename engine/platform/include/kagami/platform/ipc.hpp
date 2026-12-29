// SPDX-License-Identifier: Apache-2.0
#pragma once

// Local newline-delimited IPC (AF_UNIX stream sockets on Linux, named pipes on Windows) used by
// the editor's local MCP server (RFC 0006 §3.7, #476). Uses only POSIX libc / Win32 kernel32.

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::platform {

struct IpcMessage {
    std::uint64_t clientId = 0;
    std::string payload;
};

struct IpcEvent {
    enum class Kind : std::uint8_t {
        Connected,
        Disconnected,
        Message,
    };
    Kind kind = Kind::Message;
    std::uint64_t clientId = 0;
    std::string payload;
};

class LocalServer {
public:
    LocalServer() noexcept;
    ~LocalServer();
    LocalServer(LocalServer&& other) noexcept;
    LocalServer& operator=(LocalServer&& other) noexcept;
    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

    /// Binds a local stream endpoint. On Linux this creates an owner-only (0600) AF_UNIX socket
    /// at `endpoint`, unlinking a stale socket safely. On Windows it creates a named pipe
    /// `\\.\pipe\<sanitized>`.
    [[nodiscard]] static Result<LocalServer> bind(const std::filesystem::path& endpoint,
                                                  std::size_t maxMessageBytes = std::size_t{64} *
                                                                                1024);

    /// Non-blocking: accepts pending clients, drains complete newline-delimited messages, and
    /// reports disconnections.
    [[nodiscard]] std::vector<IpcEvent> poll();
    /// Sends one newline-delimited message to `clientId`.
    [[nodiscard]] Result<void> send(std::uint64_t clientId, std::string_view line);
    void disconnect(std::uint64_t clientId);
    [[nodiscard]] const std::filesystem::path& endpoint() const noexcept;

private:
    struct Impl;
    explicit LocalServer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

class LocalClient {
public:
    LocalClient() noexcept;
    ~LocalClient();
    LocalClient(LocalClient&& other) noexcept;
    LocalClient& operator=(LocalClient&& other) noexcept;
    LocalClient(const LocalClient&) = delete;
    LocalClient& operator=(const LocalClient&) = delete;

    [[nodiscard]] static Result<LocalClient> connect(const std::filesystem::path& endpoint);

    /// Sends one newline-delimited message to the server.
    [[nodiscard]] Result<void> send(std::string_view line);
    /// Waits up to `timeoutMs` for one newline-delimited message. Returns `std::nullopt` on
    /// timeout, or an error when disconnected or on I/O failure.
    [[nodiscard]] Result<std::optional<std::string>> readLine(std::uint32_t timeoutMs = 1000);

private:
    struct Impl;
    explicit LocalClient(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::platform
