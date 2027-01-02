# Kagami Engine

[![CI](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml/badge.svg)](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](./LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Vulkan 1.4](https://img.shields.io/badge/Vulkan-1.4-AC162C.svg)

Kagami is a 3D game engine for Linux and Windows, written in **C++23** and **Slang** on **Vulkan 1.4**.

- **All light is ray traced.** There are no shadow maps, lightmaps, SSAO or SSR to fall back to.
- **A neural network finishes the frame.** [Open Image Denoise 3](https://www.openimagedenoise.org/) removes the noise of a few rays
  per pixel and enlarges the light, as standard Vulkan compute.
- **Simulation is deterministic**, and can be recorded, replayed and rolled back.
- **Tools are part of it**: an editor, packages for finished games, and a control plane for agents over **MCP**.

## Status

The engine core (Phases 0–10c) is complete. Work goes on in three places:

- **Picture**: the network replaced the engine's own denoiser on 2027-01-01. Since 2027-01-02 surfaces are
  native by default and only the light is sparse. With dynamic resolution instead, metal, glass and the surroundings of lamps
  still flicker in dense scenes, and fast objects can leave trails ([#552](https://github.com/carrotciallo/kagami/issues/552)).
- **Editor**: built, its acceptance is open ([guide](./docs/editor.md)).
- **Showcase game** *Prism Atelier* ([RFC 0004](./docs/rfc/0004-showcase-game.md)): in progress, in a repository of its own.

## Quickstart

You need a GPU with hardware ray tracing and mesh shaders, and the [tools below](#requirements). CMake fetches the pinned
libraries, the Slang compiler and the sample models, and checks their SHA-256.

**Linux**

```bash
cmake --preset dev
cmake --build --preset dev
ctest --test-dir build/dev -LE 'gpu|live|soak' --output-on-failure   # CPU tests
```

**Windows** (Developer PowerShell for Visual Studio)

```powershell
cmake --preset msvc-dev
cmake --build --preset msvc-dev
ctest --test-dir build/msvc-dev -LE "gpu|live|display|soak" --output-on-failure
```

Then start something:

| Command (`build/dev/apps/…`) | What it is |
| :--- | :--- |
| `kagami_diorama` | Playable sample: two levels from cooked data and Luau scripts |
| `kagami_mirror0` | Viewer for cooked scenes; `--hdr` for HDR10, F3 for frame, pass and memory statistics |
| `kagami_editor` | Editor with the diorama, or with a project of your own by `--project DIR` |
| `kagami_mirror0 --offscreen --mcp` | MCP server on stdin and stdout; `--project DIR` lets clients save scenes there |
| `kagami_editor --agent` | Connects an MCP client to the running editor |

`cmake --preset ship && cmake --build --preset ship` writes standalone packages to `build/ship/packages/` ([docs/shipping.md](./docs/shipping.md)).

<details>
<summary><strong>CMake presets</strong></summary>

| Preset | Platform | Purpose |
| :--- | :--- | :--- |
| `dev` | Linux | Clang Debug + `clang-tidy` |
| `asan` | Linux | Clang Debug + ASan + UBSan |
| `tsan` | Linux | Clang RelWithDebInfo + TSan |
| `gcc-dev` | Linux | GCC Debug |
| `release` | Linux | Clang Release (no debug panel) |
| `profile` | Linux | Clang RelWithDebInfo + Tracy |
| `mingw-cross` | Linux | MinGW-w64 cross-compile (CPU/Win32 tests run under Wine) |
| `msvc-dev` | Windows | MSVC Debug |
| `ship`, `msvc-ship` | Linux, Windows | Standalone player packages (`KAGAMI_SHIPPING=ON`, no tests/debug panel/editor/Tracy/MCP/Slang) |

</details>

<details>
<summary><strong>Benchmarks, captures, GPU tests, formatting</strong></summary>

```bash
# A4 timing and memory gate (1440p output), and the quality and memory tiers
build/release/apps/kagami_mirror0 --perf --frames 400
build/release/apps/kagami_mirror0 --quality medium --memory 12gb

# Fixed shots of the Bistro: speed and picture, with a report (docs/bench.md); fetches 1.6 GB
cmake --build build/release --target kagami_bench kagami_bench_bistro
build/release/apps/kagami_bench

# Stress-7b streaming & cluster-LOD budget gate (docs/geometry.md §2)
cmake --build build/release --target kagami_stress7b_assets
build/release/apps/kagami_mirror0 --perf --frames 2060 --camera-path walk \
  --assets build/release/assets/stress7b --scene stress7b

# Converge 4096 + Temporal 64 optical gallery captures (docs/rendering.md §15)
build/release/apps/kagami_mirror0 --capture /tmp/kagami-gallery
cmake --build build/dev --target kagami_gallery_assets
build/dev/apps/kagami_mirror0 --assets build/dev/assets/gallery --scene gallery_metals \
  --capture /tmp/kagami-gallery

# Ray-traced acoustics demo: turning door between a room and a hall (docs/audio.md §7)
cmake --build build/dev --target kagami_acoustics_assets
build/dev/apps/kagami_mirror0 --assets build/dev/assets/acoustics --scene acoustics

# Offscreen diagnostic renderer (exports SDR color, entity IDs, depth, pass timings; docs/render_demo.md)
build/dev/apps/kagami_render_demo --validation sync

# Neural texture set compression (TSNC): portable Vulkan 1.4 + Slang Auto-Diff benchmark & encode
cmake --build build/dev --target kagami_tsnc
build/dev/tools/kagami_tsnc --bench --size 512 --steps 600 --quality medium --validation

# Opt-in live Wayland desktop session tests (default suites run in isolated headless Weston)
ctest --test-dir build/dev -L live --output-on-failure

# Formatting check (CI enforces clang-format 23.1.4)
git ls-files '*.hpp' '*.cpp' '*.h' '*.c' | xargs clang-format --dry-run --Werror
```

GPU suites skip (exit code 77) without a suitable GPU; `KAGAMI_REQUIRE_GPU=1` makes them fail instead. Any validation message fails a test.
[AGENTS.md §4.3](./AGENTS.md) says which checks a change needs.

</details>

## What a Frame Is Made Of

| Step | What happens | Resolution |
| :--- | :--- | :--- |
| 1. Visibility | Mesh shaders with Hi-Z and cluster culling write a Visibility Buffer | internal and native |
| 2. Light | Shadow rays to resampled lamps, emissive meshes, sun and sky; indirect rays into a world-space radiance cache; reflections, refraction, fog | internal |
| 3. Reconstruction | Materials are divided out, the network cleans and enlarges the light, and the native materials return under temporal anti-aliasing | internal → native |
| 4. Finish | Exposure, bloom, depth of field, motion blur, ACES 2.0 or AgX, UI in linear light, SDR, HDR10 or scRGB | native |

- **By default** geometry, materials and outlines are native, and only rays and the network run at half of the native width and height.
- **Dynamic resolution** holds a frame rate instead (`renderScale` 0): all but the textures is at most at half. The controller first sends
  indirect rays for larger blocks of pixels, then lowers the internal resolution down to 0.375.
- **DLSS Ray Reconstruction** can take the network's place on NVIDIA GPUs under Linux.
- **Reference**: the same scene can be path traced without cache and network (`--capture`). The image tests compare against that.

| Measured on an RX 7900 XT, 2027-01-02 | Output | Internal scale | Time |
| :--- | :--- | ---: | ---: |
| A4 room (`--perf`) | 1440p | 0.54 | GPU p50 7.3 ms, p95 7.6 ms |
| Stress-7b camera path, 8 GB tier | 1440p | 0.75 | GPU p50 12.3 ms, p95 13.3 ms |
| Amazon Lumberyard Bistro, 13 fixed shots (`kagami_bench`, `--scale 1`) | 4K | native, light 0.5 | 29.3 to 38.4 fps; 11 of 13 ≥ 30 fps (`glasses` 29.3, `mirror` 29.8); 8 of 13 p95 ≤ 33.3 ms (7.06 GiB VRAM) |
| Amazon Lumberyard Bistro, 13 fixed shots (`kagami_bench`, `--scale auto`) | 4K | dynamic (down to 0.375) | 49.3 to 79.8 fps; all 13 p95 13.6 to 21.5 ms (6.17 GiB VRAM) |

## Capabilities

- **Light**: area, spot and point lights with IES profiles and gobos, emissive meshes, physical sky, environment maps, froxel fog and
  local fog volumes, light over flat mirrors.
- **Materials**: metallic-roughness with clearcoat, sheen, anisotropy, iridescence, subsurface scattering, transmission with
  dispersion, decals, waves on water, and toon shading on the same rays ([RFC 0003](./docs/rfc/0003-stylized-lighting.md)).
- **Large scenes**: cluster LOD, streaming of textures and geometry within an 8 GB budget, and neural texture compression (TSNC).
- **Simulation**: a schema-driven ECS, double-precision physics (Jolt), skinned animation with state graphs and IK, navigation meshes,
  sandboxed Luau scripts.
- **Sound**: a lock-free mixer, Steam Audio HRTF and reverb, occlusion and reflections traced against the rendered scene.
- **Text and UI**: shaping for Latin, CJK, Arabic and Hebrew, MSDF glyphs, IME on Wayland and Windows, a retained UI tree.
- **Editor**: scenes with undo, gizmos, prefabs, asset import, materials, sequences, animation graphs, UI documents, play in the viewport,
  and packages for games without C++ (`kagami_player`).
- **MCP**: schema-generated tools with scoped capabilities, scene transactions with rollback, layout helpers checked by physics, luminance
  in nits, and picking.
- **Frame generation and latency**: FSR frame generation on Windows, and `VK_AMD_anti_lag`.

## Requirements

| Component | Minimum | Notes |
| :--- | :--- | :--- |
| **Compiler** | GCC 14 · Clang 19 · MSVC 19.44 (VS 2022 17.14) | C++23 (`CMAKE_CXX_EXTENSIONS OFF`), `-Werror` / `/WX` |
| **Build Tools** | CMake ≥ 3.30, Ninja | Out-of-source builds via [CMakePresets.json](./CMakePresets.json) |
| **CPU** | x86-64 with AVX2, BMI, LZCNT, and F16C | Required by Jolt Physics |
| **Vulkan Runtime** | Vulkan 1.4 driver + RT & mesh shader extensions | Hardware-RT GPU with ≥ 8 GB VRAM for GPU tests; loader & Khronos validation layers ≥ `1.4.357` |
| **Linux Packages** | `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libxkbcommon-dev`, `libdecor-0-dev`, `libudev-dev`, `libpipewire-0.3-dev`, `libasound2-dev`, `weston` | `weston` runs isolated headless Wayland tests; system `wayland-protocols` < 1.47 falls back to the pinned 1.47 release; CPU protocol tests also require `libwayland-server` |

Every pinned library and its version is in [cmake/KagamiDependencies.cmake](./cmake/KagamiDependencies.cmake), its license in
[cmake/KagamiNotices.json](./cmake/KagamiNotices.json). Two vendor SDKs are optional and never needed to build or pass the tests:
`-DKAGAMI_NGX_ROOT=<path>` (Linux, DLSS Ray Reconstruction) and `-DKAGAMI_FSR_SDK_ROOT=<path>` (Windows, FSR frame generation).

### Verified Hardware

The network has only run on the RX 7900 XT under Linux. All other rows describe the renderer before it.

| GPU | System | Result |
| :--- | :--- | :--- |
| **AMD RX 7900 XT** | Linux, Mesa RADV 26.2 / 26.3.3 | Reference GPU: Synchronization and GPU-Assisted Validation without messages; performance and image gates |
| **AMD RX 7900 XT** | Windows build under Proton | GPU suites, packaged `kagami_diorama`, FSR frame generation, WASAPI, XInput |
| **NVIDIA RTX 5060 Laptop** | Windows 11, driver 610.62 | Synchronization Validation without messages, 181 of 185 image cases; acoustics read a wrong material, the fix awaits a rerun ([#513](https://github.com/carrotciallo/kagami/issues/513)) |
| **NVIDIA L4** | Linux, headless | Synchronization Validation and DLSS Ray Reconstruction |
| **Intel Arc B390** | Linux, Mesa ANV | Synchronization Validation through 7a M7, later phases in part; open: [#396](https://github.com/carrotciallo/kagami/issues/396), [#518](https://github.com/carrotciallo/kagami/issues/518) |
| **Intel Arc B580** | Windows 11, driver 32.0.101.9261 | Renders Mirror-0 after workarounds for crashes of the driver's compiler ([#231](https://github.com/carrotciallo/kagami/issues/231)) |

**Not verified**: a physical HDR10 display on Windows, an installed IME on Windows, `VK_NV_low_latency2` and DLSS frame generation.
ThreadSanitizer runs leave out reports from inside Mesa ([docs/tsan-anv.md](./docs/tsan-anv.md)).

## Architecture

Each layer may include only layers below it. `engine/CMakeLists.txt` lists the direct dependencies, and a test checks the includes (`repo.layering`).

```text
L5  engine/agent_mcp      Schema-generated MCP tools, capability scoping, semantic layout, perception
 ↓
L4  engine/runtime        Archetype ECS, cooked assets, hot reload, physics/anim/audio/nav sync, replay, Luau, actions
 ↓
L3  engine/renderer       VisBuffer, RT lighting, neural reconstruction, HDR, culling, cluster LOD, streaming, toon
    engine/render_2d      Text shaping, on-demand MSDF glyph atlas, retained UI tree, linear UI quad batcher
 ↓
L2  engine/render_graph   Declarative multi-queue pass graph, automatic synchronization2 barriers, transient aliasing
 ↓
L1  engine/rhi            Narrow Vulkan 1.4 backend (BDA/bindless, BLAS/TLAS, HDR swapchain, optional vendor adapters)
    engine/physics        Tier 1 CPU 3D physics (Jolt, double precision, cross-platform deterministic)
    engine/animation      CPU pose evaluation (ozz-animation)
    engine/audio          Real-time audio thread, mixer, Steam Audio DSP, Opus
    engine/navigation     Navmesh tile building & deterministic path queries (Recast/Detour)
 ↓
L0  engine/core           Arenas, generational handles, work-stealing job system, math/color, PRNG/clock
    engine/platform       Win32, Wayland, IME, action/gamepad backends, audio outputs, async file I/O
    engine/shader_lib     Header-only C++23 / Slang scalar-layout ABI structs (schema-generated)
```

- **One source for shared data**: `kagami_schemac` generates the structs of C++ and Slang and the ECS components from JSON, and tests
  compare them with Slang's reflection.
- **Vulkan stays in `engine/rhi`**: other modules see typed handles and plain descriptors, never Vulkan or vendor headers.
- **Color and space**: linear Rec.2020, right-handed, `+Y` up, `-Z` forward, meters, Reverse-Z.
- **Left out on purpose**: GPUs without ray tracing, OpenGL, X11, render passes and descriptor sets of old Vulkan.

[ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md) is the authority on all of this.

### Repository Layout

| Directory | Contents |
| :--- | :--- |
| `engine/` | The modules above |
| `shaders/` | Slang passes and kernels |
| `apps/` | `kagami_diorama`, `kagami_mirror0`, `kagami_editor`, `kagami_player`, `kagami_bench`, `kagami_render_demo`, shared widgets |
| `tools/` | Schema generator, asset cooker, packager, neural texture codec, Blender export |
| `assets/` | Sample content in source form, with its licenses |
| `tests/` | Unit, determinism, shader ABI, policy and GPU tests |
| `cmake/` | Dependencies, compiler flags, shader rules, license notices |
| `docs/` | Roadmap, designs, RFCs |

### Delivery Summary

| Track | State |
| :--- | :--- |
| Engine v1 core (Phases 0–10c) | Complete |
| Neural reconstruction | Merged; open picture faults in [#552](https://github.com/carrotciallo/kagami/issues/552) |
| Phase 11, showcase game *Prism Atelier* | In progress |
| Phase 12, editor | Built, acceptance open |
| Engine v2: pure 2D, HD-2D, Box2D | Planned |

[docs/roadmap.md](./docs/roadmap.md) has what each phase delivered, what is open, and the exit criteria of the phases to come.

## Documentation

| Topic | Document |
| :--- | :--- |
| Rules for contributors and agents | [AGENTS.md](./AGENTS.md), [CLAUDE.md](./CLAUDE.md) |
| Lighting, reconstruction, HDR, toon | [rendering](./docs/rendering.md), [orthographic cameras](./docs/orthographic.md), [render graph](./docs/render_graph.md) |
| Geometry, culling, streaming | [geometry](./docs/geometry.md) |
| Data, ECS, cooker, replay, scripts | [data model](./docs/data_model.md) |
| Gameplay | [gameplay](./docs/gameplay.md), [physics](./docs/physics.md), [animation](./docs/animation.md), [audio](./docs/audio.md), [input](./docs/input.md), [text and UI](./docs/ui.md) |
| Tools | [editor guide](./docs/editor.md), [MCP](./docs/mcp.md), [shipping](./docs/shipping.md), [benchmark](./docs/bench.md), [diagnostic renderer](./docs/render_demo.md) |
| RFCs | [0001 Mirror-0 review](./docs/rfc/0001-mirror-0-review.md), [0003 stylized lighting](./docs/rfc/0003-stylized-lighting.md), [0004 showcase game](./docs/rfc/0004-showcase-game.md), [0006 editor](./docs/rfc/0006-editor.md) |
| History | [prototype](./docs/prototype.md), [roadmap](./docs/roadmap.md) |

## License

[Apache License 2.0](./LICENSE). Notices of third-party software are in [cmake/KagamiNotices.json](./cmake/KagamiNotices.json), those of
sample content and fonts in [assets/LICENSES.md](./assets/LICENSES.md).
