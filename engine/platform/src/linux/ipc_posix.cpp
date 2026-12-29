// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/ipc.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

constexpr int kListenBacklog = 16;

[[nodiscard]] Result<sockaddr_un> makeUnixAddress(const std::filesystem::path& endpoint) {
    if (endpoint.empty()) {
        return makeError(ErrorCode::InvalidArgument, "IPC endpoint path must not be empty");
    }
    const std::string& path = endpoint.native();
    sockaddr_un addr{};
    const std::span<char> sunPath(addr.sun_path);
    if (path.size() >= sunPath.size()) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("IPC socket path exceeds {} bytes: {}", sunPath.size() - 1, path));
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(sunPath.data(), path.data(), path.size());
    sunPath[path.size()] = '\0';
    return addr;
}

[[nodiscard]] socklen_t addressLength(const std::filesystem::path& endpoint) noexcept {
    return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + endpoint.native().size() + 1);
}

[[nodiscard]] Result<void> prepareSocketPath(const std::filesystem::path& endpoint,
                                             const sockaddr_un& addr) {
    if (const std::filesystem::path parent = endpoint.parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return makeError(ErrorCode::Io, std::format("cannot create IPC directory {}: {}",
                                                        parent.string(), ec.message()));
        }
    }
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::symlink_status(endpoint, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return {};
    }
    if (ec) {
        return makeError(ErrorCode::Io,
                         std::format("cannot inspect {}: {}", endpoint.string(), ec.message()));
    }
    if (status.type() != std::filesystem::file_type::socket) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("IPC endpoint exists and is not a socket: {}", endpoint.string()));
    }
    // Probe whether a live server is still listening before unlinking.
    const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX socket address API
        const auto* sockAddr = reinterpret_cast<const sockaddr*>(&addr);
        const int rc = ::connect(probe, sockAddr, addressLength(endpoint));
        const int err = rc == 0 ? 0 : errno;
        ::close(probe);
        if (rc == 0 || err == EINPROGRESS || err == EAGAIN) {
            return makeError(ErrorCode::Io,
                             std::format("IPC endpoint already in use: {}", endpoint.string()));
        }
    }
    if (::unlink(endpoint.c_str()) != 0 && errno != ENOENT) {
        return makeError(ErrorCode::Io,
                         std::format("cannot remove stale socket {}: {}", endpoint.string(),
                                     std::system_category().message(errno)));
    }
    return {};
}

[[nodiscard]] std::string frameLine(std::string_view line) {
    std::string framed(line);
    if (framed.empty() || framed.back() != '\n') {
        framed.push_back('\n');
    }
    return framed;
}

} // namespace

struct LocalServer::Impl {
    struct Client {
        std::uint64_t id = 0;
        int fd = -1;
        std::string readBuf;
        bool discarding = false;
        std::string writeBuf;
    };

    std::filesystem::path endpoint;
    std::size_t maxMessageBytes = 0;
    int listenFd = -1;
    std::uint64_t nextClientId = 1;
    std::vector<Client> clients;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() { closeAll(); }

    void closeAll() noexcept {
        for (Client& client : clients) {
            if (client.fd >= 0) {
                ::close(client.fd);
                client.fd = -1;
            }
        }
        clients.clear();
        if (listenFd >= 0) {
            ::close(listenFd);
            listenFd = -1;
            if (!endpoint.empty()) {
                (void)::unlink(endpoint.c_str());
            }
        }
    }

    [[nodiscard]] static bool flushWrite(Client& client) noexcept {
        while (!client.writeBuf.empty()) {
            const ssize_t n =
                ::send(client.fd, client.writeBuf.data(), client.writeBuf.size(), MSG_NOSIGNAL);
            if (n > 0) {
                client.writeBuf.erase(0, static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return true;
            }
            return false;
        }
        return true;
    }

    void appendBytes(Client& client, std::string_view chunk, std::vector<IpcEvent>& events) const {
        while (!chunk.empty()) {
            const std::size_t newline = chunk.find('\n');
            const std::string_view part = chunk.substr(0, newline);
            if (!client.discarding) {
                const std::size_t limit = maxMessageBytes + 1;
                const std::size_t room =
                    client.readBuf.size() < limit ? limit - client.readBuf.size() : 0;
                client.readBuf.append(part.substr(0, room));
                client.discarding = part.size() > room;
            }
            if (newline == std::string_view::npos) {
                return;
            }
            if (!client.readBuf.empty() && client.readBuf.back() == '\r') {
                client.readBuf.pop_back();
            }
            if (!client.readBuf.empty()) {
                events.push_back(IpcEvent{.kind = IpcEvent::Kind::Message,
                                          .clientId = client.id,
                                          .payload = std::move(client.readBuf)});
            }
            client.readBuf.clear();
            client.discarding = false;
            chunk.remove_prefix(newline + 1);
        }
    }
    void pollClient(Client& client, std::span<char> buffer, std::vector<IpcEvent>& events,
                    bool& alive) const {
        while (alive) {
            const ssize_t n = ::recv(client.fd, buffer.data(), buffer.size(), 0);
            if (n > 0) {
                appendBytes(client, std::string_view(buffer.data(), static_cast<std::size_t>(n)),
                            events);
                continue;
            }
            if (n == 0) {
                alive = false;
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                alive = false;
            }
            break;
        }
    }
};

LocalServer::LocalServer() noexcept = default;

LocalServer::LocalServer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

LocalServer::LocalServer(LocalServer&& other) noexcept = default;

LocalServer& LocalServer::operator=(LocalServer&& other) noexcept = default;

LocalServer::~LocalServer() = default;

Result<LocalServer> LocalServer::bind(const std::filesystem::path& endpoint,
                                      std::size_t maxMessageBytes) {
    if (maxMessageBytes == 0) {
        return makeError(ErrorCode::InvalidArgument, "maxMessageBytes must be > 0");
    }
    const auto addr = makeUnixAddress(endpoint);
    if (!addr) {
        return std::unexpected(addr.error());
    }
    if (auto prepared = prepareSocketPath(endpoint, *addr); !prepared) {
        return std::unexpected(prepared.error());
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return makeError(ErrorCode::Platform, std::format("socket(AF_UNIX) failed: {}",
                                                          std::system_category().message(errno)));
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX socket address API
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&*addr), addressLength(endpoint)) != 0) {
        const int err = errno;
        ::close(fd);
        return makeError(ErrorCode::Io, std::format("bind({}) failed: {}", endpoint.string(),
                                                    std::system_category().message(err)));
    }
    // Restrict socket permissions to owner-only before listening so unauthorized peers cannot
    // connect.
    if (::chmod(endpoint.c_str(), S_IRUSR | S_IWUSR) != 0) {
        const int err = errno;
        ::close(fd);
        (void)::unlink(endpoint.c_str());
        return makeError(ErrorCode::Platform,
                         std::format("chmod(0600, {}) failed: {}", endpoint.string(),
                                     std::system_category().message(err)));
    }
    if (::listen(fd, kListenBacklog) != 0) {
        const int err = errno;
        ::close(fd);
        (void)::unlink(endpoint.c_str());
        return makeError(ErrorCode::Io, std::format("listen({}) failed: {}", endpoint.string(),
                                                    std::system_category().message(err)));
    }

    auto impl = std::make_unique<Impl>();
    impl->endpoint = endpoint;
    impl->maxMessageBytes = maxMessageBytes;
    impl->listenFd = fd;
    return LocalServer(std::move(impl));
}

std::vector<IpcEvent> LocalServer::poll() {
    std::vector<IpcEvent> events;
    if (!impl_ || impl_->listenFd < 0) {
        return events;
    }

    for (;;) {
        const int clientFd =
            ::accept4(impl_->listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        const std::uint64_t id = impl_->nextClientId++;
        impl_->clients.push_back(Impl::Client{.id = id, .fd = clientFd});
        events.push_back(IpcEvent{.kind = IpcEvent::Kind::Connected, .clientId = id});
    }

    std::array<char, 4096> buffer{};
    for (auto it = impl_->clients.begin(); it != impl_->clients.end();) {
        bool alive = Impl::flushWrite(*it);
        impl_->pollClient(*it, buffer, events, alive);
        if (!alive) {
            const std::uint64_t id = it->id;
            ::close(it->fd);
            it = impl_->clients.erase(it);
            events.push_back(IpcEvent{.kind = IpcEvent::Kind::Disconnected, .clientId = id});
        } else {
            ++it;
        }
    }
    return events;
}

Result<void> LocalServer::send(std::uint64_t clientId, std::string_view line) {
    if (!impl_) {
        return makeError(ErrorCode::InvalidArgument, "IPC server is not bound");
    }
    const auto it = std::ranges::find(impl_->clients, clientId, &Impl::Client::id);
    if (it == impl_->clients.end()) {
        return makeError(ErrorCode::NotFound,
                         std::format("IPC client {} is not connected", clientId));
    }
    const std::string framed = frameLine(line);
    const std::size_t maxQueued = std::max(impl_->maxMessageBytes * 8, std::size_t{65536});
    // One answer may be larger, as one with a picture is; the limit is for a client that reads
    // none.
    if (it->writeBuf.size() > maxQueued) {
        return makeError(ErrorCode::Io, std::format("IPC client {} send buffer full", clientId));
    }
    it->writeBuf.append(framed);
    if (!Impl::flushWrite(*it)) {
        return makeError(ErrorCode::Io, std::format("IPC send to client {} failed: {}", clientId,
                                                    std::system_category().message(errno)));
    }
    return {};
}

void LocalServer::disconnect(std::uint64_t clientId) {
    if (!impl_) {
        return;
    }
    const auto it = std::ranges::find(impl_->clients, clientId, &Impl::Client::id);
    if (it == impl_->clients.end()) {
        return;
    }
    if (it->fd >= 0) {
        ::close(it->fd);
    }
    impl_->clients.erase(it);
}

const std::filesystem::path& LocalServer::endpoint() const noexcept {
    static const std::filesystem::path kEmpty;
    return impl_ ? impl_->endpoint : kEmpty;
}

struct LocalClient::Impl {
    int fd = -1;
    std::string readBuf;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    [[nodiscard]] std::optional<std::string> takeBufferedLine() {
        const std::size_t newline = readBuf.find('\n');
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        std::string line = readBuf.substr(0, newline);
        readBuf.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        return line;
    }
};

LocalClient::LocalClient() noexcept = default;

LocalClient::LocalClient(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

LocalClient::LocalClient(LocalClient&& other) noexcept = default;

LocalClient& LocalClient::operator=(LocalClient&& other) noexcept = default;

LocalClient::~LocalClient() = default;

Result<LocalClient> LocalClient::connect(const std::filesystem::path& endpoint) {
    const auto addr = makeUnixAddress(endpoint);
    if (!addr) {
        return std::unexpected(addr.error());
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return makeError(ErrorCode::Platform, std::format("socket(AF_UNIX) failed: {}",
                                                          std::system_category().message(errno)));
    }
    int rc = -1;
    for (;;) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX socket address API
        rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&*addr), addressLength(endpoint));
        if (rc >= 0 || errno != EINTR) {
            break;
        }
    }
    if (rc != 0) {
        const int err = errno;
        ::close(fd);
        return makeError(err == ENOENT ? ErrorCode::NotFound : ErrorCode::Io,
                         std::format("connect({}) failed: {}", endpoint.string(),
                                     std::system_category().message(err)));
    }
    auto impl = std::make_unique<Impl>();
    impl->fd = fd;
    return LocalClient(std::move(impl));
}

Result<void> LocalClient::send(std::string_view line) {
    if (!impl_ || impl_->fd < 0) {
        return makeError(ErrorCode::Io, "IPC client is not connected");
    }
    const std::string framed = frameLine(line);
    std::string_view remaining = framed;
    while (!remaining.empty()) {
        const ssize_t n = ::send(impl_->fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
        if (n > 0) {
            remaining.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return makeError(ErrorCode::Io, std::format("IPC client send failed: {}",
                                                    std::system_category().message(errno)));
    }
    return {};
}

namespace {

[[nodiscard]] int remainingTimeoutMs(std::chrono::steady_clock::time_point deadline) noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return 0;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return ms == 0 ? 1 : static_cast<int>(ms);
}

[[nodiscard]] Result<std::optional<std::string>> finishOnEof(std::string& readBuf) {
    if (readBuf.empty()) {
        return makeError(ErrorCode::Io, "IPC connection closed");
    }
    std::string tail = std::exchange(readBuf, {});
    if (!tail.empty() && tail.back() == '\r') {
        tail.pop_back();
    }
    return std::optional<std::string>{std::move(tail)};
}

} // namespace

Result<std::optional<std::string>> LocalClient::readLine(std::uint32_t timeoutMs) {
    if (!impl_ || impl_->fd < 0) {
        return makeError(ErrorCode::Io, "IPC client is not connected");
    }
    if (auto line = impl_->takeBufferedLine()) {
        return line;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::array<char, 4096> buffer{};
    for (;;) {
        pollfd pfd{.fd = impl_->fd, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&pfd, 1, remainingTimeoutMs(deadline));
        if (ready == 0) {
            return std::optional<std::string>{std::nullopt};
        }
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return makeError(ErrorCode::Io, std::format("IPC poll failed: {}",
                                                        std::system_category().message(errno)));
        }
        const ssize_t n = ::recv(impl_->fd, buffer.data(), buffer.size(), 0);
        if (n == 0) {
            return finishOnEof(impl_->readBuf);
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return makeError(ErrorCode::Io, std::format("IPC recv failed: {}",
                                                        std::system_category().message(errno)));
        }
        impl_->readBuf.append(buffer.data(), static_cast<std::size_t>(n));
        if (auto line = impl_->takeBufferedLine()) {
            return line;
        }
    }
}

} // namespace kagami::platform
