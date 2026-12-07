// SPDX-License-Identifier: Apache-2.0
// JSON-RPC 2.0 / MCP protocol layer: initialize, ping, tools/list and tools/call.
#include "json.hpp"
#include "schemas.hpp"

#include <kagami/agent_mcp/session.hpp>

#include <cstdlib>
#include <string>

namespace kagami::agent_mcp {
namespace {

constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;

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

/// Copies a JSON text into `doc` as a mutable value (nullptr if it does not parse).
[[nodiscard]] yyjson_mut_val* embed(yyjson_mut_doc* doc, std::string_view text) {
    const json::Doc parsed = json::parse(text);
    return parsed ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed.get())) : nullptr;
}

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
    yyjson_mut_obj_add_str(doc, info, "version", "0.4.0");
    yyjson_mut_obj_add_val(doc, result, "serverInfo", info);
    yyjson_mut_obj_add_str(doc, result, "instructions",
                           "Kagami Mirror-0 scene. Call scene_describe first. Edits apply at frame "
                           "boundaries; group related edits in txn_begin/txn_commit and use "
                           "view_capture telemetry (p99_relative) to judge exposure.");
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
        if (yyjson_mut_val* structured = embed(doc, output.json); yyjson_mut_is_obj(structured)) {
            yyjson_mut_obj_add_val(doc, result, "structuredContent", structured);
        }
    }
    yyjson_mut_obj_add_bool(doc, result, "isError", output.isError);
    return reply.result(result);
}

} // namespace

std::optional<std::string> Session::handle(std::string_view message) {
    const json::Doc parsed = json::parse(message);
    if (!parsed) {
        return Reply(nullptr).error(kParseError, "parse error");
    }
    const yyjson_val* root = yyjson_doc_get_root(parsed.get());
    yyjson_val* id = yyjson_obj_get(root, "id");
    const auto method = json::string(root, "method");
    if (!yyjson_is_obj(root) || !method) {
        // Responses to server requests are never expected; anything else is malformed.
        return id != nullptr ? std::optional(Reply(id).error(kInvalidRequest, "invalid request"))
                             : std::nullopt;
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
                               embed(reply.doc.get(), kToolsJson));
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
            std::size_t length = 0;
            char* raw = yyjson_val_write(arguments, YYJSON_WRITE_NOFLAG, &length);
            if (raw == nullptr) {
                return reply.error(kInvalidParams, "unserializable arguments");
            }
            argumentsJson.assign(raw, length);
            std::free(raw); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory):
                            // yyjson allocates with malloc.
        }
        return callResult(reply, callTool(*name, argumentsJson));
    }
    return reply.error(kMethodNotFound, "method not found");
}

} // namespace kagami::agent_mcp
