# MCP control plane

`engine/agent_mcp` (Charter §21) lets an agent inspect and edit a running `runtime::World`
over the Model Context Protocol. This document describes the v1 surface shipped in Phase 6, and how
an agent joins the editor (§1.1, Phase 12).

## 1. Transport and sessions

- JSON-RPC 2.0, protocol version `2025-06-18`, server name `kagami`. `apps/mirror0 --mcp` reads
  messages from stdin and writes responses to stdout, and logs go to stderr. The editor listens on a
  local socket (§1.1). No network listener exists (Charter §21.3).
- The host queues messages and applies them at frame boundaries, so every edit lands between
  simulation ticks.
- `agent_mcp::Session(targets, Policy)` serves one client. `Policy` fixes the session's
  capabilities and limits:

| Field | Default | Meaning |
| :--- | :--- | :--- |
| `perception` | on | Read-only tools |
| `sceneEdit` | on | Tools that apply `World` commands or transactions |
| `assetWrite` | off | Tools that write files (`scene_save`, `asset_import`) |
| `maxTransactionCommands` | 256 | Commands in one transaction |
| `maxTransactionTime` | 300 s | Wall time from `txn_begin`; later edits and the commit are refused |
| `maxMessageBytes` | 64 KiB | Size of one JSON-RPC message, and of one tool's arguments |
| `projectRoot` | empty | Root for relative `scene_save` paths and for `asset_import` |

`tools/list` shows only the tools the policy allows, and `tools/call` refuses any other tool with
the missing capability named. Mirror-0 runs with the default policy; `--project DIR` turns on
`assetWrite` and makes the existing directory `DIR` the `projectRoot`. When `DIR` is a source
directory of `kagami_cook`, a scene saved there as `<name>.scene.json` can be cooked and loaded
with `--scene <name>`. The cooker skips a new scene until it has a sidecar
`<name>.scene.json.meta.json` with a GUID ([data_model.md §4](./data_model.md)), which
`scene_save` does not write; saving over a scene that has one needs nothing more.

### 1.1 Joining the editor

`kagami_editor` binds an `agent_mcp::LocalMcpServer` for the project that it has open: a Unix socket in the
cache directory of the user, a named pipe on Windows. `kagami_editor --agent [--project PATH] [--user-dir DIR]`
relays stdio to it, so any MCP client can start it as a server ([editor.md §10](./editor.md#10-agents)).

- **Permission**: a client waits until the user approves it, and gets a `Policy` of its own. It can be changed or
  withdrawn at any time. Closing the connection, or a permission that no longer allows edits, rolls back an open transaction.
- **Turns**: the server runs messages at frame boundaries. Edits wait while the user drags, and while another client has a
  transaction open. When the user edits the scene, `abortTransaction()` rolls back the open one, and later edits of
  that client fail until it begins, commits or rolls back.
- **Edits** go through `SessionTargets`: with an edit hook the session is *editing*. Each edit or committed
  transaction reaches the document as one step of its history with the name of the client, and the journal of the world stays
  empty. Tools that need a running game are not offered.
- **`scene_save`** calls the save hook, takes no path and writes the open document. **`asset_import`** calls the import hook. Without
  that hook, as in Mirror-0, it fails.

## 2. Tool catalog

`src/catalog.cpp` holds every tool in one table: its capability, handler, description and input
schema. The schemas embed the struct schemas that `tools/schemac` generates from
`engine/runtime/schema/components.json` (`src/generated/struct_schemas.hpp`), so no struct is
described by hand. Dotted names (`txn.begin`) are accepted as aliases of the underscore names.

| Tool | Capability | Purpose |
| :--- | :--- | :--- |
| `scene_describe`, `entity_get` | Perception | Entities in scene-file form, assets with bounds, clips and IK chains, cooked sounds, sound cues, music, prefabs, animation graphs, sequences and scripts, camera, environment, world bounds |
| `txn_begin`, `txn_commit`, `txn_rollback` | SceneEdit | Transactions (§5) |
| `entity_spawn`, `entity_remove` | SceneEdit | Spawn from scene-file components (`Transform`, `Light`, `Spin`, `RigidBody`, `Character`, `Joint`, `Script`, `ScriptState`, `ParticleEmitter`, `Decal`, `Mirror`, `FogVolume`, `Flurry`, `Animator`, `AnimationGraph`, `IkTarget`, `FootIk`, `VirtualCamera`, `CameraRig`, `Sequence`, `NavBlocker`, `NavAgent`, `AudioSource`, `Persistent`) and an optional asset; `joint_frame` places a joint by a world-space anchor |
| `prefab_spawn` | SceneEdit | Create the entities of a cooked prefab at a place ([gameplay.md §4](./gameplay.md#4-prefabs-removal-and-teleports-g0)) |
| `level_load` | SceneEdit | Replace the world by a cooked scene, but for the entities in `keep` ([gameplay.md §5](./gameplay.md#5-levels-and-saved-state-g1)) |
| `animate` | SceneEdit | Give an entity an animation graph, set its parameters by name or enter a state ([gameplay.md §6.2](./gameplay.md#62-animation-graphs)) |
| `music_play` | SceneEdit | Start music, change its state at the next bar line, or end it ([gameplay.md §8.3](./gameplay.md#83-music)) |
| `transform_set`, `light_set`, `rigid_body_set`, `character_set`, `character_input_set`, `joint_set`, `animator_set`, `ik_target_set`, `foot_ik_set`, `virtual_camera_set`, `camera_rig_set`, `sequence_set`, `audio_source_set`, `audio_mix_set`, `navigation_set`, `nav_blocker_set`, `nav_agent_set`, `camera_set` | SceneEdit | Generated from the schema: overwrite only the given fields of `value`, keep the rest. `animator_set`, `ik_target_set`, `foot_ik_set`, `virtual_camera_set`, `camera_rig_set`, `sequence_set`, `nav_blocker_set`, `nav_agent_set` and `audio_source_set` add the component when the entity has none; clips, IK chains, sounds and sequences must exist |
| `camera_look_at` | SceneEdit | Aim the camera at a point; an active `VirtualCamera` overrides this and `camera_set` in the next tick |
| `layout_place_on`, `layout_next_to`, `layout_row` | SceneEdit | Semantic layout (§3) |
| `query_raycast`, `query_sweep`, `query_overlap` | Perception | Physics queries over the current bodies, with a filter for groups, sensors, characters and ignored entities ([physics.md §7](./physics.md#7-queries-and-bindings)) |
| `query_path` | Perception | The path between two points on the navigation mesh of the current scene, its length, and whether it reaches the goal ([gameplay.md §9.1](./gameplay.md#91-navigation-g6)) |
| `physics_contacts` | Perception | Contact events of the last tick, of one entity or all |
| `audio_voices` | Perception | The sounds heard in the last frame: source, bus, gain, loudness, offset from the listener, and what occlusion and the room make of them ([audio.md §6](./audio.md#6-runtime-scripting-and-mcp-p2)) |
| `render_settings` | SceneEdit | The graphics settings of the session, no part of the scene: `quality`, `render_scale` (0 holds the frame rate) and `frame_rate` ([shipping.md §3](./shipping.md#3-settings-e1)). Captures and the window of the viewer follow them |
| `view_capture`, `view_pick` | Perception | Rendered views with luminance telemetry, and picks at absolute `double` positions |
| `script_load` | SceneEdit | Load, hot-reload or unload a Luau script (data_model.md §7) |
| `script_send` | SceneEdit | Send a message to the script of an entity, now or after a delay ([gameplay.md §3](./gameplay.md#3-events-and-timers-g0)) |
| `ui_describe` | Perception | The live UI: nodes with kind, text, value, visibility and rectangle ([ui.md](./ui.md) §6.6) |
| `ui_activate` | SceneEdit | Press a visible button, toggle or text field by node id; applies at the next tick; refused inside a transaction |
| `script_errors` | Perception | Recent script failures |
| `sim_step` | SceneEdit | Run 1-600 ticks now, for hosts that do not advance the simulation themselves (the offscreen viewer). On physics failure the tool returns an error with the current `tick` and `ticks_done` including the failing tick. The next call steps again, so fix the scene first. |
| `asset_import` | AssetWrite | Copy a file into the project and write its meta with a new GUID; returns the GUID. Only in the editor, which cooks it in the background |
| `scene_save` | AssetWrite | Write the scene as source JSON (§4). In the editor, save the open scene |

Lengths are meters, rotations are unit quaternions `[x, y, z, w]`, and light intensities use the
unit of their kind: lx for directional lights, cd for spot lights, nits for rect lights.

## 3. Semantic layout

The layout tools place an entity by its extent and validate the result with Tier 1 physics
queries (`castRay`, `overlapShape`; characters do not count, since they move) before applying it:

- **Extent.** The extent of a `RigidBody` is its shape; `Transform.scale` does not apply. A
  `Model` without a body uses its asset bounds times `scale`. Spheres and capsules keep tight
  bounds under any rotation.
- **Resting.** To rest an entity, cast a ray down from above the entity's top, through the
  middle of its bounds. The ray ignores the entity itself. The entity's bottom is then put 1 mm
  above the hit.
- **Penetration check.** The tool rejects any placement whose box penetrates another body by
  more than 5 mm, and names the bodies it would penetrate. Spheres and capsules are checked as
  their axis-aligned bounds, so they may be refused close to an edge they would clear.
- **`layout_next_to`.** Puts the entity beside an anchor along `±x` or `±z` with a gap, then rests
  it.
- **`layout_row`.** Rests distinct entities along a horizontal direction at a center spacing.
  Members ignore one another wherever they are, so entities spawned on one spot line up cleanly.
  It fails before moving anything when the spacing is below what neighbors need along the row,
  or when any member has no support or would penetrate a body. All placements are computed
  first and then applied in the caller's transaction or a private one. The time budget is
  checked once before the first move: a private transaction ends within the call, and an expired
  caller transaction refuses the whole row.
- **Body and mesh origins.** The shape of a `RigidBody` is centered at `offset` in the entity
  frame, by default on the entity origin. For a mesh whose origin is not at its center, set
  `offset` to the center of the asset bounds times `Transform.scale`, which does not apply to
  the body. For a plinth with its origin at the base, that is half its height along `+Y`.
  Otherwise the mesh sits above its body once the body is rested, and whatever is rested on
  the body is hidden inside the mesh.

## 4. Input hardening

- **Size and shape.** Messages and arguments over `maxMessageBytes` are rejected, and arguments
  must be a JSON object. The stdio reader keeps at most `maxMessageBytes + 1` bytes of a line and
  256 queued lines; beyond that it stops reading until the host drains the queue.
- **Numbers.** Values that overflow their float or integer field are rejected, and queries
  refuse degenerate rotations, extents and directions.
- **Text.** Argument strings are ordinary text: no tool passes them to a shell, so characters
  such as `;`, `|`, `>`, `$` and backslashes are accepted wherever the field's own rule allows
  them. Earlier revisions scanned every argument string for shell metacharacters and rejected the
  whole call; that protected nothing (the text never reached a shell) and refused names, labels
  and Luau source that a scene legitimately contains.
- **Fixed-size text.** `Name` components (at most 63 bytes) and reflection `String64` fields are
  NUL-padded and read back with `strnlen`, so an embedded NUL would silently truncate the value.
  Entity creation, the scene reader and the Luau field reader reject embedded NUL before storing
  the value. The Luau writable-component list is unchanged. Script names keep their own rule,
  `[A-Za-z0-9_.-]{1,63}`.
- **File writes.** Outside the editor, `scene_save` writes only `.json` paths made of `[A-Za-z0-9._/-]` and without
  `..`. A relative path resolves against `projectRoot`; an absolute path must lie under
  `/tmp/kagami-<name>/`, and that directory must be a real directory in `/tmp`, not a link. The
  parent directory must exist and must still lie inside its root after symbolic links are
  resolved. The target must be absent or a regular file. The scene is written to a new file
  beside it and renamed over it, so a link or FIFO planted in between is replaced, never
  followed.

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
- a false-color luminance PNG and a `false_color_legend` with the fraction of pixels in each
  band, relative to the capture exposure;
- scene-luminance percentiles in nits, and `non_finite_pixels`, the count of +Inf or NaN
  pixels. Those rank above every finite pixel, as false color paints them over-driven.

The default, `accumulate_frames` 1, is the real-time image players see. `accumulate_frames > 1`
averages frames of the reference path tracer (rendering.md §3.3) while the simulation is paused,
with no denoiser. That is ground truth, but it stays grainy below about 256 frames: a 2-frame
capture of dense geometry shows pixel-scale black speckle that the real-time image does not have
(#216). Judge image quality from the default or from 256 frames or more. `p99_relative` above 32
sets the `overdriven` flag. A small highlight can register in the over-driven band's fraction
while leaving the p99 flag off.

`scene_describe.light_sources` lists analytic emitters with a `Transform` and a finite emitting
surface, including those outside the current view. Each entry gives the entity ID, nominal
`luminance_nits` and `luminance_relative` using the authored camera EV100. Spot and point lights
with a nonzero radius use their spherical surface luminance, and directional disks use the equivalent
uniform disk luminance. Delta lights and emissive materials have no entry in this list.

`view_pick` returns the entity id, the material id and the absolute world position at normalized
view coordinates.
