// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/ipc.hpp>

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

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::platform {
namespace {

constexpr DWORD kPipeBufferBytes = 65536;
constexpr DWORD kConnectTimeoutMs = 1000;

[[nodiscard]] std::uint64_t fnv1a(std::string_view text) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char ch : text) {
        hash ^= static_cast<unsigned char>(ch);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] std::wstring pipeNameFor(const std::filesystem::path& endpoint) {
    const std::string raw = endpoint.generic_string();
    if (raw.starts_with("//./pipe/") || raw.starts_with("\\\\.\\pipe\\")) {
        std::wstring out;
        out.reserve(raw.size());
        for (const char ch : raw) {
            out.push_back(ch == '/' ? L'\\' : static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        }
        return out;
    }
    std::string sanitized;
    sanitized.reserve(std::min<std::size_t>(raw.size(), 120));
    for (const char ch : raw) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_';
        sanitized.push_back(ok ? ch : '_');
    }
    if (sanitized.size() > 100) {
        sanitized.resize(100);
    }
    const std::string full = std::format("\\\\.\\pipe\\kagami-{}-{:016x}", sanitized, fnv1a(raw));
    std::wstring wide;
    wide.reserve(full.size());
    for (const char ch : full) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    return wide;
}

[[nodiscard]] std::string frameLine(std::string_view line) {
    std::string framed(line);
    if (framed.empty() || framed.back() != '\n') {
        framed.push_back('\n');
    }
    return framed;
}

[[nodiscard]] Result<void> writeOverlapped(HANDLE pipe, std::string_view data) {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        return makeError(ErrorCode::Platform,
                         std::format("CreateEventW failed (error {})", GetLastError()));
    }
    std::size_t sent = 0;
    while (sent < data.size()) {
        OVERLAPPED ov{};
        ov.hEvent = event;
        ResetEvent(event);
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(data.size() - sent, std::size_t{65536}));
        DWORD written = 0;
        const BOOL ok = WriteFile(pipe, data.data() + sent, chunk, &written, &ov);
        if (ok == FALSE) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                CloseHandle(event);
                return makeError(ErrorCode::Io, std::format("WriteFile failed (error {})", err));
            }
            if (GetOverlappedResult(pipe, &ov, &written, TRUE) == FALSE) {
                const DWORD waitErr = GetLastError();
                CloseHandle(event);
                return makeError(
                    ErrorCode::Io,
                    std::format("GetOverlappedResult(write) failed (error {})", waitErr));
            }
        }
        sent += static_cast<std::size_t>(written);
    }
    CloseHandle(event);
    return {};
}

/// What a client has still to take. No write waits for it, so one that reads nothing holds up
/// nobody else.
class PipeWriter {
public:
    explicit PipeWriter(HANDLE pipe)
        : pipe_(pipe), event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    PipeWriter(const PipeWriter&) = delete;
    PipeWriter& operator=(const PipeWriter&) = delete;
    PipeWriter(PipeWriter&&) = delete;
    PipeWriter& operator=(PipeWriter&&) = delete;
    ~PipeWriter() {
        if (writing_) {
            // The system uses the buffer until the write has ended.
            CancelIoEx(pipe_, &overlapped_);
            DWORD written = 0;
            GetOverlappedResult(pipe_, &overlapped_, &written, TRUE);
        }
        if (event_ != nullptr) {
            CloseHandle(event_);
        }
    }

    [[nodiscard]] std::size_t queued() const { return current_.size() + waiting_.size(); }
    void add(std::string_view data) { waiting_.append(data); }
    /// Writes what the pipe takes now; false if the client is gone.
    [[nodiscard]] bool flush() {
        for (;;) {
            if (writing_) {
                DWORD written = 0;
                if (GetOverlappedResult(pipe_, &overlapped_, &written, FALSE) == FALSE) {
                    writing_ = GetLastError() == ERROR_IO_INCOMPLETE;
                    return writing_;
                }
                writing_ = false;
                done_ += written;
            }
            if (done_ == current_.size()) {
                current_ = std::exchange(waiting_, {});
                done_ = 0;
                if (current_.empty()) {
                    return true;
                }
            }
            overlapped_ = {};
            overlapped_.hEvent = event_;
            const auto size = static_cast<DWORD>(
                std::min<std::size_t>(current_.size() - done_, kPipeBufferBytes));
            if (WriteFile(pipe_, current_.data() + done_, size, nullptr, &overlapped_) == FALSE &&
                GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            writing_ = true;
        }
    }

private:
    HANDLE pipe_;
    HANDLE event_;
    OVERLAPPED overlapped_{};
    bool writing_ = false;
    std::string current_; ///< Stays as it is during a write.
    std::size_t done_ = 0;
    std::string waiting_;
};

} // namespace

struct LocalServer::Impl {
    struct Client {
        std::uint64_t id = 0;
        HANDLE pipe = INVALID_HANDLE_VALUE;
        std::string readBuf;
        bool discarding = false;
        std::unique_ptr<PipeWriter> writer;

        void close() {
            writer.reset(); // Before its pipe.
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
    };

    std::filesystem::path endpoint;
    std::wstring pipeName;
    std::size_t maxMessageBytes = 0;
    std::uint64_t nextClientId = 1;
    HANDLE listenPipe = INVALID_HANDLE_VALUE;
    HANDLE acceptEvent = nullptr;
    OVERLAPPED acceptOv{};
    bool acceptPending = false;
    bool acceptReady = false;
    std::vector<Client> clients;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() { closeAll(); }

    void closeListener() noexcept {
        if (listenPipe != INVALID_HANDLE_VALUE) {
            if (acceptPending) {
                // The system uses acceptOv until the accept has ended.
                CancelIoEx(listenPipe, &acceptOv);
                DWORD transferred = 0;
                GetOverlappedResult(listenPipe, &acceptOv, &transferred, TRUE);
                acceptPending = false;
            }
            CloseHandle(listenPipe);
            listenPipe = INVALID_HANDLE_VALUE;
        }
        acceptReady = false;
    }

    void closeAll() noexcept {
        closeListener();
        if (acceptEvent != nullptr) {
            CloseHandle(acceptEvent);
            acceptEvent = nullptr;
        }
        for (Client& client : clients) {
            client.close();
        }
        clients.clear();
    }

    [[nodiscard]] Result<void> startListener(bool firstInstance) {
        const DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                               (firstInstance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        const HANDLE pipe = CreateNamedPipeW(
            pipeName.c_str(), openMode,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES, kPipeBufferBytes, kPipeBufferBytes, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            return makeError(ErrorCode::Io, std::format("CreateNamedPipeW failed (error {})", err));
        }
        ResetEvent(acceptEvent);
        acceptOv = OVERLAPPED{};
        acceptOv.hEvent = acceptEvent;
        acceptPending = false;
        acceptReady = false;
        if (ConnectNamedPipe(pipe, &acceptOv) == FALSE) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                acceptPending = true;
            } else if (err == ERROR_PIPE_CONNECTED) {
                acceptReady = true;
            } else {
                CloseHandle(pipe);
                return makeError(ErrorCode::Io,
                                 std::format("ConnectNamedPipe failed (error {})", err));
            }
        } else {
            acceptReady = true;
        }
        listenPipe = pipe;
        return {};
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
};

LocalServer::LocalServer() noexcept = default;

LocalServer::LocalServer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

LocalServer::LocalServer(LocalServer&& other) noexcept = default;

LocalServer& LocalServer::operator=(LocalServer&& other) noexcept = default;

LocalServer::~LocalServer() = default;

Result<LocalServer> LocalServer::bind(const std::filesystem::path& endpoint,
                                      std::size_t maxMessageBytes) {
    if (endpoint.empty()) {
        return makeError(ErrorCode::InvalidArgument, "IPC endpoint path must not be empty");
    }
    if (maxMessageBytes == 0) {
        return makeError(ErrorCode::InvalidArgument, "maxMessageBytes must be > 0");
    }
    auto impl = std::make_unique<Impl>();
    impl->endpoint = endpoint;
    impl->pipeName = pipeNameFor(endpoint);
    impl->maxMessageBytes = maxMessageBytes;
    impl->acceptEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl->acceptEvent == nullptr) {
        return makeError(ErrorCode::Platform,
                         std::format("CreateEventW failed (error {})", GetLastError()));
    }
    if (auto started = impl->startListener(true); !started) {
        return std::unexpected(started.error());
    }
    return LocalServer(std::move(impl));
}

std::vector<IpcEvent> LocalServer::poll() {
    std::vector<IpcEvent> events;
    if (!impl_) {
        return events;
    }

    while (impl_->listenPipe != INVALID_HANDLE_VALUE) {
        bool connected = impl_->acceptReady;
        if (!connected && impl_->acceptPending &&
            WaitForSingleObject(impl_->acceptEvent, 0) == WAIT_OBJECT_0) {
            DWORD transferred = 0;
            connected = GetOverlappedResult(impl_->listenPipe, &impl_->acceptOv, &transferred,
                                            FALSE) != FALSE;
            impl_->acceptPending = false;
        }
        if (!connected) {
            break;
        }
        const HANDLE accepted = std::exchange(impl_->listenPipe, INVALID_HANDLE_VALUE);
        impl_->acceptPending = false;
        impl_->acceptReady = false;
        const std::uint64_t id = impl_->nextClientId++;
        impl_->clients.push_back(Impl::Client{
            .id = id, .pipe = accepted, .writer = std::make_unique<PipeWriter>(accepted)});
        events.push_back(IpcEvent{.kind = IpcEvent::Kind::Connected, .clientId = id});
        if (!impl_->startListener(false)) {
            break;
        }
    }

    std::array<char, 4096> buffer{};
    for (auto it = impl_->clients.begin(); it != impl_->clients.end();) {
        bool alive = it->writer->flush();
        while (alive) {
            DWORD available = 0;
            if (PeekNamedPipe(it->pipe, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                alive = false;
                break;
            }
            if (available == 0) {
                break;
            }
            const DWORD toRead = std::min(available, static_cast<DWORD>(buffer.size()));
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (ov.hEvent == nullptr) {
                alive = false;
                break;
            }
            DWORD readBytes = 0;
            BOOL ok = ReadFile(it->pipe, buffer.data(), toRead, &readBytes, &ov);
            if (ok == FALSE && GetLastError() == ERROR_IO_PENDING) {
                ok = GetOverlappedResult(it->pipe, &ov, &readBytes, TRUE);
            }
            CloseHandle(ov.hEvent);
            if (ok == FALSE || readBytes == 0) {
                alive = false;
                break;
            }
            impl_->appendBytes(
                *it, std::string_view(buffer.data(), static_cast<std::size_t>(readBytes)), events);
        }
        if (!alive) {
            const std::uint64_t id = it->id;
            it->close();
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
    if (it->writer->queued() > maxQueued) {
        return makeError(ErrorCode::Io, std::format("IPC client {} send buffer full", clientId));
    }
    it->writer->add(framed);
    if (!it->writer->flush()) {
        return makeError(ErrorCode::Io, std::format("IPC send to client {} failed", clientId));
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
    it->close();
    impl_->clients.erase(it);
}

const std::filesystem::path& LocalServer::endpoint() const noexcept {
    static const std::filesystem::path kEmpty;
    return impl_ ? impl_->endpoint : kEmpty;
}

struct LocalClient::Impl {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::string readBuf;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl() {
        if (pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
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
    if (endpoint.empty()) {
        return makeError(ErrorCode::InvalidArgument, "IPC endpoint path must not be empty");
    }
    const std::wstring pipeName = pipeNameFor(endpoint);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            auto impl = std::make_unique<Impl>();
            impl->pipe = pipe;
            return LocalClient(std::move(impl));
        }
        const DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY && attempt == 0 &&
            WaitNamedPipeW(pipeName.c_str(), kConnectTimeoutMs) != FALSE) {
            continue;
        }
        return makeError(err == ERROR_FILE_NOT_FOUND ? ErrorCode::NotFound : ErrorCode::Io,
                         std::format("CreateFileW({}) failed (error {})", endpoint.string(), err));
    }
    return makeError(ErrorCode::Io, std::format("IPC pipe busy: {}", endpoint.string()));
}

Result<void> LocalClient::send(std::string_view line) {
    if (!impl_ || impl_->pipe == INVALID_HANDLE_VALUE) {
        return makeError(ErrorCode::Io, "IPC client is not connected");
    }
    return writeOverlapped(impl_->pipe, frameLine(line));
}

Result<std::optional<std::string>> LocalClient::readLine(std::uint32_t timeoutMs) {
    if (!impl_ || impl_->pipe == INVALID_HANDLE_VALUE) {
        return makeError(ErrorCode::Io, "IPC client is not connected");
    }
    if (auto line = impl_->takeBufferedLine()) {
        return line;
    }

    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        return makeError(ErrorCode::Platform,
                         std::format("CreateEventW failed (error {})", GetLastError()));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        DWORD remainingMs = 0;
        if (now < deadline) {
            remainingMs = static_cast<DWORD>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (remainingMs == 0) {
                remainingMs = 1;
            }
        }
        OVERLAPPED ov{};
        ov.hEvent = event;
        ResetEvent(event);
        DWORD readBytes = 0;
        BOOL ok = ReadFile(impl_->pipe, buffer.data(), static_cast<DWORD>(buffer.size()),
                           &readBytes, &ov);
        if (ok == FALSE) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                const DWORD waited = WaitForSingleObject(event, remainingMs);
                if (waited == WAIT_TIMEOUT) {
                    CancelIo(impl_->pipe);
                }
                ok = GetOverlappedResult(impl_->pipe, &ov, &readBytes, TRUE);
                // The read may have ended before it was canceled.
                if (waited == WAIT_TIMEOUT && ok == FALSE) {
                    CloseHandle(event);
                    return std::optional<std::string>{std::nullopt};
                }
            } else {
                CloseHandle(event);
                return makeError(ErrorCode::Io, std::format("IPC ReadFile failed (error {})", err));
            }
        }
        if (ok == FALSE || readBytes == 0) {
            CloseHandle(event);
            if (!impl_->readBuf.empty()) {
                std::string tail = std::exchange(impl_->readBuf, {});
                if (!tail.empty() && tail.back() == '\r') {
                    tail.pop_back();
                }
                return std::optional<std::string>{std::move(tail)};
            }
            return makeError(ErrorCode::Io, "IPC connection closed");
        }
        impl_->readBuf.append(buffer.data(), static_cast<std::size_t>(readBytes));
        if (auto line = impl_->takeBufferedLine()) {
            CloseHandle(event);
            return line;
        }
    }
}

} // namespace kagami::platform
