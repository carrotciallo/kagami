# RFC 0006 — Kagami Editor

Status: Proposed, 2026-12-26 · Design for Phase 12 ([roadmap.md](../roadmap.md)) · Decided by the owner: the
engine's own UI (D1, §5), the visual direction (D2, §6), and drawing on demand with a solid view (§3.8)

The owner asked on 2026-12-26 for a complete editor: the engine nears completion, and content is still made by
writing JSON, running generators or calling MCP tools. This replaces the non-goal of Charter §3 that kept a
standalone editor out of the early milestones. This RFC fixes what "complete" means, how the editor is built on
what exists, the order of the work and how each stage is checked.

## 1. Goal

One person makes a small game, from an empty project to a package that runs on another machine, without writing
JSON by hand or leaving the editor for anything but modeling, painting, sound recording and long scripts.

The proof is content that exists: the two levels of the diorama ([gameplay.md §11](../gameplay.md#11-the-gray-box-diorama-g7))
and one cabinet of Prism Atelier, rebuilt from their models, sounds and scripts.

| Area | In the editor |
| :--- | :--- |
| Project | Create, open, recent projects, settings, start scene, package |
| Scene | Viewport, outliner, inspector for every component and resource, gizmos, snapping, multi-selection, groups, prefabs |
| Assets | Browser with thumbnails, import by file drop, cook status and errors, import settings, find uses, replace |
| Look | Material assets, lights, sky, fog, camera and lens, exposure tools, comparison with the reference path tracer |
| Play | Play, pause, step and stop in the viewport; run the game's own program |
| Logic | Attach scripts, edit their state and messages, errors that lead to the line |
| Specialized | Animation graphs, sequences, UI documents, sound cues and music |
| Diagnostics | Console, frame and pass times, memory and streaming, colliders, contacts, navigation mesh, audio voices |
| Agents | An MCP client works in the open project, and its edits appear in the same history |

**Not in version 1**: modeling, sculpting and texture painting (Blender and others do that); node-based materials
(RFC 0003 §1 keeps shading models closed) and visual scripting; terrain tools; several people in one scene at the
same time; editor plug-ins; 2D scenes (engine v2).

## 2. What exists and what is missing

The editor is mostly a new face on finished parts. The scene schema has reflection, `World` applies typed
commands in transactions, the cooker and the exporter are libraries, and picking returns an entity.

These gaps were found in the code. Each blocks the editor, whatever GUI it gets:

| # | Gap | Consequence | Closed in |
| :--- | :--- | :--- | :--- |
| F1 | Every applied command raises `World::revision()`, and `FrameBuilder` resets all temporal history on any change of it (`engine/runtime/src/frame_builder.cpp`) | Dragging an object shows a noisy image until the button is released, and particles restart | ED0c (done: `FrameBuilder::keepHistory()`) |
| F2 | A frame fills its whole target (`FrameTarget::extent`) | The scene cannot be drawn into a part of the window | ED0c (done: `FrameTarget::viewport`) |
| F3 | `platform` has no clipboard, no cursor shapes but the arrow, and no file drop | No copy and paste, no resize cursors, no import by drop | ED0b (done: clipboard and cursors), ED0c (done: `FileDropEvent`) |
| F4 | `World` has rollback to one snapshot, no undo | A snapshot per edit would copy the registry and the physics state each time | ED1 (done: `editor::SceneDocument`, `runtime::EditScene`) |
| F5 | `writeSceneJson()` renumbers ids and writes every field | A small edit rewrites the file; diffs and merges become useless | ED1 (done: `editor::SceneDocument`) |
| F6 | `SpawnPrefab` creates plain entities, and entities have neither parent nor group | A changed prefab does not reach the scenes that use it; large scenes are a flat list | ED4 (done: `"groups"` and `"prefabs"` of a source scene, `runtime::parseSceneJson()`) |
| F7 | Scenes are not hot-reloaded ([data_model.md §5](../data_model.md#5-runtime-assets-and-hot-reload)) | An outside change to an open scene needs a restart | ED2 (done in the editor: it reads the file again, `SimulationLibrary::reload()`) |
| F8 | Materials exist only inside glTF files, procmesh recipes and overrides in metas | A material cannot be made, shared or assigned | ED5 (done: `*.material.json`, `MaterialOverride`) |
| F9 | Each game brings its own C++ program, about 2,100 lines in the diorama | A new project cannot be played before someone writes C++ | ED3 (done: `apps/player/`) |
| F10 | MCP serves only the client that started the program (stdio, [#476](https://github.com/carrotciallo/kagami/issues/476)) and cannot import assets ([#475](https://github.com/carrotciallo/kagami/issues/475)) | An agent cannot join a running editor | ED7 (done: `agent_mcp::LocalMcpServer`, `asset_import`) |
| F11 | Every frame renders the whole scene, also when nothing changed. A frame without the 3D passes (`FrameTarget::scene3d`) shows black, and the next one resets the histories | The GPU works at full load while the user reads a panel | ED0c (done: `SceneMode::ShowHeld`, `apps/editor/redraw.hpp`) |
| F12 | `DebugView` changes only the output pass; the rays of the lit image are traced in every view | No view is cheap enough to lay out a level on battery or beside another GPU job | ED1 (done: `shaders/solid.slang`) |

## 3. Architecture

### 3.1 Place in the repository

The editor is a program, so it lives in `apps/editor/` and needs no new engine layer:

| Target | Content | May use |
| :--- | :--- | :--- |
| `kagami_editor_core` | Project, scene documents, history, selection, cook service. No GUI, no GPU, so tests cover it on every CI machine | `runtime`, `kagami_cooker` |
| `kagami_widgets` (`apps/common/widgets/`) | Components and theme (§5.1), also for the debug panel of Mirror-0 | `render_2d` |
| `kagami_editor` | Window, panels, gizmos, viewport | the core, `kagami_widgets`, `renderer`, `render_2d`, `agent_mcp`, `kagami_exporter` |

The rule that the engine never links the cooker stays: only the program does. Shipping builds leave the editor
out, and gate G-strip checks for its symbols. What the engine lacks (F1–F3, F6–F12) is added in the module that
owns it, never worked around in the editor.

### 3.2 Two worlds

- The **edit world** shows the open scene. It does not tick. Animations, particles and sound can be previewed,
  which never changes the document.
- The **play world** is created from the document when the user presses Play and thrown away on Stop. Nothing that
  happens in it reaches the document. An entity changed during play can be taken over with an explicit command.

### 3.3 Documents and history

- A **scene document** holds the entities under permanent ids, in the order of the file, together with the fields
  the file states. Saving writes only these and the edited ones, in the same order. A file that is opened and
  saved without an edit stays the same byte for byte. The document keeps the text itself, with its spacing and its way
  to write numbers, and an edit rewrites the fields that it changes.
- An **edit** is a set of changes: the text of an entity, or of the resources, before and after. Creating and removing
  are changes from or to nothing. Undo puts `before` back, redo `after`. The history grows with the size of the edit
  and not of the scene (F4).
- A drag, a slider movement or a tool call of an agent is one edit with a name, an author and a time.
- The **edit world follows the document**. What differs between the two texts becomes one `EditScene` command, which
  changes all of it or nothing. It copies the registry but no physics state: 1.9 ms with 10,000 entities on the
  development machine. When the world refuses it, the edit fails as a whole and the reason is shown.
- A **journal beside the project** (in the state directory of the user, never in the source tree) records the
  edits since the last save. After a crash the editor offers to restore them.

GUI, MCP and importers all go through this one path. There is no second way to change a scene.

### 3.4 Viewport

- `FrameTarget` gets a rectangle for the scene (F2). The scene renders at the size of the viewport and is
  composited there. The GUI covers the window as `UIColorAndAlpha` (Charter §13, stages 7 and 8). The viewport
  therefore shows the real image, in HDR too, and the GUI stays at paper white.
- Moving an entity counts as motion and keeps history. Only edits that change the light everywhere, as sun,
  sky or a loaded level do, reset it, and exposure is kept (F1).
- Selection outline, light and camera icons, collider lines, grid and gizmos are drawn after the display transform,
  from the ids of the Visibility Buffer and its depth. They never enter lighting, history or captures.
- One viewport in version 1. The renderer keeps one set of histories; a second live view would double that memory.
  A camera preview renders on request.

### 3.5 Assets

- The source directory of the project is the truth. The browser shows source files with their metas, not cooked files.
- Import copies a file into the project and writes its meta with a new GUID. That is the editor's job: the cooker
  still never writes into the source tree.
- Cooking runs in the background on the job system, starts on changes and publishes at a frame boundary. A source
  that fails keeps its last good result and shows its error at the asset.
- Thumbnails come from the renderer while the editor is idle and are cached by content hash outside the project.

### 3.6 Play

- **In the viewport**: a generic host, taken from what the diorama and Mirror-0 share, runs levels, scripts, UI, audio
  and input from the `*.game.json` alone. The same host as a program, `kagami_player`, is what a project without
  C++ ships (F9).
- **The game's own program**: a project may name one. The editor starts it with the open scene and shows its log.
  Games with C++ parts, such as Prism Atelier, play this way.

### 3.7 Agents

An MCP client attaches to the running editor through a local socket, with a permission the user grants per session
(Charter §21.3). Its transactions become edits in the shared history, marked with its name, and can be undone like
any other. While a user drags, agent edits wait for the end of the drag. An agent cannot save, unless allowed to.

### 3.8 GPU load

The owner decided on 2026-12-26 that the editor must not keep the GPU busy without need. Two measures, in this order:

**Drawing on demand** (F11, ED0c). It costs no image quality, and the edit world stands still most of the time.

- The scene is rendered after a change: an edit, the camera, the size of the viewport, a streamed or cooked asset,
  a setting of the view. It goes on until the temporal histories have settled, then the viewport holds its last image.
  It takes 128 frames. In the garden scene of the diorama that image is within 0.08 % of the one after 1024 frames (RMS over 8×8
  blocks, relative to the mean luminance); 64 frames give 0.10 %, 256 give 0.07 %.
- While the image is held, a change of the GUI composites the panels and the overlays of §3.4 over it without any 3D pass.
  Without a change of the GUI the editor submits nothing.
- Holding is no reset: the next change continues from the histories and the exposure that are there (F1).
- Previews of animations, particles, water and sound (§3.2) and the play world render continuously. Each preview can be
  paused, and the tool bar shows that something keeps the viewport running.
- A window without focus renders at 15 frames per second at most, a hidden one not at all. The play world can be exempt.

**Solid view** (F12, ED1). One key changes between the lit and the solid view.

- It uses the Visibility Buffer and the material resolve of the lit image. One compute pass then shades the base color with a
  fixed light at the camera. It builds no acceleration structure and traces no ray, and radiance cache, denoiser and fog do
  not run. TAAU smooths its edges as it does those of the lit image.
- It is for placing things and laying out levels. Emitters show their color, transparent surfaces a fixed opacity, the
  background is the neutral gray of §6, and the exposure of the scene has no effect. A second mode colors by entity.
- Picking, outline, grid and gizmos are the same in both views, as they come from the same ids and depth.
- It is no lighting and never stands in for it (Charter §10.1). Only the user selects it; neither dynamic resolution, a missing
  capability nor a lack of memory does. The light meter, false color, thumbnails, captures of agents and comparisons always
  use the lit image. The play world is always lit. Shipping builds do not contain it.
- Going back to the lit view restarts the temporal histories.

Between the two, the lit view keeps its existing means: a lower internal resolution, a lower GI rate and a frame budget for
dynamic resolution, as settings of the viewport.

## 4. Stages

Each stage ends in something usable. **After ED3 the editor is good enough to make levels**, and Prism Atelier can
start to use it; later stages replace remaining hand work.

| Stage | Content | Done when |
| :--- | :--- | :--- |
| **ED0a — Trial of the look** | Outliner, inspector and menu from our own UI over Mirror-0 (§5.2) | The owner accepts look and feel. Chinese is composed in a field, panels keep paper white in HDR10, an idle panel records no new quads |
| **ED0b — Components** | The library of §5.1 without the specialized part, gallery, clipboard and cursors (F3); F3 panel of Mirror-0 rebuilt, Dear ImGui removed (§5.3) | Every component passes its picture and input tests in every state. No `imgui` is left in sources, pins and notices, except in finished history |
| **ED0c — Shell** | Scene rectangle, history kept on edits (F1, F2), file drop (F3), docked panels with saved layout, theme, fonts, commands and shortcuts, content scale, drawing on demand (F11) | The diorama garden runs in a docked viewport in SDR and HDR10. While an object is dragged, the image meets the limits of gate D-d ([rendering.md §6.3](../rendering.md#63-denoiser-gates)). Idle cost of the GUI ≤ 1 ms GPU and ≤ 2 ms CPU at 4K. A settled viewport is held (§3.8): without input no frame is submitted, and a hovered panel runs no 3D pass |
| **ED1 — Scene editing** | Documents and history (F4, F5), outliner with search, inspector generated from the schema, picking, multi-selection, move, rotate and scale gizmos with snapping, copy and paste, camera controls, recovery, solid view (F12) | Random edits, undone completely, give the first state bit for bit. Open and save changes no byte for every scene in the repository. A cabinet can be laid out from placed models. The solid view records no ray and no acceleration structure build, and its GPU time on the diorama garden at 4K is recorded beside that of the lit view |
| **ED2 — Assets** | Full view with floating tools (§6), browser, import, background cooking, scene reload (F7), thumbnails, import settings, procmesh editor, uses and missing references | A `.glb` dropped into the window stands in the scene without a restart. A broken file shows its error, and the last good version stays visible |
| **ED3 — Play and diagnostics** | Generic host and `kagami_player` (F9), play controls, running the own program, console, script errors with links to an external editor, hot reload of scripts, profiler, overlays for colliders, contacts and navigation | The diorama plays from `.game.json` alone and gives the state hashes of `playthrough.json`. The document is unchanged after Stop |
| **ED4 — Prefabs and groups** | Groups as part of the source, prefab instances with overrides that the cooker expands (F6), prefab editing, apply and revert | A changed prefab reaches every instance, and overrides stay. Cooked output of scenes without prefabs does not change |
| **ED5 — Look** | Material assets (F8) with a preview, editing of light, sky, fog and lens in physical units, false color and nits under the pointer, split view against the reference path tracer | A material made in the editor cooks to the same image as the same values from glTF. A change shows in the next frame |
| **ED6 — Specialized editors** | Animation graphs, sequences on a time line with curves, UI documents with preview per locale, sound cues and music | The diorama's graph, both sequences, both UI documents, cue and music open, change, save and play. Files that were not edited keep their bytes |
| **ED7 — Agents, packages, close** | MCP in the running editor (F10), agent edits in the history, package from the editor, project templates, English and Chinese interface, user guide | The goal of §1: both proofs rebuilt and packaged, and the owner accepts the editor after making a level |

ED0a to ED0c and ED1 come first and in this order. ED2 and ED3 may swap. ED4, ED5 and ED6 are independent of each other;
within ED6, sequences come first, since the game needs them most.

### 4.1 State and decisions

All stages are built (2026-12-29). What the owner has to judge is open: a level made in the editor, the cabinet of the
showcase game, and packages for Windows, which need a kit from MSVC. These choices were made on the way:

- **Selection** is drawn as oriented boxes, not as an outline from the Visibility Buffer. There is no selection by a frame, and the camera
  flies but does not orbit.
- **Journal**: only scenes have one. Other documents ask before they close, but a crash loses their unsaved edits.
- **Time line**: it has no zoom, and a key stays at least 0.01 s from its neighbors.
- **Audition** of sound cues and music plays the cooked version, so the last saved one.
- **Light meter**: it measures the real-time image, also over the reference side of a comparison.
- **Comparison**: the renderer has one set of histories, so the reference converges as a whole picture first and is then held beside
  the live one.
- **Agents**: the user gives each session one of three permissions. An edit by the user rolls back a transaction that an agent
  has not finished, since both change one document. `prefab_spawn` makes plain entities; only the user places instances.
- **Packages**: the editor packages games that run in `kagami_player`. One with its own program goes through CMake, which knows how
  to build it.

## 5. Decision D1 — GUI foundation

**The editor uses the engine's own UI** (owner, 2026-12-26). `render_2d` grows into a modern component library, and Dear ImGui
leaves the repository. The editor needs docked and floating panels, trees and tables with thousands of rows,
number fields that drag, color and curve editing, Chinese input, sharp text at any scale, and an HDR viewport in
the same window under native Wayland and Win32. No toolkit that was looked at gives all of this in our own frame.

### 5.1 What exists and what is added

`render_2d` and `runtime` already have paragraph layout with bidirectional text and fallback fonts, MSDF text, input methods with the
composed text in the field, a retained tree with flex layout, focus and navigation, clipping, lists that lay
out only visible rows, linear-light composition for SDR and HDR, and MCP tools that describe and activate nodes.

| Area | Added | Where |
| :--- | :--- | :--- |
| Drawing | Soft shadows, gradients, lines and curves, icons in one color, transitions that end and then cost nothing | `render_2d` |
| Interaction | Layers above the tree for popups and drags, hover, right and double click, pointer capture for any node, drag and drop, cursor shapes, shortcuts | `render_2d`, F3 in `platform` |
| Text editing | Selection, clipboard, undo in the field, several lines | `render_2d` |
| Components, basic | Button, icon button, segmented control, check box, tab, menu, context menu, select, tooltip, dialog, toast, scroll bar, search field, number field that drags | `apps/common/widgets/` |
| Components, data | Tree, table, property grid, slider, vector field, color picker, graph | `apps/common/widgets/` |
| Components, frame | Split panes, docking with saved layout, floating panels, tool bar, command palette | `apps/common/widgets/` |
| Specialized | Curve editor, time line, node graph view | `apps/editor/`, ED6 |

- **The border**: what a game UI can use too goes into `render_2d`. Components live in one small library of the apps, because Mirror-0
  and the editor both use them. No game links it.
- **One theme** holds the tokens of §6: colors, sizes, radii, shadows, durations. A component takes every value from it, so a
  change of the look is a change in one place.
- **States** are part of a component, not an afterthought: normal, hover, pressed, focused, disabled, invalid, and reduced motion.
- **Panels are built from data**: a panel describes its rows for the current state, and the library keeps nodes with the same key, so
  focus, scroll and transitions survive an update.
- A gallery page shows every component in every state at content scale 1 and 2. It is the picture test and the place to judge the look.

### 5.2 Trial first (ED0a)

An outliner, an inspector and a menu in the look of §6 stand over Mirror-0, with shadows, transitions, a number field that drags
and Chinese input. The owner judges whether it looks and feels modern enough. If yes, ED0b builds the rest. If no, the web components below get
a trial of their own; what `render_2d` gained stays useful for games.

### 5.3 Dear ImGui leaves

**Done on 2026-12-27.** Its only user was the debug panel of Mirror-0 (F3). ED0b rebuilt that panel with the components and removed, in
one change: `engine/render_2d/src/debug_overlay/`, `debug_overlay.hpp`, `shaders/` for its triangles, its test, the pin, its
license notice, and the mentions in README, Charter §14.4, `ui.md` §7 and `shipping.md`.

- The panel stays out of release builds behind the same option, `KAGAMI_DEBUG_OVERLAY`. Gate G-strip searches for a marker
  string of the panel and of the editor in place of `imgui`, and a test shows that it finds them.
- One thing is lost: a panel that works independently of our UI. When our UI itself is broken, the statistics are still there
  through the MCP tools and the performance report.

### 5.4 Looked at and not taken

Sources and documentation were read on 2026-12-26, nothing was built.

| Option | Why not |
| :--- | :--- |
| Dear ImGui, docking branch (MIT) | Shortest way to a tool, but not a modern component library. Shows no composed text without a patch |
| Web components: shadcn/ui and dockview in CEF, rendered off-screen into our frame | The widest choice of finished components and **the fallback**. About 250 MB packed, panels a frame or two behind the scene and reported at 60 Hz at most, a JavaScript toolchain. Chromium contains LGPL files, so it needs a decision of the owner on AGENTS.md §3.4. The DMA-BUF path works on RADV under Wayland according to a [public probe](https://github.com/BareNative/WebFront/pull/1026); NVIDIA needs an explicit wait ([CEF #4313](https://github.com/chromiumembedded/cef/issues/4313)) |
| GPUI with gpui-kit (Apache-2.0, Rust) | Owns the window and draws 8-bit SDR. The HDR scene would be a Wayland subsurface below it, and Windows needs a second solution |
| egui with egui_dock (MIT, Rust) | Draws in our frame, but looks much like ImGui and adds a second language |
| [MyGo](https://github.com/egoist/mygo) (MIT, Go) | Shows images of other renderers on macOS and Windows only, 8 bits there. Three months old, beta |
| Flutter embedder (BSD-3-Clause), Avalonia (MIT) | Second language and a large runtime; no docking in the first, no HDR found in the second |
| Qt, Slint, RmlUi | Qt is LGPL, Slint has no license that AGENTS.md §3.4 allows, RmlUi has no docking and would be a second game UI |

The core of §3 has no GUI, so this choice can be revised without losing it.

## 6. Decision D2 — Visual direction

The owner chose on 2026-12-26 from three mock-ups of one scene (*Darkroom*, *Optical bench*, *Atelier*): **the layout of
the Darkroom with the interaction of the Optical bench**.

- **Work view**: docked panels on all sides, dense, everything visible. The surroundings are neutral gray without any tint, since
  they must not shift the judgment of color, brightness and HDR.
- **Full view**: one key hides the panels and the scene fills the window. A tool bar, the play controls and an asset tray float over it,
  and a small inspector stands beside the selection with the fields that matter for the current tool. It moves
  out of the way of the selection and never covers it.
- Both views share document, selection, tool and shortcuts. Switching changes nothing but the panels, and the camera keeps
  what it shows in the middle.
- **Light meter**: a strip of gray steps under the viewport marks the luminance under the pointer in nits, and the exposure.
- **Helpers for light**: the selected mirror or lamp shows its light paths in the scene.

| Token | Value |
| :--- | :--- |
| Window, header, panel, section | `#161616`, `#1C1C1C`, `#242424`, `#2C2C2C` |
| Field | `#181818`, radius 3 |
| Text: primary, normal, secondary | `#EDEDED`, `#D6D6D6`, `#A4A4A4` |
| Accent (selection, active tool, meter), text on it | `#F0AD45`, `#1C1405` |
| Axes X, Y, Z | `#E5736D`, `#86C566`, `#719DF2` |
| Rows, text size, number size | 24 px, 12 px, 11 px; all times the content scale |
| Full view: panel radius, tool size | 12, 36 px |
| Fonts (OFL-1.1) | Noto Sans SC for text, Noto Sans Mono, whose zero is slashed, for numbers |

The work view comes with ED0c and ED1, the full view with ED2, because its tray needs the assets.

## 7. Verification

- **Core** (CPU, every CI run, also under ASan and UBSan): random edit sequences with undo and redo, byte-stable
  saving, recovery from a cut-off journal, agent and user edits in turns, import of broken files.
- **GUI**: recorded input drives the editor offscreen, and the test compares the resulting scene file. Pictures of
  each panel at content scale 1 and 2, in English and Chinese, go through the image and VLM gates of the roadmap.
- **GPU**: the touched cases under the validation passes of their risk tier (AGENTS.md §4.3), zero messages. The
  frame of a full-window scene without the editor must not get slower.
- **GPU load** (§3.8): a held image equals the last rendered one, also after the GUI over it changed. Each kind of change wakes the
  viewport, tested one by one, as a missed one leaves a stale image. The pass list shows what the solid view leaves out, and gate
  G-strip that shipping builds do not have it.
- **Use**: at the end of ED1, ED3 and ED7 the owner makes something real. What gets in the way becomes the first
  work of the next stage.

## 8. Dependencies

None are added, and Dear ImGui is gone (§5.3). A monospaced font under OFL-1.1 (§6) and icons need a source with a license that
AGENTS.md §3.4 allows, or are drawn for the editor. The gizmos are
written in the editor: they need `double` positions and orthographic views, and must draw in the HDR composite.
The animation graph view is our own as well (ED6).

## 9. Risks

| Risk | Answer |
| :--- | :--- |
| Our components stay rougher than a finished library | The trial ED0a comes before the bulk of the work, one theme, a gallery that the owner reviews, and the fallback of §5.4 |
| The editor delays the showcase game | It is not a condition of Phase 11. After ED3 the game may use it |
| Data loss | Byte-stable saving, atomic writes and recovery are part of ED1, before anyone depends on it |
| Scope | §1 lists what is out. A specialized editor enters only for a file format that the runtime already loads |
| Memory: scene, thumbnails, previews and the reference view share the 8 GB budget | Thumbnails and previews render one at a time and free their targets; ED5 measures the split view |
| Untested on physical Windows and NVIDIA | Same limits as the engine; listed as unverified until such a run |

## 10. Decisions

| # | Question | Answer |
| :--- | :--- | :--- |
| D1 | GUI foundation | The engine's own UI, grown into a component library; Dear ImGui is removed in ED0b (owner, 2026-12-26; §5) |
| D2 | Visual direction | Layout of the Darkroom, interaction of the Optical bench (owner, 2026-12-26; §6) |
| D3 | Place in the roadmap | Phase 12, may overlap Phase 11 and is no condition of it |
| D4 | Place in the repository | `apps/editor/`, no new layer (§3.1) |
| D5 | Scripts | An external editor for writing, links and hot reload in ours. No code editor in version 1 |
| D6 | Viewports | One live view in version 1 (§3.4) |
