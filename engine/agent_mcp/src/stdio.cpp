// SPDX-License-Identifier: Apache-2.0
#include <kagami/agent_mcp/stdio.hpp>

#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

namespace kagami::agent_mcp {

struct StdioTransport::Shared {
    std::mutex mutex;
    std::vector<std::string> lines;
    bool eof = false;
};

StdioTransport::StdioTransport() : shared_(std::make_shared<Shared>()) {
    std::thread([shared = shared_] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.empty()) {
                continue;
            }
            const std::scoped_lock lock(shared->mutex);
            shared->lines.push_back(std::move(line));
        }
        const std::scoped_lock lock(shared->mutex);
        shared->eof = true;
    }).detach();
}

std::vector<std::string> StdioTransport::poll() {
    const std::scoped_lock lock(shared_->mutex);
    return std::exchange(shared_->lines, {});
}

bool StdioTransport::closed() {
    const std::scoped_lock lock(shared_->mutex);
    return shared_->eof && shared_->lines.empty();
}

void StdioTransport::send(std::string_view line) {
    std::cout << line << '\n' << std::flush;
}

} // namespace kagami::agent_mcp
