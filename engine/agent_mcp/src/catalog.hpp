// SPDX-License-Identifier: Apache-2.0
#pragma once

// The MCP tool catalog (docs/mcp.md §2). Struct-valued arguments use the schemas that
// tools/schemac generates from the component schema (generated/struct_schemas.hpp); a tool only
// declares its scalar envelope (ids, coordinates, options) beside its handler.

#include <kagami/agent_mcp/session.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

inline constexpr std::string_view kServerName = "kagami";
inline constexpr std::string_view kProtocolVersion = "2025-06-18";

enum class Handler : std::uint8_t {
    Describe,
    GetEntity,
    TxnBegin,
    TxnCommit,
    TxnRollback,
    Spawn,
    Remove,
    SetStruct,
    LookAt,
    SaveScene,
    PlaceOn,
    PlaceNextTo,
    PlaceRow,
    Raycast,
    Sweep,
    Overlap,
    FindPath,
    Contacts,
    AudioVoices,
    RenderSettings,
    Capture,
    Pick,
    LoadScript,
    ScriptErrors,
    SpawnPrefab,
    LoadLevel,
    Animate,
    PlayMusic,
    SendMessage,
    Step,
    DescribeUi,
    ActivateUi,
};

struct Tool {
    std::string name;
    Capability capability = Capability::Perception;
    Handler handler = Handler::Describe;
    std::string_view structName; ///< SetStruct: the component or resource it sets.
    std::string description;
    std::string inputSchema; ///< Complete JSON Schema text.
};

/// Every tool, in listing order (built once).
[[nodiscard]] const std::vector<Tool>& tools();
/// The tool named `name` (dotted aliases accepted), or null.
[[nodiscard]] const Tool* findTool(std::string_view name);

} // namespace kagami::agent_mcp
