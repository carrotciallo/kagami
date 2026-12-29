// SPDX-License-Identifier: Apache-2.0
#include "catalog.hpp"
#include "json.hpp"

#include <kagami/agent_mcp/local_server.hpp>
#include <kagami/core/assert.hpp>
#include <kagami/platform/ipc.hpp>

#include <algorithm>
#include <deque>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::agent_mcp {
namespace {

constexpr std::size_t kMaxPendingPerClient = 256;
constexpr int kClientDeniedError = -32000;

/// Extracts `params.clientInfo.name` from an MCP `initialize` message, if present.
[[nodiscard]] std::optional<std::string> extractClientName(std::string_view message) {
    const auto parsed = json::read(message);
    if (!parsed) {
        return std::nullopt;
    }
    const yyjson_val* root = yyjson_doc_get_root(parsed->get());
    if (!yyjson_is_obj(root)) {
        return std::nullopt;
    }
    const auto method = json::string(root, "method");
    if (!method || *method != "initialize") {
        return std::nullopt;
    }
    const yyjson_val* params = yyjson_obj_get(root, "params");
    const yyjson_val* info = yyjson_is_obj(params) ? yyjson_obj_get(params, "clientInfo") : nullptr;
    const auto name = yyjson_is_obj(info) ? json::string(info, "name") : std::nullopt;
    if (!name || name->empty()) {
        return std::nullopt;
    }
    constexpr std::size_t kMaxClientName = 64;
    return std::string(name->substr(0, kMaxClientName));
}

/// True when `message` is a `tools/call` for a non-read-only tool (SceneEdit or AssetWrite),
/// which must wait while the user is dragging (RFC 0006 §3.7).
[[nodiscard]] bool isMutatingMessage(std::string_view message) {
    const auto parsed = json::read(message);
    if (!parsed) {
        return false;
    }
    const yyjson_val* root = yyjson_doc_get_root(parsed->get());
    if (!yyjson_is_obj(root)) {
        return false;
    }
    const auto method = json::string(root, "method");
    if (!method || *method != "tools/call") {
        return false;
    }
    const yyjson_val* params = yyjson_obj_get(root, "params");
    if (!yyjson_is_obj(params)) {
        return false;
    }
    const auto toolName = json::string(params, "name");
    if (!toolName) {
        return false;
    }
    const Tool* tool = findTool(*toolName);
    return tool != nullptr && tool->capability != Capability::Perception;
}

/// Builds a JSON-RPC error response for a denied request (returns nullopt for notifications).
[[nodiscard]] std::optional<std::string> deniedResponse(std::string_view message) {
    const auto parsed = json::read(message);
    if (!parsed) {
        return std::nullopt;
    }
    const yyjson_val* root = yyjson_doc_get_root(parsed->get());
    if (!yyjson_is_obj(root)) {
        return std::nullopt;
    }
    const yyjson_val* id = yyjson_obj_get(root, "id");
    if (id == nullptr) {
        return std::nullopt;
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* reply = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_str(doc.get(), reply, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc.get(), reply, "id", yyjson_val_mut_copy(doc.get(), id));
    yyjson_mut_val* err = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_int(doc.get(), err, "code", kClientDeniedError);
    yyjson_mut_obj_add_str(doc.get(), err, "message", "client denied by host");
    yyjson_mut_obj_add_val(doc.get(), reply, "error", err);
    return json::write(doc.get(), reply);
}

} // namespace

struct LocalMcpServer::Impl {
    struct Client {
        std::uint64_t id = 0;
        std::string name;
        ClientApproval approval = ClientApproval::Pending;
        Policy policy;
        std::deque<std::string> queue;
        std::unique_ptr<Session> session;
    };

    platform::LocalServer server;
    SessionTargets targets;
    Policy defaultPolicy;
    std::vector<Client> clients;
    std::optional<std::uint64_t> transactionOwner;
    std::vector<std::uint64_t> broken; ///< Clients to disconnect.

    [[nodiscard]] Client* findClient(std::uint64_t id) noexcept {
        const auto it = std::ranges::find(clients, id, &Client::id);
        return it != clients.end() ? &*it : nullptr;
    }

    /// A client that takes no answers would wait forever for this one, so it goes.
    void answer(std::uint64_t clientId, std::string_view line) {
        if (!server.send(clientId, line)) {
            broken.push_back(clientId);
        }
    }

    /// For the host, whatever the policy of the client is by now. True if it had one open.
    bool rollbackIfOwned(const Client& client) {
        if (transactionOwner != client.id) {
            return false;
        }
        KAGAMI_ASSERT(client.session != nullptr, "a transaction is opened through a session");
        client.session->abortTransaction();
        KAGAMI_ASSERT(!targets.world->transactionOpen(), "an open transaction can be rolled back");
        transactionOwner.reset();
        return true;
    }

    void ensureSession(Client& client) const {
        if (client.session == nullptr) {
            SessionTargets clientTargets = targets;
            clientTargets.clientName = client.name;
            client.session = std::make_unique<Session>(clientTargets, client.policy);
        } else {
            client.session->setPolicy(client.policy);
            client.session->setClientName(client.name);
        }
    }

    void rejectQueue(Client& client) {
        while (!client.queue.empty()) {
            const std::string message = std::move(client.queue.front());
            client.queue.pop_front();
            if (const auto reply = deniedResponse(message)) {
                answer(client.id, *reply);
            }
        }
    }

    void handleDisconnect(std::uint64_t id) {
        const auto it = std::ranges::find(clients, id, &Client::id);
        if (it == clients.end()) {
            return;
        }
        rollbackIfOwned(*it);
        clients.erase(it);
    }

    void pollEvents() {
        for (platform::IpcEvent& event : server.poll()) {
            switch (event.kind) {
            case platform::IpcEvent::Kind::Connected:
                clients.push_back(Client{.id = event.clientId,
                                         .name = std::format("client-{}", event.clientId),
                                         .approval = ClientApproval::Pending,
                                         .policy = defaultPolicy});
                break;
            case platform::IpcEvent::Kind::Disconnected:
                handleDisconnect(event.clientId);
                break;
            case platform::IpcEvent::Kind::Message:
                enqueueMessage(event.clientId, std::move(event.payload));
                break;
            }
        }
    }

    void enqueueMessage(std::uint64_t id, std::string payload) {
        Client* client = findClient(id);
        if (client == nullptr) {
            return;
        }
        if (const auto announced = extractClientName(payload)) {
            client->name = *announced;
            if (client->session != nullptr) {
                client->session->setClientName(client->name);
            }
        }
        if (client->approval == ClientApproval::Denied) {
            if (const auto reply = deniedResponse(payload)) {
                answer(client->id, *reply);
            }
            return;
        }
        if (client->queue.size() < kMaxPendingPerClient) {
            client->queue.push_back(std::move(payload));
        }
    }

    [[nodiscard]] std::size_t dispatchClient(Client& client, bool userDragging) {
        if (client.approval != ClientApproval::Approved || client.queue.empty()) {
            return 0;
        }
        ensureSession(client);
        std::size_t processed = 0;
        std::deque<std::string> deferred;
        while (!client.queue.empty()) {
            std::string message = std::move(client.queue.front());
            client.queue.pop_front();
            const bool others = transactionOwner && *transactionOwner != client.id;
            if ((userDragging || others) && isMutatingMessage(message)) {
                deferred.push_back(std::move(message));
                continue;
            }
            const bool wasOpen = targets.world != nullptr && targets.world->transactionOpen();
            const std::optional<std::string> reply = client.session->handle(message);
            const bool isOpen = targets.world != nullptr && targets.world->transactionOpen();
            if (!wasOpen && isOpen) {
                transactionOwner = client.id;
            } else if (wasOpen && !isOpen && transactionOwner == client.id) {
                transactionOwner.reset();
            }
            if (reply) {
                answer(client.id, *reply);
            }
            ++processed;
        }
        client.queue = std::move(deferred);
        return processed;
    }
};

LocalMcpServer::LocalMcpServer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

LocalMcpServer::LocalMcpServer(LocalMcpServer&& other) noexcept = default;

LocalMcpServer& LocalMcpServer::operator=(LocalMcpServer&& other) noexcept = default;

LocalMcpServer::~LocalMcpServer() {
    if (impl_ && impl_->transactionOwner.has_value()) {
        if (const Impl::Client* owner = impl_->findClient(*impl_->transactionOwner)) {
            impl_->rollbackIfOwned(*owner);
        }
    }
}

Result<LocalMcpServer> LocalMcpServer::bind(const std::filesystem::path& endpoint,
                                            SessionTargets targets, Policy defaultPolicy) {
    auto server = platform::LocalServer::bind(endpoint, defaultPolicy.maxMessageBytes);
    if (!server) {
        return std::unexpected(server.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->server = std::move(*server);
    impl->targets = std::move(targets);
    impl->defaultPolicy = std::move(defaultPolicy);
    return LocalMcpServer(std::move(impl));
}

std::size_t LocalMcpServer::pump(bool userDragging) {
    if (!impl_) {
        return 0;
    }
    impl_->pollEvents();
    std::size_t processed = 0;
    for (Impl::Client& client : impl_->clients) {
        processed += impl_->dispatchClient(client, userDragging);
    }
    for (const std::uint64_t id : std::exchange(impl_->broken, {})) {
        disconnectClient(id);
    }
    return processed;
}

Result<void> LocalMcpServer::setApproval(std::uint64_t clientId, ClientApproval approval,
                                         std::optional<Policy> policy) {
    if (!impl_) {
        return makeError(ErrorCode::InvalidArgument, "LocalMcpServer is not bound");
    }
    Impl::Client* client = impl_->findClient(clientId);
    if (client == nullptr) {
        return makeError(ErrorCode::NotFound,
                         std::format("MCP client {} is not connected", clientId));
    }
    if (policy.has_value()) {
        client->policy = std::move(*policy);
    }
    client->approval = approval;
    switch (approval) {
    case ClientApproval::Pending:
        impl_->rollbackIfOwned(*client);
        break;
    case ClientApproval::Approved:
        if (!client->policy.allows(Capability::SceneEdit)) {
            impl_->rollbackIfOwned(*client); // It could neither commit nor roll back any more.
        }
        impl_->ensureSession(*client);
        break;
    case ClientApproval::Denied:
        impl_->rollbackIfOwned(*client);
        client->session.reset();
        impl_->rejectQueue(*client);
        break;
    }
    return {};
}

bool LocalMcpServer::abortTransaction() {
    if (!impl_ || !impl_->transactionOwner) {
        return false;
    }
    const Impl::Client* owner = impl_->findClient(*impl_->transactionOwner);
    KAGAMI_ASSERT(owner != nullptr, "a client that leaves takes its transaction along");
    return impl_->rollbackIfOwned(*owner);
}

void LocalMcpServer::disconnectClient(std::uint64_t clientId) {
    if (!impl_) {
        return;
    }
    impl_->server.disconnect(clientId);
    impl_->handleDisconnect(clientId);
}

std::vector<ClientSummary> LocalMcpServer::clients() const {
    std::vector<ClientSummary> out;
    if (!impl_) {
        return out;
    }
    out.reserve(impl_->clients.size());
    for (const Impl::Client& client : impl_->clients) {
        out.push_back(ClientSummary{.id = client.id,
                                    .name = client.name,
                                    .approval = client.approval,
                                    .policy = client.policy,
                                    .pendingMessages = client.queue.size()});
    }
    return out;
}

const std::filesystem::path& LocalMcpServer::endpoint() const noexcept {
    static const std::filesystem::path kEmpty;
    return impl_ ? impl_->server.endpoint() : kEmpty;
}

} // namespace kagami::agent_mcp
