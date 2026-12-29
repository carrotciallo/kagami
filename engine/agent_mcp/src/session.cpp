// SPDX-License-Identifier: Apache-2.0
// JSON-RPC 2.0 / MCP protocol layer (initialize, ping, tools/list, tools/call), capability
// scoping, input checks and transaction budgets.
#include "catalog.hpp"
#include "security.hpp"
#include "tools.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/assert.hpp>

#include <format>
#include <string>
#include <utility>

namespace kagami::agent_mcp {
namespace {

constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;

constexpr std::string_view kAborted =
    "the host has rolled back the transaction, because the user changed the scene; look at the "
    "scene and begin again";

struct Reply {
    json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());

    explicit Reply(yyjson_val* id) {
        yyjson_mut_obj_add_str(doc.get(), root, "jsonrpc", "2.0");
        yyjson_mut_obj_add_val(doc.get(), root, "id",
                               id != nullptr ? yyjson_val_mut_copy(doc.get(), id)
                                             : yyjson_mut_null(doc.get()));
    }
    [[nodiscard]] std::string result(yyjson_mut_val* value) const {
        yyjson_mut_obj_add_val(doc.get(), root, "result", value);
        return json::write(doc.get(), root);
    }
    [[nodiscard]] std::string error(int code, std::string_view message) const {
        yyjson_mut_val* err = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add_int(doc.get(), err, "code", code);
        yyjson_mut_obj_add_strncpy(doc.get(), err, "message", message.data(), message.size());
        yyjson_mut_obj_add_val(doc.get(), root, "error", err);
        return json::write(doc.get(), root);
    }
};

[[nodiscard]] std::string initializeResult(const Reply& reply) {
    yyjson_mut_doc* doc = reply.doc.get();
    yyjson_mut_val* result = yyjson_mut_obj(doc);
    // The server proposes the one version it speaks; the client decides whether to continue.
    yyjson_mut_obj_add_strn(doc, result, "protocolVersion", kProtocolVersion.data(),
                            kProtocolVersion.size());
    yyjson_mut_val* capabilities = yyjson_mut_obj(doc);
    yyjson_mut_val* tools = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, tools, "listChanged", false);
    yyjson_mut_obj_add_val(doc, capabilities, "tools", tools);
    yyjson_mut_obj_add_val(doc, result, "capabilities", capabilities);
    yyjson_mut_val* info = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strn(doc, info, "name", kServerName.data(), kServerName.size());
    yyjson_mut_obj_add_str(doc, info, "version", KAGAMI_PROJECT_VERSION);
    yyjson_mut_obj_add_val(doc, result, "serverInfo", info);
    yyjson_mut_obj_add_str(
        doc, result, "instructions",
        "Kagami scene. Call scene_describe first. Edits apply at frame boundaries; group related "
        "edits in txn_begin/txn_commit, place objects with the layout_* tools (they reject "
        "interpenetration) and use view_capture telemetry (p99_relative) to judge exposure.");
    return reply.result(result);
}

[[nodiscard]] std::string callResult(const Reply& reply, const ToolOutput& output) {
    yyjson_mut_doc* doc = reply.doc.get();
    yyjson_mut_val* result = yyjson_mut_obj(doc);
    yyjson_mut_val* content = yyjson_mut_arr(doc);
    yyjson_mut_val* text = yyjson_mut_arr_add_obj(doc, content);
    yyjson_mut_obj_add_str(doc, text, "type", "text");
    yyjson_mut_obj_add_strncpy(doc, text, "text", output.json.data(), output.json.size());
    for (const ToolOutput::Image& image : output.images) {
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(doc, content);
        yyjson_mut_obj_add_str(doc, item, "type", "image");
        yyjson_mut_obj_add_strncpy(doc, item, "data", image.base64.data(), image.base64.size());
        yyjson_mut_obj_add_strncpy(doc, item, "mimeType", image.mimeType.data(),
                                   image.mimeType.size());
    }
    yyjson_mut_obj_add_val(doc, result, "content", content);
    if (!output.isError) {
        if (yyjson_mut_val* structured = json::embed(doc, output.json);
            yyjson_mut_is_obj(structured)) {
            yyjson_mut_obj_add_val(doc, result, "structuredContent", structured);
        }
    }
    yyjson_mut_obj_add_bool(doc, result, "isError", output.isError);
    return reply.result(result);
}

[[nodiscard]] std::string_view capabilityName(Capability capability) {
    switch (capability) {
    case Capability::Perception:
        return "perception";
    case Capability::SceneEdit:
        return "scene edit";
    case Capability::AssetWrite:
        return "asset write";
    }
    return {};
}

} // namespace

Session::Session(SessionTargets targets, Policy policy)
    : targets_(std::move(targets)), policy_(std::move(policy)) {
    KAGAMI_ASSERT((targets_.ui == nullptr) == (targets_.input == nullptr),
                  "a session takes a UI together with its action mapper");
    if (targets_.world != nullptr && !targets_.editing) {
        targets_.world->setJournaling(true);
    }
}

Result<void> Session::offers(const Tool& tool) const {
    if (!policy_.allows(tool.capability)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{} needs the {} capability, which this session does not "
                                     "grant",
                                     tool.name, capabilityName(tool.capability)));
    }
    if (targets_.editing && needsGame(tool.handler)) {
        return makeError(
            ErrorCode::Unsupported,
            std::format("{} needs a running game; this is the scene of an editor", tool.name));
    }
    return {};
}

std::string Session::toolsJson() const {
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* list = yyjson_mut_arr(d);
    for (const Tool& tool : tools()) {
        if (!offers(tool)) {
            continue;
        }
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(d, list);
        yyjson_mut_obj_add_strn(d, item, "name", tool.name.data(), tool.name.size());
        yyjson_mut_obj_add_strn(d, item, "description", tool.description.data(),
                                tool.description.size());
        yyjson_mut_obj_add_val(d, item, "inputSchema", json::embed(d, tool.inputSchema));
        yyjson_mut_val* annotations = yyjson_mut_obj(d);
        yyjson_mut_obj_add_bool(d, annotations, "readOnlyHint",
                                tool.capability == Capability::Perception);
        yyjson_mut_obj_add_val(d, item, "annotations", annotations);
    }
    return json::write(d, list);
}

std::optional<std::string> Session::handle(std::string_view message) {
    if (message.size() > policy_.maxMessageBytes) {
        return Reply(nullptr).error(
            kInvalidRequest, std::format("message exceeds {} bytes", policy_.maxMessageBytes));
    }
    const auto parsed = json::read(message);
    if (!parsed) {
        return Reply(nullptr).error(kParseError, "parse error");
    }
    const yyjson_val* root = yyjson_doc_get_root(parsed->get());
    if (!yyjson_is_obj(root)) {
        return Reply(nullptr).error(kInvalidRequest, "invalid request");
    }
    yyjson_val* id = yyjson_obj_get(root, "id");
    const auto method = json::string(root, "method");
    if (!method) {
        return Reply(id).error(kInvalidRequest, "invalid request");
    }
    if (id == nullptr) {
        return std::nullopt; // Notifications (initialized, cancelled) need no reply.
    }
    const yyjson_val* params = yyjson_obj_get(root, "params");
    const Reply reply(id);
    if (*method == "initialize") {
        return initializeResult(reply);
    }
    if (*method == "ping") {
        return reply.result(yyjson_mut_obj(reply.doc.get()));
    }
    if (*method == "tools/list") {
        yyjson_mut_val* result = yyjson_mut_obj(reply.doc.get());
        yyjson_mut_obj_add_val(reply.doc.get(), result, "tools",
                               json::embed(reply.doc.get(), toolsJson()));
        return reply.result(result);
    }
    if (*method == "tools/call") {
        const auto name = json::string(params, "name");
        if (!name) {
            return reply.error(kInvalidParams, "tools/call needs a tool name");
        }
        yyjson_val const* arguments = yyjson_obj_get(params, "arguments");
        std::string argumentsJson = "{}";
        if (arguments != nullptr) {
            argumentsJson = json::write(arguments);
            if (argumentsJson.empty()) {
                return reply.error(kInvalidParams, "unserializable arguments");
            }
        }
        return callResult(reply, callTool(*name, argumentsJson));
    }
    return reply.error(kMethodNotFound, "method not found");
}

ToolOutput Session::callTool(std::string_view name, std::string_view argumentsJson) {
    const Tool* tool = findTool(name);
    if (tool == nullptr) {
        return toolError(std::format("unknown tool: {}", name));
    }
    if (const auto offered = offers(*tool); !offered) {
        return toolError(offered.error().message);
    }
    if (argumentsJson.size() > policy_.maxMessageBytes) {
        return toolError(std::format("arguments exceed {} bytes", policy_.maxMessageBytes));
    }
    const auto parsed = json::read(argumentsJson);
    yyjson_val* args = parsed ? yyjson_doc_get_root(parsed->get()) : nullptr;
    if (!yyjson_is_obj(args)) {
        return toolError("arguments must be a JSON object");
    }
    if (auto valid = validateArguments(*tool, args); !valid) {
        return toolError(valid.error().message);
    }
    const ToolCall call{.args = args};
    struct ActiveToolScope {
        std::string_view& slot;
        std::string_view previous;
        ActiveToolScope(std::string_view& target, std::string_view current) noexcept
            : slot(target), previous(std::exchange(target, current)) {}
        ~ActiveToolScope() { slot = previous; }
        ActiveToolScope(const ActiveToolScope&) = delete;
        ActiveToolScope& operator=(const ActiveToolScope&) = delete;
        ActiveToolScope(ActiveToolScope&&) = delete;
        ActiveToolScope& operator=(ActiveToolScope&&) = delete;
    };
    const ActiveToolScope activeTool(activeToolName_, tool->name);
    switch (tool->handler) {
    case Handler::Describe:
        return describe();
    case Handler::GetEntity:
        return getEntity(call);
    case Handler::TxnBegin:
    case Handler::TxnCommit:
    case Handler::TxnRollback:
        return transaction(tool->name);
    case Handler::Spawn:
        return spawn(call);
    case Handler::Remove:
        return remove(call);
    case Handler::SetStruct:
        return setStruct(tool->structName, call);
    case Handler::LookAt:
        return lookAt(call);
    case Handler::SaveScene:
        return saveScene(call);
    case Handler::ImportAsset:
        return importAsset(call);
    case Handler::PlaceOn:
        return placeOn(call);
    case Handler::PlaceNextTo:
        return placeNextTo(call);
    case Handler::PlaceRow:
        return placeRow(call);
    case Handler::Raycast:
        return raycast(call);
    case Handler::Sweep:
        return sweep(call);
    case Handler::Overlap:
        return overlap(call);
    case Handler::FindPath:
        return findPath(call);
    case Handler::Contacts:
        return contacts(call);
    case Handler::AudioVoices:
        return audioVoices();
    case Handler::RenderSettings:
        return renderSettings(call);
    case Handler::Capture:
        return capture(call);
    case Handler::LoadScript:
        return loadScript(call);
    case Handler::ScriptErrors:
        return scriptErrors();
    case Handler::SpawnPrefab:
        return spawnPrefab(call);
    case Handler::LoadLevel:
        return loadLevel(call);
    case Handler::Animate:
        return animate(call);
    case Handler::PlayMusic:
        return playMusic(call);
    case Handler::SendMessage:
        return sendMessage(call);
    case Handler::Step:
        return step(call);
    case Handler::DescribeUi:
        return describeUi();
    case Handler::ActivateUi:
        return activateUi(call);
    case Handler::Pick:
        return pick(call);
    }
    return toolError("unhandled tool");
}

std::string_view Session::editAuthor() const noexcept {
    return targets_.clientName.empty() ? std::string_view("mcp")
                                       : std::string_view(targets_.clientName);
}

Result<void> Session::commitWithHook(std::string_view toolName) {
    runtime::World& world = *targets_.world;
    if (!world.transactionOpen()) {
        return world.commit();
    }
    if (targets_.editHook.onSceneChanged != nullptr && transactionBefore_.has_value() &&
        transactionCommands_ > 0) {
        if (auto hook =
                targets_.editHook.onSceneChanged(targets_.editHook.context, editAuthor(), toolName,
                                                 *transactionBefore_, world.registry());
            !hook) {
            [[maybe_unused]] const auto rolled = world.rollback();
            transactionBefore_.reset();
            transactionCommands_ = 0;
            return std::unexpected(std::move(hook.error()));
        }
    }
    auto committed = world.commit();
    transactionBefore_.reset();
    transactionCommands_ = 0;
    return committed;
}

void Session::abortTransaction() {
    if (targets_.world->rollback()) {
        transactionBefore_.reset();
        transactionCommands_ = 0;
        transactionAborted_ = true;
    }
}

Result<runtime::CommandResult> Session::apply(const runtime::Command& command) {
    runtime::World& world = *targets_.world;
    if (transactionAborted_) {
        return makeError(ErrorCode::InvalidArgument, std::string(kAborted));
    }
    if (world.transactionOpen()) {
        if (std::chrono::steady_clock::now() - transactionStart_ > policy_.maxTransactionTime) {
            return makeError(ErrorCode::InvalidArgument,
                             "the transaction exceeded its time budget; roll it back");
        }
        if (transactionCommands_ >= policy_.maxTransactionCommands) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("the transaction already holds {} commands, its budget; "
                                         "commit or roll it back",
                                         transactionCommands_));
        }
        auto result = world.apply(command);
        if (result) {
            ++transactionCommands_;
        }
        return result;
    }
    if (targets_.editHook.onSceneChanged != nullptr) {
        if (auto begun = world.begin(); !begun) {
            return std::unexpected(begun.error());
        }
        const runtime::Registry before = world.registry();
        auto result = world.apply(command);
        if (!result) {
            [[maybe_unused]] const auto rolled = world.rollback();
            return result;
        }
        const std::string_view toolName =
            activeToolName_.empty() ? std::string_view("edit") : activeToolName_;
        if (auto hook = targets_.editHook.onSceneChanged(targets_.editHook.context, editAuthor(),
                                                         toolName, before, world.registry());
            !hook) {
            [[maybe_unused]] const auto rolled = world.rollback();
            return std::unexpected(std::move(hook.error()));
        }
        const Result<void> committed = world.commit();
        KAGAMI_ASSERT(committed.has_value(), "private edit transaction must be open");
        return result;
    }
    return world.apply(command);
}

ToolOutput Session::transaction(std::string_view name) {
    runtime::World& world = *targets_.world;
    if (std::exchange(transactionAborted_, false) && name != "txn_begin") {
        return toolError(kAborted);
    }
    Result<void> result;
    const std::uint64_t before = world.transactions();
    if (name == "txn_begin") {
        result = world.begin();
        if (result) { // A refused begin keeps the open transaction's budgets.
            transactionCommands_ = 0;
            transactionStart_ = std::chrono::steady_clock::now();
            if (targets_.editHook.onSceneChanged != nullptr) {
                transactionBefore_ = world.registry();
            } else {
                transactionBefore_.reset();
            }
        }
    } else if (name == "txn_commit") {
        if (world.transactionOpen() &&
            std::chrono::steady_clock::now() - transactionStart_ > policy_.maxTransactionTime) {
            return toolError("the transaction exceeded its time budget; roll it back");
        }
        result = commitWithHook("txn_commit");
    } else {
        result = world.rollback();
        if (result) {
            transactionBefore_.reset();
            transactionCommands_ = 0;
        }
    }
    if (!result) {
        return toolError(result.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_bool(doc.get(), root, "ok", true);
    yyjson_mut_obj_add_uint(doc.get(), root, "tick", world.tickIndex());
    // An empty transaction commits nothing and has no id to report.
    if (name == "txn_commit" && world.transactions() > before) {
        yyjson_mut_obj_add_uint(doc.get(), root, "transaction", world.transactions());
    }
    return toolResult(doc.get(), root);
}

} // namespace kagami::agent_mcp
