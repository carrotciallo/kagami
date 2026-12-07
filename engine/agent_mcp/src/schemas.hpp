// SPDX-License-Identifier: Apache-2.0
#pragma once

// Hand-written MCP tool schemas (docs/prototype.md §6 shortcut until the Phase 5a generator).
// Tool names use underscores ("scene_describe") because common MCP clients restrict names to
// [A-Za-z0-9_-]; the dotted names of docs/prototype.md §3.4 are accepted as aliases.

#include <string_view>

namespace kagami::agent_mcp {

inline constexpr std::string_view kServerName = "kagami-mirror0";
inline constexpr std::string_view kProtocolVersion = "2025-06-18";

inline constexpr std::string_view kToolsJson = R"json([
{"name":"scene_describe",
 "description":"Entities with components, assets with bounds, camera, environment and units. Lengths in meters (double), rotations as unit quaternions [x,y,z,w], light intensities in the unit of their kind (directional lx, spot cd, rect nits). Right-handed, +Y up, -Z forward.",
 "inputSchema":{"type":"object","properties":{},"additionalProperties":false},
 "outputSchema":{"type":"object","required":["tick","transaction_open","units","camera","environment_nits","assets","entities"],
  "properties":{
   "tick":{"type":"integer"},"transaction_open":{"type":"boolean"},
   "units":{"type":"object"},
   "camera":{"type":"object","required":["position","rotation","forward","vertical_fov_deg","ev100"]},
   "environment_nits":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
   "assets":{"type":"array","items":{"type":"object","required":["name","bounds_min","bounds_max"]}},
   "entities":{"type":"array","items":{"type":"object","required":["id","name","position","rotation","scale"]}}}}},
{"name":"txn_begin","description":"Open a transaction. Edits apply live but simulation ticks pause until commit or rollback.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}},
{"name":"txn_commit","description":"Commit the open transaction; it is journaled at the current tick and resets temporal history.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}},
{"name":"txn_rollback","description":"Discard the open transaction and restore the scene exactly as it was at txn_begin.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}},
{"name":"entity_spawn","description":"Spawn an instance of a loaded asset (see scene_describe assets). Returns the new entity id.",
 "inputSchema":{"type":"object","required":["asset","position"],"additionalProperties":false,"properties":{
  "asset":{"type":"string"},"name":{"type":"string"},
  "position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3,"description":"Meters, absolute world space"},
  "rotation_deg":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3,"description":"[pitch about X, yaw about Y, roll about Z] in degrees, applied yaw * pitch * roll"},
  "rotation":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4,"description":"Unit quaternion [x,y,z,w]; alternative to rotation_deg"},
  "scale":{"type":"number","exclusiveMinimum":0}}}},
{"name":"entity_remove","description":"Remove an entity.","inputSchema":{"type":"object","required":["id"],"additionalProperties":false,"properties":{"id":{"type":"integer"}}}},
{"name":"entity_set_transform","description":"Set an entity's absolute transform; omitted fields keep their value.",
 "inputSchema":{"type":"object","required":["id"],"additionalProperties":false,"properties":{
  "id":{"type":"integer"},
  "position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
  "rotation_deg":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
  "rotation":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4},
  "scale":{"type":"number","exclusiveMinimum":0}}}},
{"name":"light_set","description":"Set a light's intensity (and optionally its linear Rec.2020 color). Units: directional lx; spot cd or lm (lm converted with the outer cone, point lights lm/4pi); rect nits.",
 "inputSchema":{"type":"object","required":["id","intensity","unit"],"additionalProperties":false,"properties":{
  "id":{"type":"integer"},"intensity":{"type":"number","minimum":0},
  "unit":{"type":"string","enum":["lx","cd","lm","nits"]},
  "color":{"type":"array","items":{"type":"number","minimum":0},"minItems":3,"maxItems":3}}}},
{"name":"view_set_camera","description":"Set the camera. Orientation from look_at (a world point), rotation_deg or rotation; exposure as EV100.",
 "inputSchema":{"type":"object","additionalProperties":false,"properties":{
  "position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
  "look_at":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
  "rotation_deg":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
  "rotation":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4},
  "vertical_fov_deg":{"type":"number","exclusiveMinimum":0,"exclusiveMaximum":180},
  "ev100":{"type":"number"}}}},
{"name":"view_capture","description":"Render the view. Returns an SDR PNG, a false-color luminance PNG (bands relative to the camera exposure) and scene luminance percentiles in nits. accumulate_frames > 1 averages that many frames (1/N, simulation paused); p99_relative above 32 flags over-driven highlights. max is informational only.",
 "inputSchema":{"type":"object","additionalProperties":false,"properties":{
  "accumulate_frames":{"type":"integer","minimum":1,"maximum":4096},
  "width":{"type":"integer","minimum":16,"maximum":3840},
  "height":{"type":"integer","minimum":16,"maximum":2160}}}},
{"name":"view_pick","description":"Pick at normalized view coordinates (u right, v down, both in [0,1]). Returns entity id, material id and the absolute world position in meters.",
 "inputSchema":{"type":"object","required":["u","v"],"additionalProperties":false,"properties":{
  "u":{"type":"number","minimum":0,"maximum":1},"v":{"type":"number","minimum":0,"maximum":1}}}}
])json";

} // namespace kagami::agent_mcp
