// SPDX-License-Identifier: Apache-2.0
#pragma once

// MCP stdio transport (docs/prototype.md §3.4): newline-delimited JSON-RPC on stdin/stdout.
// A reader thread collects lines; the host drains them at frame boundaries, so the session
// itself stays single-threaded. Engine logs go to stderr and never mix with responses.

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

class StdioTransport {
public:
    /// Starts the reader thread. The thread is detached: it may stay blocked in a read until
    /// the process exits, and only touches state it co-owns.
    StdioTransport();

    /// Lines received since the last call, in arrival order.
    [[nodiscard]] std::vector<std::string> poll();
    /// stdin reached end of file and every line was polled.
    [[nodiscard]] bool closed();
    /// Writes one message line to stdout and flushes.
    static void send(std::string_view line);

private:
    struct Shared;
    std::shared_ptr<Shared> shared_;
};

} // namespace kagami::agent_mcp
