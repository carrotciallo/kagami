# Kagami Engine

[![CI](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml/badge.svg)](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](./LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Vulkan 1.4](https://img.shields.io/badge/Vulkan-1.4-AC162C.svg)

A 3D game engine for Linux and Windows in **C++23** and **Slang**. All light is ray traced on **Vulkan 1.4**, and one neural
network, [Open Image Denoise 3](https://www.openimagedenoise.org/), turns the noisy frame into a clean image at native resolution
on every supported GPU. Around it: HDR from end to end, deterministic simulation with replay, an editor, packaging of
standalone games, and a control plane for agents over **MCP**.

> **Status**: the engine core (Phases 0–10c) is complete. The showcase game *Prism Atelier*
> ([RFC 0004](./docs/rfc/0004-showcase-game.md), a repository of its own) is in progress, and the editor
> ([guide](./docs/editor.md)) waits for its acceptance. Pure 2D, HD-2D and Box2D are planned for v2.
> Details and measurements: [docs/roadmap.md](./docs/roadmap.md).

---

## What a Frame Is Made Of

| Step | What happens | Resolution |
| :--- | :--- | :--- |
| 1. Visibility | Mesh shaders with Hi-Z and cluster culling write a Visibility Buffer | internal |
| 2. Light | Shadow rays to resampled lamps, emissive meshes, sun and sky; indirect rays into a world-space radiance cache; reflections; refraction through glass; fog | internal |
| 3. Reconstruction | Materials are divided out, the network removes the noise over time and enlarges the light, and the materials return | internal → native |
| 4. Finish | Exposure, bloom, depth of field, motion blur, ACES 2.0 or AgX, UI in linear light, SDR, HDR10 or scRGB | native |

- **No denoiser of our own, no fallback**: the network runs as standard Vulkan compute. Integer dot products suffice; where the
  driver has `VK_KHR_cooperative_matrix`, the same image takes less time. On NVIDIA GPUs, DLSS Ray Reconstruction can take its place.
- **Internal resolution** is at most half of the native width and height by default. A controller holds the frame rate: it
  first sends an indirect ray for a larger block of pixels, then lowers the internal resolution. A 4K image is thus reconstructed from
  1920×1080 pixels or fewer; the textures are sampled for the native image.
- **Reference**: the same scene can be path traced without cache or network (`--capture`), and the image tests compare against that.

| Scene (RX 7900 XT, release, 2027-01-01) | Output | Internal scale | GPU frame |
| :--- | :--- | ---: | ---: |
| A4 room (`--perf`) | 1440p | 0.54 | p50 7.3 ms, p95 7.6 ms; 4.1 ms of it the network |
| Stress-7b camera path (G-budget, 8 GB tier) | 1440p | 0.75 | p50 12.3 ms, p95 13.3 ms |

Played live, *Bistro* (a dense outside scene with many lamps) runs at 4K with 66 frames a second on average (p50 15.1 ms, p95 17.8 ms);
13 % of its frames take longer than 16.7 ms.

---

## Capabilities

- **Light and materials**: rectangular, disk, sphere, spot and point lights with IES profiles and gobos, emissive meshes, physical sky,
  environment maps, froxel fog and local fog volumes, lamps and sun over flat mirrors. Metallic-roughness materials with clearcoat, sheen, anisotropy, iridescence,
  subsurface scattering, transmission with dispersion, ray-visible decals and waves on water. Toon shading on the same rays
  ([RFC 0003](./docs/rfc/0003-stylized-lighting.md)). Perspective and orthographic cameras.
- **Large scenes**: cluster LOD, distance-based residency of acceleration structures, streaming of textures and geometry inside an 8 GB
  budget, and a neural texture codec (TSNC).
- **Simulation**: a schema-driven ECS, deterministic double-precision physics (Jolt) with rollback and `.krpl` replays, skinned
  animation with state graphs and IK, navigation meshes, Luau scripts in a sandbox.
- **Sound**: a lock-free mixer, Steam Audio HRTF and reverb, and occlusion and reflections traced against the scene of the renderer.
- **Text and UI**: shaping for Latin, CJK, Arabic and Hebrew, MSDF glyphs on demand, IME on Wayland and Windows, a retained UI tree.
- **Editor**: scenes with undo and byte-stable files, gizmos, prefabs, asset import, materials, sequences, animation graphs, UI documents, play in the
  viewport, agents in the same project, and packages for games without C++ (`kagami_player`).
- **MCP**: tools generated from the schema with scoped capabilities, scene transactions at frame boundaries with rollback, layout
  helpers checked by physics, luminance in nits, and picking.
- **Shipping**: packages for Linux and Windows with stripped binaries, cooked content, license notices and credits.
- **Frame generation and latency**: FSR frame generation on Windows with the UI composed afterwards, and `VK_AMD_anti_lag`.

---

## Quickstart

Sample glTF models and pinned third-party libraries are fetched automatically at CMake configure time with SHA-256 verification (no manual `slangc` installation required).

### 1. Build & Test

**Linux** (Clang Debug + `clang-tidy`):
```bash
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

**Windows** (Visual Studio Developer Prompt):
```powershell
cmake --preset msvc-dev
cmake --build --preset msvc-dev
ctest --preset msvc-dev
```

### 2. Run the Playable Sample & Export Standalone Packages

`kagami_diorama` is a two-level gray-box gameplay sample driven by cooked data and Luau scripts ([docs/gameplay.md](./docs/gameplay.md)):

```bash
# Build and launch the interactive sample
cmake --build build/dev --target kagami_diorama kagami_diorama_assets
build/dev/apps/kagami_diorama

# Export standalone player packages (stripped release binary, cooked bundle, notices & credits)
# Outputs land in build/ship/packages/ (docs/shipping.md §7)
cmake --preset ship && cmake --build --preset ship
```

### 3. Run the Mirror-0 Viewer & MCP Server

```bash
# Interactive viewer (add --hdr for HDR10; F3 toggles frame, pass, and memory stats)
cmake --build build/dev --target kagami_mirror0
build/dev/apps/kagami_mirror0

# Kagami Editor with the diorama, or with a project of your own (docs/editor.md)
cmake --build build/dev --target kagami_editor
build/dev/apps/kagami_editor
build/dev/apps/kagami_editor --project /path/to/project

# Offscreen JSON-RPC MCP server on stdin/stdout
build/dev/apps/kagami_mirror0 --offscreen --mcp

# The same, allowing MCP clients to save scenes inside an existing project directory
build/dev/apps/kagami_mirror0 --offscreen --mcp --project /path/to/project

# Watch and hot-reload cooked assets into a running viewer
build/dev/tools/kagami_cook --source assets/mirror0 --out build/dev/assets/mirror0 \
  --search-path build/dev/_deps/kagami_sample_models --watch
build/dev/apps/kagami_mirror0 --assets build/dev/assets/mirror0
```

<details>
<summary><strong>All CMake Presets</strong> (defined in <code>CMakePresets.json</code>)</summary>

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
<summary><strong>Benchmarks, Gallery Captures, Acoustics, GPU Validation & Formatting</strong></summary>

```bash
# A4 timing and memory gate (1440p output), and the quality and memory tiers
build/release/apps/kagami_mirror0 --perf --frames 400
build/release/apps/kagami_mirror0 --quality medium --memory 12gb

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

- **GPU validation suites**: Skip cleanly (`exit 77`) when no Vulkan 1.4 RT GPU is present; set `KAGAMI_REQUIRE_GPU=1` to fail instead. Suites run under Synchronization Validation (`*.sync`) and, except `gpu-quality` gates, GPU-Assisted Validation (`*.gpuav`) with zero-message enforcement; sanitizer presets run `*.sync` only.
- **Parallelism & caches**: GPU tests acquire one of two resource locks (`ctest -j2`; `apps.mirror0.perf` holds both). Set `KAGAMI_GPUAV_SERIAL_PIPELINES=1` to serialize pipeline compilation under GPU-AV. Mesa shader caches and Converge references live under `build/`.

</details>

---

## Architecture

Dependencies flow strictly top-to-bottom and are enforced by an automated include-graph check (`repo.layering`). Same-layer edges are forbidden except `platform -> core` and `shader_lib -> core`; include access is non-transitive.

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

### Design Principles & Non-Goals

- **Ray tracing is the sole lighting truth** — no cascaded shadow maps, baked lightmaps, SSAO, SSR, or raster-captured reflection probes.
- **Single-source shaders & schemas** — Slang compiled offline to SPIR-V 1.6 with `-fvk-use-scalar-layout`; shared C++/Slang ABI structs and ECS components are generated by `kagami_schemac` and cross-checked against Slang reflection in tests.
- **Hard RHI isolation** — `<vulkan/vulkan.h>`, `volk`, `VMA`, and vendor SDK headers never leave `engine/rhi/src/`; upper layers see only strongly typed generational `Handle<T>` values and POD descriptors.
- **Native HDR & standardized coordinates** — linear `Rec.2020` working space, ACES 2.0 / AgX output transforms, right-handed `+Y`-up / `-Z`-forward (`1.0 = 1 m`), Reverse-Z `D32_SFLOAT` (infinite for perspective, finite for orthographic).
- **Explicit non-goals** — no pre-RT legacy GPUs, no OpenGL, no legacy `VkRenderPass`/`VkDescriptorSet` churn, and no X11 support (Wayland-only on Linux for native HDR).

---

## Project Scope & Hardware Verification

### Delivery Summary

Full phase exit criteria, measurements, and audit records live in [docs/roadmap.md](./docs/roadmap.md).

| Track | Scope | State |
| :--- | :--- | :--- |
| **Engine v1 Core (Phases 0–10c)** | Foundation, Core/Platform, Vulkan 1.4 RHI, Render Graph, Mirror-0, Schema/ECS/Cooker, Jolt Physics & Replay, MCP v1 & Luau, Ray-Traced Lighting & HDR, Culling/Cluster LOD/Streaming, Text & UI, Physics Completion, Animation & GPU Skinning, Audio & RT Acoustics, Gameplay Foundations & `kagami_diorama`, Vendor Adapters & Windows Parity, Standalone Shipping Export, Lighting in Motion | **Complete** |
| **Post-10c Engine Extensions** | Orthographic camera ([docs/orthographic.md](./docs/orthographic.md)), stylized toon shading core (S1/S2/S2b/S5/S7 of [RFC 0003](./docs/rfc/0003-stylized-lighting.md)), importance-sampled environment maps, local fog volumes, directional light over flat mirrors ([docs/rendering.md §4.7](./docs/rendering.md#47-directional-light-over-flat-mirrors)), Blender camera track export & linear EXR sequence output | **Complete** |
| **Neural Reconstruction** | Open Image Denoise 3 on every GPU in place of the engine's denoiser, ReSTIR and the super-resolution adapters ([docs/rendering.md §7.4](./docs/rendering.md#74-open-image-denoise-3-upscaleroidn-rhisrcoidncpp)) | **Built** |
| **Phase 11 — Showcase Game** | *Prism Atelier* ([RFC 0004](./docs/rfc/0004-showcase-game.md)): diorama light-routing puzzle game with time-loop echoes (separate repository) | **In progress** |
| **Phase 12 — Kagami Editor** | Component library on Kagami’s retained UI, `kagami_editor` from scene layout to packages, and the generic host `kagami_player` ([RFC 0006](./docs/rfc/0006-editor.md)) | **Built, owner acceptance open** |
| **Deferred / Optional** | Engine v2 (Pure 2D, HD-2D sprites, Box2D v3), NVIDIA `VK_NV_low_latency2` & DLSS-FG (awaiting display-attached NVIDIA GPU), Tier 2 GPU simulation | **Deferred** |

### Hardware & Platform Verification Matrix

| GPU / Platform | Driver | Sync Validation | GPU-AV | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **AMD RX 7900 XT** (Linux) | Mesa RADV 26.2 / 26.3.3 | Pass (0 messages) | Pass (0 messages) | Primary reference GPU; the performance and image gates run here |
| **AMD RX 7900 XT** (Windows build via Proton / gamescope) | Mesa RADV (Vulkan 1.4) | Pass | Pass (RHI, render graph, smoke) | Accepted for 10a/10b; ran the packaged `kagami_diorama`, FSR-FG, `IDXGIOutput6`, WASAPI and XInput. Before the network |
| **Intel Arc B390** (Linux) | Mesa ANV 26.2.8 (loader/layer 1.4.363) | Pass through 7a M7 (Dev + ASan/UBSan) | Pass through M4 + M7 Wayland | M8+ and later phases, and the network, not yet run on ANV; performance informative only |
| **NVIDIA L4** (Linux, headless container) | 580.82.07 | Pass (`release`, DLSS RR) before the network | Blocked ([#154](https://github.com/carrotciallo/kagami/issues/154)) | GPU-AV hangs on visbuffer task/mesh pipeline; no Wayland/display attached |

- **TSan scope**: Instrumented ANV and RADV TSan sweeps found only documented Mesa-internal reports; prebuilt-driver runs retain whole-library suppressions ([docs/tsan-anv.md](./docs/tsan-anv.md)).
- **Unverified scope**: Physical HDR10 display presentation, native Windows GPU runtime / WASAPI / installed Windows IME (a tester's Intel Arc B580 crashes on Windows in first real GPU work, [#231](https://github.com/carrotciallo/kagami/issues/231)), NVIDIA window presentation / `VK_NV_low_latency2` / DLSS-FG, and the network on any GPU but the RX 7900 XT.

---

## Requirements

| Component | Minimum | Notes |
| :--- | :--- | :--- |
| **Compiler** | GCC 14 · Clang 19 · MSVC 19.44 (VS 2022 17.14) | C++23 (`CMAKE_CXX_EXTENSIONS OFF`), `-Werror` / `/WX` |
| **Build Tools** | CMake ≥ 3.30, Ninja | Out-of-source builds via [CMakePresets.json](./CMakePresets.json) |
| **CPU** | x86-64 with AVX2, BMI, LZCNT, and F16C | Required by Jolt Physics |
| **Vulkan Runtime** | Vulkan 1.4 driver + RT & mesh shader extensions | Hardware-RT GPU with ≥ 8 GB VRAM for GPU tests; loader & Khronos validation layers ≥ `1.4.357` |
| **Linux Packages** | `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libxkbcommon-dev`, `libdecor-0-dev`, `libudev-dev`, `libpipewire-0.3-dev`, `libasound2-dev`, `weston` | `weston` runs isolated headless Wayland tests; system `wayland-protocols` < 1.47 falls back to the pinned 1.47 release; CPU protocol tests also require `libwayland-server` |

<details>
<summary><strong>Pinned third-party dependencies & optional vendor SDKs</strong> (fetched by CMake with SHA-256 verification)</summary>

- **Graphics & Shaders**: Slang `v2026.22.1`, Vulkan-Headers & volk `vulkan-sdk-1.4.363.0`, VMA `v3.5.0`, Open Image Denoise 3 (weights and the Vulkan kernels of `ZDisket/oidn3-vulkan`), wayland-protocols `1.47` (fallback)
- **Geometry, Assets & I/O**: cgltf `v1.15`, meshoptimizer `v1.3` (including `clusterlod.h`), stb (`6b5799b`), yyjson `0.13.0`, xxHash `v0.8.4`, AMD CMP_Core `V4.6.0` (offline cooker only), liburing `2.15` (Linux async I/O)
- **Simulation, Input & Scripting**: Jolt Physics `v5.7.0`, ozz-animation `0.17.0`, Recast/Detour `1.6.0`, Luau `0.748`, SDL_GameControllerDB (`f95fbc0`)
- **Audio**: Steam Audio `4.8.1` (DSP sources only), PFFFT (`e0bf595`), libopus `1.6.1`, dr_wav `0.14.6` (cooker only)
- **Text & UI**: HarfBuzz `15.2.0`, SheenBidi `v3.0.0`, libunibreak `8.0.1`, msdfgen `v1.13.1` (core)
- **Testing & Profiling**: doctest `v2.5.3`, Tracy `v0.15.0` (`profile` preset only)
- **Adapted Algorithms**: ACES 2.0 Output Transform (`aces-core`), AgX sigmoid (Godot 4.4)
- **Optional External Vendor SDKs** (never required to build or pass tests): pass `-DKAGAMI_NGX_ROOT=<path>` (Linux, DLSS Ray Reconstruction) or `-DKAGAMI_FSR_SDK_ROOT=<path>` (Windows, FSR frame generation) at configure time.

</details>

---

## Repository Layout & Documentation

```text
.
├── engine/      # L0–L5: core, platform, shader_lib, rhi, physics, animation, audio, navigation,
│                #        render_graph, renderer, render_2d, runtime, agent_mcp
├── shaders/     # Unified Slang (.slang) pass and kernel modules
├── apps/        # kagami_diorama gameplay sample, kagami_mirror0 viewer/MCP host, kagami_editor, kagami_player host for games without C++, common/widgets/ components, kagami_render_demo diagnostics
├── tools/       # kagami_schemac (schema generator), kagami_cook (asset cooker), kagami_export (packager), kagami_tsnc (neural texture codec), blender
├── assets/      # Uncooked sample content (mirror0, acoustics, diorama, HRTF, Noto fonts) & license manifests
├── tests/       # Unit, determinism, Slang ABI, policy/layering, Wayland, and headless Vulkan validation suites
├── cmake/       # Compiler flags, pinned FetchContent deps, Slang rules, policy/notices/strip checks
├── docs/        # Roadmap, subsystem LLDs, RFCs, and diagnostics guides
└── .github/     # Hosted CI workflows (Linux Clang/GCC/ASan/TSan/ship, Windows MSVC dev/ship, clang-format)
```

### Governance & Roadmap

- [ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md) — Authoritative architecture specification and technical guardrails
- [AGENTS.md](./AGENTS.md) — Engineering governance, code-shape rules, and verification requirements
- [CLAUDE.md](./CLAUDE.md) — Quick-reference operational guide and doc routing for Claude Code
- [docs/roadmap.md](./docs/roadmap.md) — Phased delivery plan, exit criteria, and recorded outcomes

### Subsystem Designs (LLDs)

- [docs/prototype.md](./docs/prototype.md) — Phase 4 *Mirror-0* vertical-slice architecture gate
- [docs/render_graph.md](./docs/render_graph.md) — Declarative multi-queue Render Graph
- [docs/data_model.md](./docs/data_model.md) — Schema generator, ECS, cooker, manifests, physics/replay, and Luau scripting
- [docs/input.md](./docs/input.md) — Action-mapped input, gamepad backends, and replay input stream
- [docs/mcp.md](./docs/mcp.md) — MCP control plane: generated tools, capabilities, semantic layout, perception
- [docs/rendering.md](./docs/rendering.md) — Lighting, radiance cache, neural reconstruction, frame generation, HDR, toon, and gates
- [docs/orthographic.md](./docs/orthographic.md) — Orthographic projection, finite Reverse-Z depth, and pass behavior
- [docs/geometry.md](./docs/geometry.md) — Two-phase Hi-Z culling, cluster LOD, TLAS residency, streaming, and 8 GB memory budgets
- [docs/ui.md](./docs/ui.md) — Linear-light UI composition, MSDF text shaping, IME, retained UI, debug overlay
- [docs/physics.md](./docs/physics.md) — Cooked colliders, collision groups, contact events, joints, deterministic queries
- [docs/animation.md](./docs/animation.md) — Pose evaluation, cooked skins & clips, GPU skinning, BLAS refits
- [docs/audio.md](./docs/audio.md) — Real-time mixer, platform outputs, cooked sounds, ray-traced acoustics
- [docs/gameplay.md](./docs/gameplay.md) — Prefabs, levels, animation graphs, IK, cameras, sequences, gameplay audio, navigation
- [docs/editor.md](./docs/editor.md) — User guide of the editor: projects, scenes, assets, documents, play, packages, agents
- [docs/shipping.md](./docs/shipping.md) — Settings, saves, pipeline cache, release stripping, standalone export, notices

### RFCs & Diagnostics

- [docs/rfc/0001-mirror-0-review.md](./docs/rfc/0001-mirror-0-review.md) — Mirror-0 go/no-go review with measured evidence
- [docs/rfc/0002-native-performance.md](./docs/rfc/0002-native-performance.md) — Native-resolution 4K performance baseline and plan (draft)
- [docs/rfc/0003-stylized-lighting.md](./docs/rfc/0003-stylized-lighting.md) — Stylized lighting on the ray-traced path (accepted)
- [docs/rfc/0004-showcase-game.md](./docs/rfc/0004-showcase-game.md) — Showcase game *Prism Atelier* & Phase 9c gameplay foundations (accepted)
- [docs/rfc/0005-neural-denoising.md](./docs/rfc/0005-neural-denoising.md) — Study of a denoiser trained for the engine (superseded)
- [docs/rfc/0006-editor.md](./docs/rfc/0006-editor.md) — Kagami Editor on the engine's own UI (Phase 12)
- [docs/render_demo.md](./docs/render_demo.md) — Offscreen diagnostic demo formats and validation usage
- [docs/tsan-anv.md](./docs/tsan-anv.md) — TSan validation scope and driver-suppression notes

---

## License

Licensed under the [Apache License, Version 2.0](./LICENSE). Every first-party source file carries an `SPDX-License-Identifier: Apache-2.0` header.

Third-party software notices are maintained in [cmake/KagamiNotices.json](./cmake/KagamiNotices.json) (from which exported game packages generate `THIRD_PARTY_NOTICES.txt`); sample content and bundled font licenses are listed in [assets/LICENSES.md](./assets/LICENSES.md).
