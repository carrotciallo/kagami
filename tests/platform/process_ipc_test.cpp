// SPDX-License-Identifier: Apache-2.0
// Child process spawning, output capture, termination/reaping and local IPC round-trips
// (RFC 0006 ED3, ED7).
#include "scratch_dir.hpp"

#include <kagami/platform/ipc.hpp>
#include <kagami/platform/process.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace kagami::platform {
namespace {

/// Polls `process` until it exits or `timeoutMs` elapses, draining output along the way.
std::optional<int> waitForExit(ChildProcess& process, std::string& output, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        output += process.readOutput();
        if (const auto code = process.pollExit()) {
            output += process.readOutput();
            return code;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

/// Polls `server` until `predicate(events)` holds or `timeoutMs` elapses.
template <typename Predicate>
bool pollUntil(LocalServer& server, std::vector<IpcEvent>& collected, const Predicate& predicate,
               int timeoutMs = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        std::vector<IpcEvent> batch = server.poll();
        for (IpcEvent& ev : batch) {
            collected.push_back(std::move(ev));
        }
        if (predicate(collected)) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

} // namespace

TEST_CASE("ChildProcess captures merged stdout and stderr and reports exit codes") {
    ProcessOptions okOpts;
#ifdef _WIN32
    okOpts.program = "cmd.exe";
    okOpts.args = {"/c", "echo hello-out & echo hello-err 1>&2"};
#else
    okOpts.program = "/bin/sh";
    okOpts.args = {"-c", "printf 'hello-out\\n'; printf 'hello-err\\n' >&2"};
#endif
    auto child = ChildProcess::spawn(okOpts);
    REQUIRE(child.has_value());
    std::string output;
    const auto code = waitForExit(*child, output);
    REQUIRE(code.has_value());
    CHECK(code == std::optional<int>{0});
    CHECK(output.contains("hello-out"));
    CHECK(output.contains("hello-err"));
    // Subsequent pollExit() stays idempotent.
    CHECK(child->pollExit() == std::optional<int>{0});

    ProcessOptions failOpts;
#ifdef _WIN32
    failOpts.program = "cmd.exe";
    failOpts.args = {"/c", "exit /b 42"};
#else
    failOpts.program = "/bin/sh";
    failOpts.args = {"-c", "exit 42"};
#endif
    auto failing = ChildProcess::spawn(failOpts);
    REQUIRE(failing.has_value());
    std::string emptyOut;
    const auto failCode = waitForExit(*failing, emptyOut);
    REQUIRE(failCode.has_value());
    CHECK(failCode == std::optional<int>{42});
}

TEST_CASE("ChildProcess respects working directory and terminates running children cleanly") {
    const test::ScratchDir scratch("proc-test");
    ProcessOptions pwdOpts;
    pwdOpts.workingDirectory = scratch.path();
#ifdef _WIN32
    pwdOpts.program = "cmd.exe";
    pwdOpts.args = {"/c", "cd"};
#else
    pwdOpts.program = "/bin/sh";
    pwdOpts.args = {"-c", "pwd"};
#endif
    auto pwdChild = ChildProcess::spawn(pwdOpts);
    REQUIRE(pwdChild.has_value());
    std::string pwdOut;
    const auto pwdCode = waitForExit(*pwdChild, pwdOut);
    REQUIRE(pwdCode.has_value());
    CHECK(pwdCode == std::optional<int>{0});
    CHECK(pwdOut.contains(scratch.path().filename().string()));

    ProcessOptions sleepOpts;
#ifdef _WIN32
    sleepOpts.program = "cmd.exe";
    sleepOpts.args = {"/c", "ping -n 30 127.0.0.1 >nul"};
#else
    sleepOpts.program = "/bin/sh";
    sleepOpts.args = {"-c", "sleep 30"};
#endif
    auto sleeper = ChildProcess::spawn(sleepOpts);
    REQUIRE(sleeper.has_value());
    CHECK_FALSE(sleeper->pollExit().has_value());
    sleeper->terminate();
    CHECK(sleeper->pollExit().has_value());

    CHECK_FALSE(ChildProcess::spawn(ProcessOptions{.program = ""}).has_value());
    CHECK_FALSE(ChildProcess::spawn(ProcessOptions{.program = "/nonexistent-kagami-binary-xyz"})
                    .has_value());
    CHECK_FALSE(ChildProcess::spawn(ProcessOptions{.program = pwdOpts.program,
                                                   .workingDirectory = scratch.path() / "nope"})
                    .has_value());
}

TEST_CASE("LocalServer and LocalClient exchange newline-delimited messages and clean up") {
    const test::ScratchDir scratch("ipc-test");
    const std::filesystem::path endpoint = scratch.path() / "editor.sock";

    // Refuse to clobber a non-socket regular file on POSIX.
#ifndef _WIN32
    {
        const std::filesystem::path regular = scratch.path() / "not-a-socket";
        std::ofstream file(regular);
        file << "keep";
        file.close();
        CHECK_FALSE(LocalServer::bind(regular).has_value());
        CHECK(std::filesystem::exists(regular));
    }
#endif

    {
        auto server = LocalServer::bind(endpoint);
        REQUIRE(server.has_value());
        CHECK(server->endpoint() == endpoint);

#ifndef _WIN32
        struct stat st{};
        REQUIRE(::stat(endpoint.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777U) == 0600U);
#endif

        auto client = LocalClient::connect(endpoint);
        REQUIRE(client.has_value());

        // Timeout with no data returns nullopt without error.
        const auto nothing = client->readLine(20);
        REQUIRE(nothing.has_value());
        CHECK_FALSE(nothing->has_value());

        REQUIRE(client->send(R"({"jsonrpc":"2.0","id":1,"method":"ping"})").has_value());
        REQUIRE(client->send("second-line").has_value());

        std::vector<IpcEvent> events;
        REQUIRE(pollUntil(*server, events, [](const std::vector<IpcEvent>& evs) {
            std::size_t msgCount = 0;
            for (const IpcEvent& e : evs) {
                if (e.kind == IpcEvent::Kind::Message) {
                    ++msgCount;
                }
            }
            return msgCount >= 2;
        }));

        std::uint64_t clientId = 0;
        std::vector<std::string> received;
        for (const IpcEvent& ev : events) {
            if (ev.kind == IpcEvent::Kind::Connected) {
                clientId = ev.clientId;
            } else if (ev.kind == IpcEvent::Kind::Message) {
                received.push_back(ev.payload);
            }
        }
        REQUIRE(clientId != 0);
        REQUIRE(received.size() == 2);
        CHECK(received[0] == R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
        CHECK(received[1] == "second-line");

        REQUIRE(server->send(clientId, R"({"jsonrpc":"2.0","id":1,"result":{}})").has_value());
        const auto reply = client->readLine(1000);
        REQUIRE(reply.has_value());
        REQUIRE(reply->has_value());
        CHECK(*reply == std::optional<std::string>{R"({"jsonrpc":"2.0","id":1,"result":{}})"});

        // An answer with a picture is larger than the socket takes at once.
        const std::string large(std::size_t{3} << 20U, 'x');
        REQUIRE(server->send(clientId, large).has_value());
        std::optional<std::string> read;
        for (int i = 0; i < 1000 && !read; ++i) {
            CHECK(server->poll().empty());
            const auto line = client->readLine(5);
            REQUIRE(line.has_value());
            read = *line;
        }
        CHECK(read == large);

        // Dropping the client reports a Disconnected event on the server.
        client = LocalClient{};
        std::vector<IpcEvent> disconnectEvents;
        REQUIRE(pollUntil(*server, disconnectEvents, [&](const std::vector<IpcEvent>& evs) {
            return std::ranges::any_of(evs, [&](const IpcEvent& e) {
                return e.kind == IpcEvent::Kind::Disconnected && e.clientId == clientId;
            });
        }));
    }

#ifndef _WIN32
    // Destructor unlinked the socket file.
    CHECK_FALSE(std::filesystem::exists(endpoint));
#endif
}

} // namespace kagami::platform
