// SPDX-License-Identifier: Apache-2.0
#pragma once

// The MCP tool catalog (docs/mcp.md §2). Struct-valued arguments use the schemas that
// tools/schemac generates from the component schema (generated/struct_schemas.hpp); a tool only
// declares its scalar envelope (ids, coordinates, options) beside its handler.

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/json.hpp>

#include <cstdint>
#include <span>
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
    ImportAsset,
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
    json::Doc schemaDoc;     ///< Parsed `inputSchema`, built once for call validation.
};

/// Structs with a `<key>_set` tool, in listing order (defined beside dispatch in tools_scene.cpp).
[[nodiscard]] std::span<const std::string_view> settableStructs() noexcept;
/// Every tool, in listing order (built once).
[[nodiscard]] const std::vector<Tool>& tools();
/// If a tool works on a world that ticks, and not on the scene that an editor shows.
[[nodiscard]] bool needsGame(Handler handler) noexcept;
/// The tool named `name` (dotted aliases accepted), or null.
[[nodiscard]] const Tool* findTool(std::string_view name);
/// Validates `args` against `tool`'s input schema (required keys, unknown keys, types, bounds).
[[nodiscard]] Result<void> validateArguments(const Tool& tool, const yyjson_val* args);

} // namespace kagami::agent_mcp
