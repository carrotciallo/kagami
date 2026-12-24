# Shipping LLD — Phase 10b

Low-level design for roadmap [Phase 10b](./roadmap.md#phase-10b--shipping-export-savesettings--release-compliance):
from a game target and its cooked assets to a package that runs on a machine without the repository, and what a
finished game keeps on that machine. `kagami_diorama` is the game that is shipped as proof.

## 1. Scope and stages

| Stage | Content | Verified by |
| :--- | :--- | :--- |
| E0 | Directories of the program and of the user; fullscreen | CPU tests, headless compositor |
| E1 | Settings file, names of keys and buttons, rebinding | CPU tests |
| E2 | Save files with slots and migration | CPU tests |
| E3 | Pipeline cache on disk, first start behind the loading screen | GPU tests |
| E4 | UI documents as cooked assets; `KAGAMI_SHIPPING`; `kagami_export` | CPU tests, G-package |
| E5 | Notices, credits, checks of the package | CTest over a package |
| E6 | The diorama with menus, settings and save slots, exported for Linux and Windows; assets that unload; render settings over MCP | All gates of §9 |

No stage needs a new dependency.

**Order against Phase 10a.** The roadmap lists 10a as an input. What 10b takes from it is one more setting (which
upscaler) and one more kind of file in a package (vendor runtimes). Both have their place below, and no
stage waits for them. So the stages start now, while 10a waits for the approval of vendor SDKs and for a Windows
machine. The phase closes after 10a, because its exit criteria ask for a run on physical Windows.

**Left out**: installers, signing, store integration, delta updates, archives instead of loose files, cloud saves.
A package is a directory and its archive.

## 2. Directories (E0)

`platform::executableDirectory()` is the directory of the running program (`/proc/self/exe`,
`GetModuleFileNameW`). A shipped program finds its data relative to it and never in the working directory.

`platform::userDirectories(id)` gives three directories and creates them on first use. `id` is the
reverse-DNS id of the game (`dev.kagami.diorama`), which is also its Wayland `app_id`.

| | Linux | Windows | Content |
| :--- | :--- | :--- | :--- |
| `config` | `$XDG_CONFIG_HOME/<id>`, else `~/.config/<id>` | `%LOCALAPPDATA%\<id>\config` | `settings.json` |
| `data` | `$XDG_DATA_HOME/<id>`, else `~/.local/share/<id>` | `%LOCALAPPDATA%\<id>\data` | `saves/` |
| `cache` | `$XDG_CACHE_HOME/<id>`, else `~/.cache/<id>` | `%LOCALAPPDATA%\<id>\cache` | `pipelines.bin`, `log.txt` |

- As the XDG specification asks, a relative path in a variable counts as unset. Without `HOME` the call fails.
- Windows paths come from `SHGetKnownFolderPath`, not from the environment.
- A game that cannot write there still runs: it logs a warning and keeps its state in memory.
- Tests and tools pass their own directory (`--user-dir DIR`), so that they never touch that of the user.

`platform::writeFileAtomic()` writes a temporary file and renames it. For settings and saves it also has to reach the
disk before the rename, or a power cut leaves an empty file: it gains `fsync` of the file and its
directory (`FlushFileBuffers` and `MOVEFILE_WRITE_THROUGH` on Windows).

**Fullscreen.** `Window::setFullscreen(bool)`: `xdg_toplevel.set_fullscreen` on the current output, a borderless window over
the monitor on Windows. The swapchain keeps the native resolution. There is no exclusive mode and no list
of display modes: the size of the image is set by the render scale, and the UI stays sharp.

## 3. Settings (E1)

`runtime::Settings` is a struct with defaults. It is not part of the world, of hashes or of replays.

| Group | Fields |
| :--- | :--- |
| Display | `fullscreen`, `hdr`, `paperWhiteNits`, `vsync` |
| Graphics | `quality` (tier), `renderScale` (0: dynamic, holds the frame rate), `frameRate` (the target), `upscaler` (`taau`; more with 10a) |
| Audio | `master`, `music`, `effects`, `voice` |
| Game | `locale`, and a map of named numbers for the game itself |
| Input | `bindings`: action → list of bindings, only for actions that the player changed |

- **File**: JSON for people, with `version`. Each field is checked on its own: a wrong value gives the default of that field
  and a warning. Unknown fields are dropped. A file that does not parse, or that comes from a newer version, is renamed to
  `settings.bad.json`, and the game starts with defaults.
- **Volumes** multiply the gain in the audio player, after `AudioMix`. `AudioMix` belongs to the world and to its scripts, and
  the taste of the player must not change a hash.
- **Bindings** are strings: `key:W`, `mouse:left`, `pad:south`, `pad_axis:right_trigger`, `keys:W,S,A,D`, `pad_stick:left`,
  `mouse_motion:1.0`. The names are a table for every `KeyCode`, `GamepadButton` and axis, checked to be complete and unique by a
  test. `ActionMap` gains `with(overrides)`, which validates like `create()` and keeps the slots of the actions, so that scripts,
  replays and UI documents do not notice a rebinding.
- **Capture of a new binding**: `ActionMapper::captureNext(action)` takes the next key or button instead of passing it on.
  Escape cancels. A binding that another action of the map has moves away from that action, and the caller learns from which.
- **When it is written**: on leaving the settings menu and at exit, if something changed.

## 4. Save files (E2)

`World::saveState()` and `RestoreState` exist (gameplay.md §5). A save file wraps a `SavedState`:

```json
{"save_version": 1, "schema_version": 26, "game": "dev.kagami.diorama",
 "about": {"level": "The Garden", "seconds": 312, "saved_at": "2026-12-24T14:00:00Z"},
 "level": "<guid>", "removed": [7],
 "entities": [{"key": 3, "Transform": {}, "ScriptState": {}}]}
```

- Components are written by the scene writer and read by the scene reader, through the same migrations by
  `schema_version` (data_model.md §5). So a save follows a change to `Transform` or `ScriptState` without code of its own.
  Doubles survive the round trip bit by bit, as they do in scenes.
- `save_version` counts changes to the wrapper. A file of a newer version of either is refused and left alone.
- **Slots**: `saves/<slot>.json`. The slot `auto` is written by the game, the others by the player. Writing a slot renames the
  old file to `<slot>.previous.json` first. Reading a slot whose file is damaged takes the previous one and says so.
- `listSaves()` reads the `about` of every slot for the menu. A damaged slot is listed as such.
- **Loading** is the way that exists: `LoadLevel` of the level, then `RestoreState`, both journaled.
- `saved_at` comes from the clock of the application. The simulation never sees it.
- What the file says is checked like a scene from outside: finite numbers, places in the world, sizes, at most 16 MiB.

## 5. Pipelines on disk (E3)

`rhi::Device` can load and save a `VkPipelineCache`, but no application does. The file gains a header of its
own: magic, version, `vendorID`, `deviceID`, `driverVersion`, `pipelineCacheUUID`, and the XXH3 hash and size of the
data. Vulkan asks drivers to check their header, not to survive damaged data. A header or hash that does not match
gives an empty cache, and the file is replaced at the next save.

- **First start**: the renderer is created behind the loading screen. The screen needs two pipelines, so it is there at once,
  and the bar counts pipelines that are ready. Later starts take the same path and are quick.
- **Saving**: after the first frame of the first level, and at exit when pipelines were built since. On a job, because
  `vkGetPipelineCacheData` may take tens of ms, and not after a lost device.
- Shader files are not part of the key: the cache is content-addressed by the driver.

## 6. The shipping build (E4)

`KAGAMI_SHIPPING` is a CMake option; the presets `ship` and `msvc-ship` are `release` with it.

| | Development | Shipping |
| :--- | :--- | :--- |
| Data | `--assets`, `--shaders`, defaults in the build tree | `<executable>/data` only |
| MCP server, captures, performance runs, validation layers, ImGui, Tracy | available | not compiled |
| Command line | all of the application | `--user-dir`, `--windowed`, `--selftest` |
| Log | stderr | also `cache/log.txt`, the last run |
| Symbols and paths | kept | stripped into a separate file; `-ffile-prefix-map` leaves no path of the build machine |
| Windows | console, CRT as DLL | GUI subsystem, static CRT, so that no redistributable is needed |

- An assertion that fails in a shipped game writes the message to the log before it aborts.
- `--selftest` loads the first level, renders 60 frames offscreen, writes and reads a save in a temporary directory, and exits
  with 0 or a message. It is the gate's way in, and the first thing to ask of a player whose game does not start.
- Linux programs link `libstdc++`, `libgcc_s`, Wayland, xkbcommon and udev dynamically: AGENTS.md §3.4 forbids
  linking GPL code statically, also with the runtime exception. So a package states the oldest glibc and `libstdc++` that it runs
  with, taken from the versions of its symbols, and release packages are built on the oldest supported
  distribution, Ubuntu 24.04.
- MinGW builds stay for tests: they need its runtime, which is under the same rule. Shipped Windows programs come from MSVC.

## 7. Export (E4)

```
kagami_export --game assets/diorama/diorama.game.json --assets DIR --shaders DIR --program FILE --platform linux|windows --out DIR
```

The description of a game:

```json
{"id": "dev.kagami.diorama", "title": "Kagami Diorama", "version": "1.0.0",
 "roots": ["garden", "study", "ui_fonts", "hud"], "hrtf": "audio/fabian.khrtf"}
```

The package:

```text
kagami-diorama-1.0.0-linux-x86_64/
├── kagami-diorama             # .exe on Windows
├── README.txt                 # what it needs, where it keeps its files
├── licenses/                  # LICENSE, THIRD_PARTY_NOTICES.txt, CREDITS.txt
└── data/
    ├── game.json              # id, title, version, roots
    ├── assets/                # manifest.bin, navmesh.bin, data/
    ├── shaders/               # *.spv
    └── audio/fabian.khrtf
```

- **What goes in**: everything that the roots reach through the dependencies in the manifest, and the navigation tiles of the
  scenes among it. The manifest of the package is a filtered copy, as planned in data_model.md §4. An asset that is
  asked for by name only, without a dependency, has to be a root: `SimulationLibrary` and `AssetLibrary` name the missing asset
  in their error, and G-package plays the game to find it.
- **UI documents** are the one kind of content that is still read from the source tree. They become assets
  (`*.ui.json`, type `UiDocument`): the cooker parses them with the reader of the runtime, and their images are dependencies.
- **Shaders**: all of `kagami_shaders`, without those that only `reference_pt` and tests use. All of them take 16 MB today.
- **The same input gives the same bytes**: files in order of their names, no times, and archives with fixed owner, mode and date.
- The exporter refuses to write into a directory that is not empty, and checks the package that it wrote (§8).
- CMake: `kagami_add_game(TARGET ... GAME ...)` makes `<target>_package`, which cooks, builds and exports.

## 8. Notices and checks (E5)

- **Dependencies**: `cmake/KagamiNotices.json` has an entry per `FetchContent_Declare`: name, version, SPDX license, files with the
  license text in the sources, and whether the code ends up in a program. A test compares it with
  `KagamiDependencies.cmake` in both directions, checks the license against the list of AGENTS.md §3.4, and fails for a missing
  text. The generated `THIRD_PARTY_NOTICES.txt` has all entries that ship. Adapted code without a dependency (the AgX sigmoid) and
  the gamepad database are entries too.
- **Assets**: `assets/licenses.json` maps paths to license, author, source and changes. `assets/LICENSES.md` is generated from it,
  and a test checks that it is current and that every file under `assets/` has an entry. The exporter goes from each packaged asset
  to its source file (`cookdb.bin`) to the entry, and writes `CREDITS.txt`: attribution for CC-BY-4.0, the license text for
  OFL-1.1 fonts, a line for CC0. An asset without an entry stops the export.
- **Program**: the scan of `KagamiCheckStrip.cmake` gains patterns for Tracy, the MCP server, the Slang compiler and the paths of
  the source and build trees. As now, each pattern has to be found in a development build, or the check proves nothing.
- **Files**: a package has the files of its manifest, with their hashes, and no others. Dynamic libraries that the program names
  are on a list per platform, which `README.txt` prints.

## 9. Gates

| Gate | Check |
| :--- | :--- |
| G-settings | Round trip; each damaged field falls back alone; a damaged or newer file is put aside; rebinding keeps slots, and a recorded input replays with equal hashes under other bindings |
| G-save | Save → new process → load gives equal `saveState()`; a file with the schema of an older version migrates; damaged files fall back to the previous one; writing that stops at any byte leaves a readable slot |
| G-pipelines | The second start builds no pipeline without the cache; a changed driver version, UUID, size or byte gives an empty cache and a good start |
| G-package | The package runs `--selftest` and the recorded minute of the diorama in a mount namespace where the source and build trees are empty, with an empty home; the state hashes equal those of the development build |
| G-strip | No ImGui, Tracy, MCP, Slang or build path in any packaged program |
| G-notices | Notices and credits match dependencies and packaged assets in both directions |
| G-reproducible | Two exports from two build directories have equal archives, apart from the program |
| G-windows | The package from MSVC runs `--selftest` on physical Windows (needs the machine of Phase 10a). Until then the MinGW build runs it under Wine |

G-package needs a GPU, so hosted CI builds and checks packages, and the self-hosted machine runs them. The recorded minute runs in
a build with `--input`; the program of the package differs from it only by `KAGAMI_SHIPPING`.

## 10. The rest of E6

- **Menus of the diorama**: title (continue, new, load, settings, credits, quit), pause, settings with rebinding, three slots
  and the automatic one. They are UI documents over the paused world. The settings bind through the UI values that exist.
- **Assets that unload** (deferred here by gameplay.md §5): when a level is loaded, models, textures and sounds that neither it nor a kept
  entity reaches are released after the frames in flight. Gate: 20 changes between the two levels leave GPU memory where it was
  after the second one.
- **Render settings over MCP** (rendering.md, Q5): `render_settings` reads and sets the graphics group of §3 for the session.

## 11. Risks

| Risk | Handling |
| :--- | :--- |
| No Windows machine | Everything but G-windows is built and tested without it; stated as unverified in the roadmap |
| An asset is reached by name only and missing in the package | G-package plays the whole game; the error names the asset |
| Static CRT and dependencies that ask for the DLL one | All dependencies are built from source with one `CMAKE_MSVC_RUNTIME_LIBRARY` |
| A driver crashes on its own old cache | Key with driver version and hash; deleting `cache/` is always safe and in `README.txt` |
