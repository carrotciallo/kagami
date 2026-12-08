# MCP control plane

`engine/agent_mcp` (Charter §21) lets an agent inspect and edit a running `runtime::World`
over the Model Context Protocol. This document describes the v1 surface shipped in Phase 6.

## 1. Transport and sessions

- JSON-RPC 2.0, protocol version `2025-06-18`, server name `kagami`. Only stdio is
  implemented: `apps/mirror0 --mcp` reads messages from stdin and writes responses to stdout, and
  logs go to stderr. No network listener exists (Charter §21.3).
- The host queues messages and applies them at frame boundaries, so every edit lands between
  simulation ticks.
- `agent_mcp::Session(targets, Policy)` serves one client. `Policy` fixes the session's
  capabilities and limits:

| Field | Default | Meaning |
| :--- | :--- | :--- |
| `perception` | on | Read-only tools |
| `sceneEdit` | on | Tools that apply `World` commands or transactions |
| `assetWrite` | off | Tools that write files (`scene_save`) |
| `maxTransactionCommands` | 256 | Commands in one transaction |
| `maxTransactionTime` | 300 s | Wall time from `txn_begin`; later edits and the commit are refused |
| `maxMessageBytes` | 64 KiB | Size of one JSON-RPC message, and of one tool's arguments |
| `projectRoot` | empty | Root for relative `scene_save` paths |

`tools/list` shows only the tools the policy allows, and `tools/call` refuses any other tool with
the missing capability named. Mirror-0 runs with the default policy.

## 2. Tool catalog

`src/catalog.cpp` holds every tool in one table: its capability, handler, description and input
schema. The schemas embed the struct schemas that `tools/schemac` generates from
`engine/runtime/schema/components.json` (`src/generated/struct_schemas.hpp`), so no struct is
described by hand. Dotted names (`txn.begin`) are accepted as aliases of the underscore names.

| Tool | Capability | Purpose |
| :--- | :--- | :--- |
| `scene_describe`, `entity_get` | Perception | Entities in scene-file form, assets with bounds, camera, environment, world bounds |
| `txn_begin`, `txn_commit`, `txn_rollback` | SceneEdit | Transactions (§5) |
| `entity_spawn`, `entity_remove` | SceneEdit | Spawn from scene-file components (`Transform`, `Light`, `Spin`, `RigidBody`, `Character`, `Script`, `ScriptState`) and an optional asset |
| `transform_set`, `light_set`, `rigid_body_set`, `character_input_set`, `camera_set` | SceneEdit | Generated from the schema: overwrite only the given fields of `value`, keep the rest |
| `camera_look_at` | SceneEdit | Aim the camera at a point |
| `layout_place_on`, `layout_next_to`, `layout_row` | SceneEdit | Semantic layout (§3) |
| `query_raycast`, `query_overlap` | Perception | Physics queries over the current bodies |
| `view_capture`, `view_pick` | Perception | Rendered views with luminance telemetry, and picks at absolute `double` positions |
| `script_load` | SceneEdit | Load, hot-reload or unload a Luau script (data_model.md §7) |
| `script_errors` | Perception | Recent script failures |
| `scene_save` | AssetWrite | Write the scene as source JSON (§4) |

Lengths are meters, rotations are unit quaternions `[x, y, z, w]`, and light intensities use the
unit of their kind: lx for directional lights, cd for spot lights, nits for rect lights.

## 3. Semantic layout

The layout tools place an entity by its extent and validate the result with Tier 1 physics
queries (`World::castRay`, `World::overlapBox`) before applying it:

- **Extent.** The extent of a `RigidBody` is its shape; `Transform.scale` does not apply. A
  `Model` without a body uses its asset bounds times `scale`.
- **Resting.** To rest an entity, cast a ray down from above the entity's top. The ray ignores the
  entity itself. The entity's bottom is then put 1 mm above the hit.
- **Penetration check.** The tool rejects any placement whose box penetrates another body by
  more than 5 mm, and names the bodies it would penetrate.
- **`layout_next_to`.** Puts the entity beside an anchor along `±x` or `±z` with a gap, then rests
  it.
- **`layout_row`.** Rests the entities along a horizontal direction at a center spacing. It fails
  before moving anything when the spacing is below what neighbors need along the row. Otherwise
  it runs in the caller's transaction or in a private one, so all of the entities move or none do.

## 4. Input hardening

- **Size and shape.** Messages and arguments over `maxMessageBytes` are rejected, and arguments
  must be a JSON object.
- **Shell-like text.** Any string, keys included and at any depth, is rejected if it holds a
  control character or one of `` ` $ ; | & < > \ ``. No tool passes text to a shell; the check
  rejects confused or injected input early. The only exemption is the `source` argument of
  `script_load`, because Luau source holds newlines and comparisons. Source reaches only the
  sandboxed Luau compiler.
- **File writes.** `scene_save` writes only `.json` paths made of `[A-Za-z0-9._/-]` and without
  `..`. A relative path resolves against `projectRoot`; an absolute path must lie under
  `/tmp/kagami-<name>/`. The parent directory must exist and must still lie inside its root after
  symbolic links are resolved. The target itself must not be a symbolic link.

`tests/agent_mcp/tools_test.cpp` covers these rules.

## 5. Transactions and journal

Edits outside a transaction apply immediately, each as its own journaled transaction.

Inside `txn_begin` … `txn_commit`:

- Edits apply live and show in the next frames, but simulation ticks pause.
- The commit journals every command at the current tick under one transaction id.
- `txn_rollback` restores the begin snapshot exactly. The snapshot includes the registry, the
  loaded scripts and the physics state.

The journal (`World::journal()`) records the tick, transaction id and command of every committed
edit. That is enough to replay a session (data_model.md §6).

## 6. Perception

`view_capture` renders the current view and returns:

- an SDR PNG;
- a false-color luminance PNG, banded relative to the camera exposure;
- scene-luminance percentiles in nits.

`accumulate_frames > 1` averages frames while the simulation is paused. `p99_relative` above 32
flags over-driven highlights, such as an emissive far too bright for the exposure.

`view_pick` returns the entity id, the material id and the absolute world position at normalized
view coordinates.
