// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared pieces of the tool implementations (tools_scene.cpp, tools_view.cpp).

#include "json.hpp"

#include <kagami/agent_mcp/session.hpp>

#include <string>

namespace kagami::agent_mcp {

/// Parsed arguments of one tools/call; `args` is always a JSON object.
struct Session::ToolCall {
    yyjson_val* args = nullptr;
};

[[nodiscard]] inline ToolOutput toolError(std::string_view message) {
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "error", message.data(), message.size());
    return ToolOutput{.json = json::write(doc.get(), root), .isError = true};
}

[[nodiscard]] inline ToolOutput toolResult(yyjson_mut_doc* doc, yyjson_mut_val* root) {
    return ToolOutput{.json = json::write(doc, root)};
}

} // namespace kagami::agent_mcp
