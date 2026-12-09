// SPDX-License-Identifier: Apache-2.0
#pragma once

// MCP stdio transport (docs/prototype.md §3.4): newline-delimited JSON-RPC on stdin/stdout.
// A reader thread collects lines; the host drains them at frame boundaries, so the session
// itself stays single-threaded. Engine logs go to stderr and never mix with responses.

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

class StdioTransport {
public:
    /// Starts a joinable reader thread on stdin. Lines longer than `maxLineBytes` are cut to
    /// maxLineBytes + 1 bytes (pass Policy::maxMessageBytes, so the session refuses them).
    explicit StdioTransport(std::size_t maxLineBytes);
    ~StdioTransport();
    StdioTransport(const StdioTransport&) = delete;
    StdioTransport& operator=(const StdioTransport&) = delete;
    StdioTransport(StdioTransport&&) = delete;
    StdioTransport& operator=(StdioTransport&&) = delete;

    /// Lines received since the last call, in arrival order.
    [[nodiscard]] std::vector<std::string> poll();
    /// Blocks until at least one line is queued or stdin closes.
    void wait();
    /// stdin reached end of file and every line was polled.
    [[nodiscard]] bool closed();
    /// Writes one message line to stdout and flushes.
    static void send(std::string_view line);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::agent_mcp
