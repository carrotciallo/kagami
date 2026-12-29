# Kagami Editor — User Guide

`kagami_editor` makes a game from models, sounds and scripts: lay out scenes, set light and materials, play,
and write packages. The design is in [RFC 0006](./rfc/0006-editor.md), how it uses the UI in [ui.md §6.7](./ui.md#67-editor-phase-12).

## 1. Start

```bash
cmake --build build/dev --target kagami_editor
build/dev/apps/kagami_editor                               # the last project; at first, the diorama
build/dev/apps/kagami_editor --project ~/games/my_game     # a project of your own
```

| Option | Meaning |
| :--- | :--- |
| `--project PATH` | The directory of a project, or its `*.game.json` |
| `--scene NAME` | The scene to open first; without it, the start scene of the game |
| `--cooked DIR` | Where the cooked output goes; by default the cache directory of the user |
| `--search-path DIR` | A place for sources that metas name and the project lacks; repeatable |
| `--players DIR` | Where the player kits for packages are (§9) |
| `--hdr` | HDR10 output |
| `--user-dir DIR` | Layout, journal and caches go here |
| `--validation off\|core\|sync\|gpuav` | Vulkan validation layers |
| `--agent` | No window: joins an MCP client to the running editor (§10) |

The interface is Chinese when the locale is, English otherwise. Ctrl+Shift+P opens the command palette, which finds every
command by name and shows its shortcut.

## 2. Projects

A project is a directory with a `*.game.json` and its sources. *File > New project* makes one in an empty directory:

| Template | Content |
| :--- | :--- |
| Empty project | A camera, a sun and a sky |
| Lit room | A closed room with a lamp |
| Diorama starter | A small stage of blocks under a sky |

*File > Project settings* opens the `*.game.json`: title, id, version, start scene, fonts, the UI documents for the HUD and the
menu, and the actions with their keys. [shipping.md §7](./shipping.md#7-export-e4) describes the fields.

The editor cooks in the background, whenever a file of the project changes. Cooked output and pictures stay outside the project.

## 3. Views and panels

F4 changes between the **work view**, with docked panels, and the **full view**, where the scene fills the window and tools float over
it. Panels move by their tabs, and *Reset the panels* brings the first layout back.

| Shortcut | Panel | Content |
| :--- | :--- | :--- |
| Ctrl+1 | Outliner | Entities, groups and prefab instances; Ctrl+F searches |
| Ctrl+2 | Inspector | All components and fields of the selection |
| Ctrl+3 | Assets | The files of the project (§5) |
| Ctrl+4 | Console | Messages of the editor, the cooker, scripts and agents |
| Ctrl+5 | Profiler | Frame times and GPU passes |
| Ctrl+6 | Document | The open asset file (§7) |
| Ctrl+7 | Agents | Who is joined and what they may do (§10) |

**Camera**: hold the right mouse button over the scene to look around, W/A/S/D/Q/E to move, Shift for speed. F frames the selection,
R returns to the camera of the scene, and *Move the scene camera here* puts that camera where the view is. The wheel changes the
exposure of the view, which is no part of the scene.

**Image**: V changes between the real light and the solid view, which costs little GPU time and is for laying things out. *Color by
entity* and *False color* are in the same menu. The meter under the scene shows the luminance under the pointer in nits.
*Compare with the reference* renders the scene with the reference path tracer: first the whole picture while it
converges, then both sides with a border that you drag. G shows the grid, H the icons and light paths; colliders and the
navigation mesh are in *Show*.

The scene renders after a change and holds its image once it has settled. An idle editor uses no GPU.

## 4. Scenes

- **Select** with a click in the scene or the outliner; Ctrl and Shift select several.
- **Move, rotate, scale** with 1, 2 and 3 and the handles in the scene. X changes between the axes of the world and of the entity,
  N turns snapping on.
- **Fields**: drag a number sideways, with Shift for a tenth and Ctrl for ten times the speed, or click to type. With several
  entities selected, a typed value goes to all, and a drag moves each by the same amount.
- **Create** has empty entities, lights and the sun. Drag a model, a sound or a prefab from the assets into the scene to place it.
- **Undo** with Ctrl+Z, redo with Ctrl+Shift+Z. A drag is one step.
- **Save** with Ctrl+S. Only what you changed differs in the file. After a crash the editor offers to restore the unsaved edits of
  the scene. Other open files have no such journal: save them often.
- When another program changes the file, the editor loads it, unless there are unsaved edits. Then it says so and asks when you save.

**Groups** (Ctrl+G, Ctrl+Shift+G) order the outliner and are not in the finished game.

**Prefabs**: *Make a prefab* turns the selection into a scene file of its own and puts an instance in its place. Changes to the
prefab reach every instance; a field that you change on an instance stays as an override. *Apply overrides to the prefab* and
*Revert overrides* move them back or drop them. *Apply* writes the file of the prefab at once; Undo restores that file too, unless
something else has changed it since.

## 5. Assets

- **Import** by dropping files into the window. The editor copies them into the project and writes a `.meta.json` with a new GUID. Keep both
  under version control.
- A file that does not cook shows its error. The last good version stays in the scene.
- *Import settings* of a file are its meta: texture role, collision, sound format and so on ([data_model.md §4](./data_model.md#4-cooker-toolscooker-and-manifest)).
- The panel lists where an asset is used, and finds references to assets that are gone.

## 6. Light and materials

The first row of the outliner, *Scene*, holds sky, fog, exposure and the lens, in physical units. The light meter and false color
help to set them.

*New material* in the assets makes a `*.material.json`. Drop it onto a model to use it; this adds a `MaterialOverride`
for one part or all. While the material is open, each change shows in the next frame.

## 7. Documents

*Open*, below the list of assets or in the menu of a right click, shows an asset file in the document panel, with a form made from its format, and undo and saving of its own.

| File | View |
| :--- | :--- |
| Sequence | Time line with tracks and keys. The scrubber moves the scene without changing it |
| Animation graph | States and transitions as a graph |
| UI document | Shown over the scene, in each of its languages |
| Sound cue, music | Played with the button in the panel, as they were last saved |
| Procedural mesh, material, physics material, metas, game file | Form |

Keys stay between their neighbors, at least 0.01 s apart. The time line has no zoom.

## 8. Play

| Shortcut | Command |
| :--- | :--- |
| F5 | Play the scene in the viewport, and pause |
| F6 | One tick |
| Shift+F5 | Stop |
| Ctrl+F5 | The game's own program |

The game runs on a copy: Stop leaves the document as it was. *Take the selection over into the scene* keeps what physics or a script
has done to the selected entities. A click into the scene gives keys and pointer to the game, Escape takes them back. Scripts that
you save while the game runs are loaded at once, and their errors appear in the console. Assets cannot be placed until you stop; an
imported model that finishes meanwhile is placed then.

A game with C++ code names its program as `"executable"` in the `*.game.json`. The editor starts it with `--assets DIR`, the
cooked output, and shows what it prints in the console. The program plays the files as they were saved.

## 9. Packages

*File > Package the game* writes a directory for each platform into `packages/` beside the project. It runs on a machine without
Kagami. The package contains what the roots of the game file reach, as saved. An asset among them that does not cook stops the
packaging, and the package that was there before stays.

It needs the player, built once for the release and again after each change of the engine:

```bash
cmake --preset ship && cmake --build build/ship --target kagami_player_kit
```

This makes the kit for Linux. The one for Windows comes from the preset `msvc-ship` on Windows; `--players DIR` names the directory that
holds `linux/` and `windows/`.

Put a `licenses.json` like [the one of the engine](../assets/licenses.json) into the project when it contains the work of others.
Without one, `CREDITS.txt` says that all assets are your own. A game with its own program is not packaged here, but with
`kagami_package_game()` in CMake ([shipping.md §7](./shipping.md#7-export-e4)).

## 10. Agents

An MCP client joins the editor that has the project open:

```json
{"command": "build/dev/apps/kagami_editor", "args": ["--agent", "--project", "/path/to/my_game"]}
```

The *Agents* panel (Ctrl+7) copies this command. A new client waits until you give it a permission, which holds for the session:

| Permission | Allows |
| :--- | :--- |
| Look | Reading the scene and rendering views |
| Edit | Also changes of the scene |
| Save | Also saving the scene and importing files |

Edits of an agent are steps in your history, with its name, and undo like yours. They wait while you drag. If you change
the scene while an agent has a transaction open, that transaction is rolled back and the agent is told.
[mcp.md](./mcp.md) lists the tools.
