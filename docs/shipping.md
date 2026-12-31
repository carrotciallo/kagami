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
stage waits for them. So the stages came first. Phase 10a closed on 2026-12-25 with runs under Proton in place of a Windows machine, and so did this phase (G-windows, §9).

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

**Fullscreen.** `Window::setFullscreen(bool)`: `xdg_toplevel.set_fullscreen` on the current output, or the call of libdecor where that
draws the frame; a borderless window over the monitor on Windows. The swapchain keeps the native resolution. There is no exclusive mode and no list
of display modes: the size of the image is set by the render scale, and the UI stays sharp.

## 3. Settings (E1)

`runtime::Settings` is a struct with defaults. It is not part of the world, of hashes or of replays.

| Group | Fields |
| :--- | :--- |
| Display | `fullscreen`, `windowSize`, `hdr`, `paperWhiteNits`, `vsync`, `frameGeneration` (rendering.md §7.10) |
| Graphics | `quality` (tier), `renderScale` (0: dynamic, holds the frame rate), `frameRate` (the target), `upscaler` (TAAU, FSR 3.1 or, in builds with their SDKs, DLSS without or with ray reconstruction, FSR 4 and XeSS; rendering.md §7.4–§7.8) |
| Audio | `master`, `music`, `effects`, `voice` |
| Game | `locale`, and a map of named numbers for the game itself |
| Input | `bindings`: action → list of bindings, only for actions that the player changed |

- **File**: JSON for people, with `version`. Each field is checked on its own: a wrong value gives the default of that field
  and a warning. Unknown fields are dropped. A file that does not parse, or that comes from a newer version, is renamed to
  `settings.bad.json`, and the game starts with defaults.
- **Resolution** of the image is `renderScale`; `windowSize` counts only without fullscreen.
- **Volumes** multiply the gain in the audio player, after `AudioMix`: `effects` also that of the buses `Ambience` and `Ui`, and
  `master` all five. `AudioMix` belongs to the world and to its scripts, and
  the taste of the player must not change a hash.
- **Bindings** are strings: `key:w`, `mouse:left`, `pad:south`, `pad_axis:right_trigger`, `keys:w,s,a,d`, `key_axis:q,r`,
  `pad_stick:left`, `mouse_motion:1.0`, one form per alternative of `Binding`. The names are a table for every `KeyCode`,
  `MouseButton`, `GamepadButton` and axis, checked to be complete and unique by a
  test. `ActionMap` gains `with(action, bindings)`, which validates like `create()` and keeps the slots of the actions, so that scripts,
  replays and UI documents do not notice a rebinding.
- **Capture of a new binding**: `ActionMapper::startCapture(place)` names an action, a device (keyboard and mouse, or gamepad) and,
  for `keys:` and `key_axis:`, which of the keys. The next press becomes that binding and reaches nothing else. A trigger that is
  pressed half its way counts as a button. Escape cancels. The input is taken away from every other place: a key within `keys:`
  becomes `none`, a whole binding goes, and the caller learns which actions lost it. `UiRuntime` asks the capture first, or
  the menu would keep Space, Enter and the arrow keys for itself. Sticks and mouse motion are not captured.
- **When it is written**: on leaving the settings menu and at exit, if something changed.

## 4. Save files (E2)

`World::saveState()` and `RestoreState` exist (gameplay.md §5). A save file wraps a `SavedState`:

```json
{"save_version": 1, "game": "dev.kagami.diorama",
 "about": {"level": "The Garden", "seconds": 312, "saved_at": "2026-12-24T14:00:00Z"},
 "level": "<guid>", "removed": [7],
 "scene": {"schema_version": 28, "resources": {},
           "entities": [{"id": 1, "components": {"Transform": {}, "ScriptState": {}, "Persistent": {"key": 3}}}]}}
```

- `scene` is a scene document. The scene writer writes it, and the scene reader reads it through
  the same migrations by `schema_version` (data_model.md §3). So a save follows a change to `Transform` or `ScriptState` without code of its own.
  Doubles survive the round trip bit by bit, as they do in scenes.
- `save_version` counts changes to the wrapper. A file of a newer version of either, or of another `game`, is refused. It
  is not damaged, so the previous one does not take its place.
- **Slots**: `saves/<slot>.json`, where a slot is `[a-z0-9_-]{1,32}` and no device name of Windows. The slot `auto` is written by
  the game, the others by the player. Writing a slot first copies the present file to `<slot>.previous.json` if it is not
  damaged, then replaces it. So there is a good file at every moment, and a damaged one never takes the place of the previous.
  Reading a slot whose file is damaged or missing takes the previous one and says so.
- `listSaves()` reads the `about` of every slot for the menu, with the same way back. A slot without a good file is listed as damaged.
- **Loading** is the way that exists: `LoadLevel` of the level, then `RestoreState`, both journaled.
- **What was carried**: `LoadLevel.keep` brings entities into a level whose scene does not have them, such as the hero, and
  loading that level alone would lose them. So a scene has everything that it needs to start on its own, and an entity of the
  scene gives way to a kept one with the same `Persistent` key (gameplay.md §5). The study of the diorama gets its own hero and
  companion by this rule, and can also be opened alone in the viewer.
- `saved_at` comes from the clock of the application. The simulation never sees it.
- What the file says is checked like a scene from outside: finite numbers, places in the world, sizes, at most 16 MiB.

## 5. Pipelines on disk (E3)

`rhi::Device` can load and save a `VkPipelineCache`, but no application does. The file gains a header of its
own: magic, version, `vendorID`, `deviceID`, `driverVersion`, `pipelineCacheUUID`, and the XXH3 hash and size of the
data. Vulkan asks drivers to check their header, not to survive damaged data. A header or hash that does not match
gives an empty cache, and the file is replaced at the next save.

- **First start**: the renderer is created behind the loading screen. The screen needs two pipelines, which go to the front of the
  queue, so it is there at once. `Renderer::pipelineProgress()` gives the ready ones and all of them for the bar. Later starts take
  the same path and are quick.
- **Saving**: on the render thread, behind the loading screen when the pipelines are complete, and at exit when some were built
  since. `vkGetPipelineCacheData` may take tens of ms, which nobody sees at these two moments, and the device stays on one
  thread. Not after a lost device.
- Shader files are not part of the key: the cache is content-addressed by the driver.

## 6. The shipping build (E4)

`KAGAMI_SHIPPING` is a CMake option; the presets `ship` and `msvc-ship` are release builds with it, without tests, and build only the
packages. The diorama has two entry points, `main.cpp` and `main_shipping.cpp`, over the same `game.cpp` and `self_test.cpp`.

| | Development | Shipping |
| :--- | :--- | :--- |
| Data | `--assets`, `--shaders`, defaults in the build tree | `<executable>/data` only |
| MCP server, captures, performance runs, debug panel, editor, Tracy | available | not linked |
| Validation layers | `--validation` | never asked for |
| GPU fault reports | native or fill-buffer pass breadcrumbs | native breadcrumbs only when supported; device fault info still collected |
| Command line | all of the application, also `--selftest` | `--user-dir`, `--selftest [INPUT]`, `--windowed` |
| Log | stderr | also `cache/log.txt`, the last run |
| Symbols and paths | kept | stripped into a separate file. No path of the build machine: `-ffile-prefix-map`, on MSVC `/d1trimfile` and `/PDBALTPATH` |
| Windows | console, CRT as DLL | GUI subsystem, static CRT, so that no redistributable is needed |

- An assertion that fails in a shipped game writes the message to the log before it aborts, past the lock of the logger, which the
  failing thread may hold.
- `--selftest` plays the first second, or a recorded input, with every tick rendered offscreen and mixed, and logs the state hash at
  the end. The last image must have more than one color. Then it writes a save in a temporary directory, loads it into a new world and
  compares. Any error of a script or in the log fails it. It exits with 0 or a message. It is the gate's way in, and the first thing to ask of a player whose
  game does not start.
- Windows programs have a manifest that makes UTF-8 their code page (Windows 10 version 1903), so that every narrow path of the
  engine can name a user directory in any script. They attach to the console of the caller if there is one, so that `--selftest` can
  be read.
- The static CRT needs the switch of every dependency that sets its own: `OPUS_STATIC_RUNTIME`, `USE_STATIC_MSVC_RUNTIME_LIBRARY`
  (Jolt) and `LUAU_STATIC_CRT`.
- Linux programs link `libstdc++`, `libgcc_s`, Wayland, xkbcommon and udev dynamically: AGENTS.md §3.4 forbids
  linking GPL code statically, also with the runtime exception. So a package states the oldest glibc and `libstdc++` that it runs
  with, taken from the versions of its symbols, and release packages are built on the oldest supported
  distribution, Ubuntu 24.04.
- MinGW builds stay for tests: they need its runtime, which is under the same rule. Shipped Windows programs come from MSVC.

## 7. Export (E4)

```
kagami_export --game assets/diorama/diorama.game.json --platform linux|windows --program FILE --assets DIR --shaders DIR
              --hrtf FILE [--license FILE] --notices FILE --asset-licenses FILE --out DIR [--vendor DIR]
```

The description of a game:

```json
{"id": "dev.kagami.diorama", "title": "Kagami Diorama", "program": "kagami-diorama", "version": "0.1.0",
 "roots": ["garden", "study", "ui_fonts", "hud", "menu"],
 "start": "garden", "fonts": "ui_fonts", "hud": "hud", "menu": "menu", "bloom": 0.04, "vignette": 0.2,
 "actions": [{"name": "jump", "kind": "button", "bindings": ["key:space", "pad:south"]}]}
```

From `start` on, the members are for `kagami_player` (below) and optional. What `start`, `fonts`, `hud` and `menu` name ships
like the roots. `lighting_rows` (0, the default: off) is for scenes too heavy to light every pixel: the player lights
about that many rows of the frame, twice as many at Ultra, and TAAU adds them up over the frames (rendering.md §6.4).
540 lights one pixel in 16 at 4K and one in 4 at 1080p. `executable` names the own program of a game for the editor.

The build gives the program its id from this file, so the package does not contain it.

The package:

```text
kagami-diorama-0.1.0-linux-x86_64/
├── kagami-diorama             # .exe on Windows
├── README.txt                 # what it needs, where it keeps its files
├── licenses/                  # LICENSE, THIRD_PARTY_NOTICES.txt, CREDITS.txt
└── data/
    ├── game.json              # the description, which kagami_player reads
    ├── assets/                # manifest.bin, navmesh.bin, data/
    ├── shaders/               # *.spv
    └── audio/fabian.khrtf
```

- **What goes in**: everything that the roots reach through the dependencies in the manifest, and `navmesh.bin` as
  it is, because a game has a cook directory of its own. The manifest of the package is a filtered copy, as planned in data_model.md §4. An asset that is
  asked for by name only, without a dependency, has to be a root: `SimulationLibrary` and `AssetLibrary` name the missing asset
  in their error, and G-package plays the game to find it.
- **UI documents** are the one kind of content that is still read from the source tree. They become assets
  (`*.ui.json`, type `UiDocument`): the cooker parses them with the reader of the runtime, and their images are dependencies.
- **Shaders**: all of `kagami_shaders`, 16 MB today. The renderer opens every one of them at its start, also the reference path tracer.
- **The same input gives the same bytes**: files in order of their names, no times, and archives with fixed owner, mode and date.
- The exporter refuses to write into a directory that is not empty, and checks the package that it wrote (§8).
- **Vendor runtimes** (rendering.md §7.5–§7.8, §7.10) go in only on request. A shipping build that is configured with the SDK of a vendor stops
  until `KAGAMI_PACKAGE_VENDOR_RUNTIMES=ON` says that its files may be handed out. The runtime libraries then lie next to the program,
  where shipping builds look for them, and the license texts, byte for byte, in `licenses/<SDK>/`. CMake collects them in
  `<build>/vendor`, and `--vendor` copies that directory. A file that would replace one of the package stops the export. Whoever hands
  out the package answers for the other terms: NVIDIA, for one, asks for its marks and an attribution in the credits of the game,
  which the diorama does not have.
- CMake: `kagami_package_game(<program> GAME ... ASSETS ...)` makes `<program>_package`, which cooks, builds, splits off the symbols,
  exports and archives. `cmake --build --preset ship` builds all packages into `build/ship/packages/`.
- **Games without C++**: `kagami_player` (`apps/player/`) runs scenes, scripts, UI, menu, saves, settings and sound from
  `data/game.json` alone. `kagami_player_kit()` puts its stripped shipping build with the shaders and notices into
  `<build>/players/<linux|windows>/`, and the editor writes packages from that and the cooked project
  (`apps/editor/core/packager.cpp`, [editor.md §9](./editor.md#9-packages)). A kit has to be built again after a change of the engine.
  In a title or pause menu, dispatch `app: "new.<scene>"` to start a named scene from the game’s
  `roots`. A missing, empty or non-scene selection stays in the menu and reports a load failure.
  Dispatch `app: "new"` to start the game at its default scene.
- **Credits of such a game**: entries come from the `licenses.json` of the project, then from that of the engine. A project without one
  states that all of its assets are works of its authors; the editor warns about it. In a project with one, an asset without an entry
  stops the export.

## 8. Notices and checks (E5)

- **Dependencies**: `cmake/KagamiNotices.json` has an entry per `FetchContent_Declare` and `file(DOWNLOAD)`: name, version, SPDX
  license, all files with license texts in the sources (Luau has two), and on which platforms it is in programs that ship. The test
  `repo.notices` compares it with the CMake files in both directions, checks the license against the list of AGENTS.md §3.4 (with
  the reason written down for PFFFT and HarfBuzz, whose SPDX names are not on it), and fails for a missing text of a dependency that
  this build has. `KagamiNotices.cmake` writes `THIRD_PARTY_NOTICES.txt` from the entries that ship on the platform.
- **Code without a dependency** has entries too: the parts adapted from ACES (`aces-core`) and the AgX sigmoid, whose texts are the
  comments of the files. The spherical harmonics in Steam Audio are a text of that entry. Programs that ship use the pinned Wayland
  protocols, not those of the system, so that the license is there.
- **Assets**: `assets/licenses.json` maps paths to author, source, license and changes. `assets/LICENSES.md` is generated from it, and
  the test `repo.asset_licenses` checks that it is current and that every file under `assets/` has one entry. The exporter goes from
  each packaged asset to its source file, which `cookdb.bin` records, and from there to the entry. The HRTF, which is not in the
  manifest, takes the same way. `CREDITS.txt` has each entry once, with the copyright line of each font and one text of OFL-1.1. An
  asset without an entry stops the export.
- **Program**: `KagamiCheckStrip.cmake` looks in the packaged program for the debug panel, the editor, Tracy, the MCP server, the Slang compiler and the
  paths of the source and build trees. For each of them a test shows that the check finds it in a program that has it: the debug panel, the
  editor, the MCP server and paths in the viewer, Tracy in the viewer of a `profile` build, Slang in the test program that links it.
- **Files**: the exporter writes into an empty directory, and only what it read with the right hash. The dynamic libraries that a
  program names are on a list per platform in `KagamiGame.cmake`; `README.txt` says which the player needs.
- Hosted CI builds the packages of both platforms with these checks, and on Linux exports twice and compares the archives.

## 9. Gates

| Gate | Check |
| :--- | :--- |
| G-settings | Round trip; each damaged field falls back alone; a damaged or newer file is put aside; rebinding keeps slots, and a recorded input replays with equal hashes under other bindings |
| G-save | Save → new process → load gives equal `saveState()`; a file with the schema of an older version migrates; damaged files fall back to the previous one; writing that stops at any step leaves a readable slot. In both levels of the diorama |
| G-pipelines | With the cache of the driver off, `VkPipelineCreationFeedback` reports a cache hit for every pipeline of the second start; a changed driver version, UUID, size or byte gives an empty cache and a good start |
| G-package | The packaged program runs `--selftest` with the recorded minute through both levels, and opens its window on a headless compositor, in a mount namespace where the source and build trees are empty, the package is read-only and the home is empty; the state hash equals that of the development build |
| G-strip | No debug panel, editor, Tracy, MCP, Slang or build path in any packaged program |
| G-notices | Notices and credits match dependencies and packaged assets in both directions |
| G-reproducible | Two exports from one build tree have equal archives |
| G-windows | The package from MSVC, which the `msvc-ship` job of CI uploads, meets G-package under Proton. On 2026-12-25 the owner accepted this in place of a physical Windows machine, which stays unverified |

G-package needs a GPU, so hosted CI builds and checks packages, and the self-hosted machine runs them.

**G-windows, 2026-12-25** (Proton with headless gamescope, RX 7900 XT; package read-only, source and build trees hidden, no user files):
- `--selftest` passes, and the recorded minute gives `6a6e83cc3fae8d27`, the hash of the Linux development build.
- The window shows the title menu and starts a new game. Leaving saves it, and the next start offers and loads it.
- The second start takes all 90 pipelines from the cache. The package is unchanged afterwards.
- An earlier package also passed `--selftest` on an NVIDIA L4 on a machine without sources. That GPU cannot open a window.

Two faults came up on the way. Windows checkouts had CRLF line endings, so cooked scripts and UI documents differed from those of
Linux, and the hash with them: `.gitattributes` asks for LF. Nobody created the `saves` directory, so a player's first save failed on every platform: the first write creates it.

## 10. Menus, unloading and render settings (E6)

- **Menus of the diorama** (`apps/diorama/menu.cpp`, `assets/diorama/menu.ui.json`): title (continue, new, load, settings, credits, quit), pause, settings with rebinding, three slots
  and the automatic one. They are UI documents over the paused world. Settings are not values of the world, and a paused
  world runs no tick, so `UiBindingSource` gains `App`: `UiRuntime` reads and writes these through functions of the
  application, at once and without a command in the journal.
- **Settings that need a rebuild**: `hdr`, `vsync` and `frameGeneration` make a new swapchain. The tier of the fog grid is fixed when the renderer is
  made, so `quality` makes new fog volumes between two frames.
- **Assets that unload** (deferred here by gameplay.md §5): when a level is loaded, models, textures and sounds that neither it nor a kept
  entity reaches are released after the frames in flight, behind the loading screen and before the new level loads its own. The
  renderer gains `removeMaterial()`, since an image cannot go while a material samples it, `AssetLibrary` counts who uses a mesh or
  an image and closes its streaming files, and the sound bank drops sounds. Gate: 20 changes between the two levels leave GPU memory where it was
  after the second one.
- **Render settings over MCP** (rendering.md, Q5): `render_settings` reads and sets the graphics group of §3 for the session.

## 11. Risks

| Risk | Handling |
| :--- | :--- |
| No Windows machine | Packages from MSVC run under Proton (G-windows); GPU drivers for Windows are stated as unverified in the roadmap |
| An asset is reached by name only and missing in the package | G-package plays the whole game; the error names the asset |
| Static CRT and dependencies that ask for the DLL one | All dependencies are built from source with their switches (§6); the linker refuses a mix |
| A driver crashes on its own old cache | Key with driver version and hash; deleting `cache/` is always safe and in `README.txt` |
