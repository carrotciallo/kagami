// SPDX-License-Identifier: Apache-2.0
#pragma once

// Local IPC MCP server for a running editor (RFC 0006 §3.7, #476). Accepts local clients, gates
// access on explicit per-client approval and policy, and defers mutating tool calls while the
// user is actively dragging a gizmo or slider.

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kagami::agent_mcp {

enum class ClientApproval : std::uint8_t {
    Pending,
    Approved,
    Denied,
};

struct ClientSummary {
    std::uint64_t id = 0;
    std::string name;
    ClientApproval approval = ClientApproval::Pending;
    Policy policy;
    std::size_t pendingMessages = 0;
};

class LocalMcpServer {
public:
    LocalMcpServer() noexcept = default;
    ~LocalMcpServer();
    LocalMcpServer(LocalMcpServer&& other) noexcept;
    LocalMcpServer& operator=(LocalMcpServer&& other) noexcept;
    LocalMcpServer(const LocalMcpServer&) = delete;
    LocalMcpServer& operator=(const LocalMcpServer&) = delete;

    /// Binds a local IPC server at `endpoint`. New clients start in `ClientApproval::Pending`
    /// with `defaultPolicy` until approved or denied via `setApproval()`.
    [[nodiscard]] static Result<LocalMcpServer>
    bind(const std::filesystem::path& endpoint, SessionTargets targets, Policy defaultPolicy = {});

    /// Polls local IPC events and processes ready messages at a frame boundary.
    /// - Approved clients always execute read-only tools, `initialize`, `ping`, and `tools/list`.
    /// - While `userDragging` is true, mutating `tools/call` messages stay queued and run on the
    ///   first `pump(false)` after the drag finishes.
    /// - So do those of a client while another one has a transaction open.
    /// Returns the number of messages dispatched.
    std::size_t pump(bool userDragging = false);

    /// Updates a client's approval state and optional capability policy.
    [[nodiscard]] Result<void> setApproval(std::uint64_t clientId, ClientApproval approval,
                                           std::optional<Policy> policy = std::nullopt);

    /// Rolls back the transaction that a client has open, if any, before the host changes the world
    /// itself. The client hears of it with its next edit. True if there was one.
    bool abortTransaction();

    /// Disconnects a connected client and rolls back any open transaction it held.
    void disconnectClient(std::uint64_t clientId);

    /// Connected clients in ascending id order.
    [[nodiscard]] std::vector<ClientSummary> clients() const;

    [[nodiscard]] const std::filesystem::path& endpoint() const noexcept;

private:
    struct Impl;
    explicit LocalMcpServer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::agent_mcp
