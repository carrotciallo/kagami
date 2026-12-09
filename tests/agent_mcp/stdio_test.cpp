// SPDX-License-Identifier: Apache-2.0
// The stdio transport bounds what an untrusted peer can make it buffer: oversize lines are cut,
// and the line queue applies backpressure instead of growing.
#include <kagami/agent_mcp/stdio.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <unistd.h>

#include <thread>

namespace kagami::agent_mcp {
namespace {

/// Points stdin at a pipe for the lifetime of the object and restores it afterwards.
struct PipedStdin {
    int saved = ::dup(STDIN_FILENO);
    int write = -1;

    PipedStdin() {
        std::array<int, 2> fds{-1, -1};
        REQUIRE(::pipe(fds.data()) == 0);
        REQUIRE(::dup2(fds[0], STDIN_FILENO) == STDIN_FILENO);
        ::close(fds[0]);
        write = fds[1];
    }
    ~PipedStdin() {
        closeWrite();
        ::dup2(saved, STDIN_FILENO);
        ::close(saved);
    }
    PipedStdin(const PipedStdin&) = delete;
    PipedStdin& operator=(const PipedStdin&) = delete;
    PipedStdin(PipedStdin&&) = delete;
    PipedStdin& operator=(PipedStdin&&) = delete;

    void send(const std::string& text) const {
        std::size_t done = 0;
        while (done < text.size()) {
            const std::string_view rest = std::string_view(text).substr(done);
            const ssize_t n = ::write(write, rest.data(), rest.size());
            REQUIRE(n > 0);
            done += static_cast<std::size_t>(n);
        }
    }
    void closeWrite() {
        if (write >= 0) {
            ::close(write);
            write = -1;
        }
    }
};

/// Every line until stdin closes, draining as the host does.
std::vector<std::string> drain(StdioTransport& transport) {
    std::vector<std::string> all;
    while (!transport.closed()) {
        transport.wait();
        for (std::string& line : transport.poll()) {
            all.push_back(std::move(line));
        }
    }
    return all;
}

} // namespace

TEST_CASE("stdio cuts oversize lines and keeps reading the next message") {
    PipedStdin input;
    StdioTransport transport(64);
    std::thread writer([&] {
        input.send(std::string(1'000'000, 'x') + "\n{\"id\":1}\r\n");
        input.send(std::string(50, 'y'));
        input.closeWrite();
    });
    const std::vector<std::string> lines = drain(transport);
    writer.join();
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == std::string(65, 'x')); // Still over the limit, so the session refuses it.
    CHECK(lines[1] == "{\"id\":1}");
    CHECK(lines[2] == std::string(50, 'y'));
}

TEST_CASE("stdio queues a bounded number of lines and delivers all of them") {
    PipedStdin input;
    StdioTransport transport(64);
    std::thread writer([&] {
        std::string many;
        for (int i = 0; i < 20'000; ++i) {
            many += std::to_string(i) + '\n';
        }
        input.send(many);
        input.closeWrite();
    });
    std::size_t largestBatch = 0;
    std::vector<std::string> all;
    while (!transport.closed()) {
        transport.wait();
        std::vector<std::string> batch = transport.poll();
        largestBatch = std::max(largestBatch, batch.size());
        all.insert(all.end(), batch.begin(), batch.end());
    }
    writer.join();
    CHECK(largestBatch <= 256);
    REQUIRE(all.size() == 20'000);
    CHECK(all.back() == "19999");
}

TEST_CASE("a stdio transport blocked on a full queue still shuts down") {
    const PipedStdin input;
    std::string many;
    for (int i = 0; i < 1000; ++i) {
        many += "x\n";
    }
    input.send(many); // Fits the pipe buffer; the reader fills its queue and blocks.
    {
        StdioTransport transport(64);
        transport.wait();
    } // The destructor must not hang.
    CHECK(true);
}

} // namespace kagami::agent_mcp
#endif
