# Kagami Engine

[![CI](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml/badge.svg)](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](./LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Vulkan 1.4](https://img.shields.io/badge/Vulkan-1.4-AC162C.svg)

A cross-platform 3D game engine written in **C++23** and **Slang**, built from the ground up with hardware ray tracing as the sole lighting truth on **Vulkan 1.4**, native wide-gamut HDR, deterministic simulation and replay, standalone game packaging, and an agent-native **MCP** control plane.

> **Status**: Engine v1 core milestones (**Phases 0–10c**), orthographic views, stylized toon shading core, importance-sampled environment maps, local fog volumes, and flat-mirror directional light reflection are complete and verified against automated gates ([docs/roadmap.md](./docs/roadmap.md)). Active/planned work centers on the Phase 11 showcase game *Prism Atelier* ([RFC 0004](./docs/rfc/0004-showcase-game.md), separate repository) and the acceptance of the Phase 12 Kagami Editor ([user guide](./docs/editor.md), [RFC 0006](./docs/rfc/0006-editor.md)); Pure 2D, HD-2D, and Box2D are deferred to engine v2.

---

## Capabilities

- **Ray-Traced Rendering & Wide-Gamut HDR**: Mesh-shaded Visibility Buffer, ReSTIR DI with separate sun/sky sampling, importance-sampled environment maps, path-traced GI with a world-space radiance cache, specular GI and RT reflections, split-signal spatiotemporal denoising, extended PBR (clearcoat, sheen, anisotropy, iridescence, SSS, ray-visible decals, RT refraction/TIR/dispersion, directional light over flat mirrors), physical sky, froxel volumetric fog & local fog volumes (boxes/ellipsoids), perspective and orthographic projections, stylized toon shading (Generic, Face SDF, Hair, specular response, outlines, depth rim, brows through hair), linear post-processing (auto-exposure, bloom, lens glare/flare, DoF/tilt-shift, motion blur, vignette), and linear `Rec.2020` output (ACES 2.0, AgX, SDR, HDR10, scRGB).
- **Geometry Scaling, Streaming & Upscaling**: GPU instance culling, two-phase Hi-Z occlusion culling, cluster LOD, BLAS compaction and LODs, distance-only TLAS residency, async texture-mip and geometry-page streaming budgeted to an 8 GB VRAM tier, portable Vulkan 1.4 TSNC neural texture set compression (`.ktsnc` codec + runtime GPU decoding and mip generation); built-in TAAU with dynamic resolution, FSR 3.1, optional FSR 4 / DLSS SR & Ray Reconstruction / XeSS SR, FSR frame generation (with post-FG UI composition), and `VK_AMD_anti_lag`.
- **Deterministic Simulation, Physics & Animation**: Schema-driven archetype ECS (`kagami_schemac`), cross-platform deterministic double-precision Jolt 3D physics with structural rollback, 100 km world coordinates, cooked mesh/hull/compound colliders, joints, sensors, and `.krpl` replay; deterministic ozz-animation pose evaluation, GPU skinning with per-instance BLAS refits, animation state graphs, root motion, and IK.
- **Gameplay Systems & RT Acoustics**: Sandboxed Luau scripting, prefabs, timers, level transitions, versioned save/load, Recast/Detour deterministic navigation meshes, camera rigs, sequences (with Blender camera track export and linear EXR capture), action-mapped input with gamepad hot-plug; lock-free real-time audio mixer (PipeWire/ALSA/WASAPI), Steam Audio HRTF & convolution reverb, Opus decoding, gameplay buses/cues/music, and ray-traced acoustic occlusion and reflections against the engine TLAS.
- **Text, Linear-Light UI & Standalone Shipping**: HarfBuzz + SheenBidi + libunibreak shaping, on-demand MSDF glyph atlas (Latin, CJK, Arabic, Hebrew), Wayland (`text-input-v3`) and Windows (TSF + IMM32) IME, retained UI tree composited in linear light before output encoding; incremental offline asset cooker (`kagami_cook`) with hot reload, and standalone Linux/Windows package export (`kagami_export`) with release stripping and generated license notices/credits.
- **Editor**: `kagami_editor` on the engine's own UI: scenes with undo and byte-stable saving, gizmos, prefabs with overrides, asset import and background cooking, material assets, sequence, animation-graph and UI document editors, play in the viewport, agents that join over MCP, and packages for games without C++ (`kagami_player`).
- **Agent-Native MCP Control Plane**: Schema-generated, capability-scoped JSON-RPC tools over stdio or the editor's local socket, deterministic frame-boundary scene transactions with rollback, physics-validated semantic layout primitives, false-color luminance and nit-percentile perception, and VisBuffer picking.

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
# A4 timing & memory gate (1440p output, internal <= 1080p) and quality/memory tiers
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
L3  engine/renderer       VisBuffer, RT lighting, denoise/upscale/FG, HDR, culling, cluster LOD, streaming, toon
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
| **Engine v1 Core (Phases 0–10c)** | Foundation, Core/Platform, Vulkan 1.4 RHI, Render Graph, Mirror-0, Schema/ECS/Cooker, Jolt Physics & Replay, MCP v1 & Luau, Full RT Lighting/Denoise/TAAU/HDR, Culling/Cluster LOD/Streaming, Text & UI, Physics Completion, Animation & GPU Skinning, Audio & RT Acoustics, Gameplay Foundations & `kagami_diorama`, Vendor Adapters & Windows Parity, Standalone Shipping Export, Lighting & Denoising in Motion | **Complete** |
| **Post-10c Engine Extensions** | Orthographic camera ([docs/orthographic.md](./docs/orthographic.md)), stylized toon shading core (S1/S2/S2b/S5/S7 of [RFC 0003](./docs/rfc/0003-stylized-lighting.md)), importance-sampled environment maps, local fog volumes, directional light over flat mirrors ([docs/rendering.md §4.7](./docs/rendering.md#47-directional-light-over-flat-mirrors)), Blender camera track export & linear EXR sequence output | **Complete** |
| **Phase 11 — Showcase Game** | *Prism Atelier* ([RFC 0004](./docs/rfc/0004-showcase-game.md)): diorama light-routing puzzle game with time-loop echoes (separate repository) | **In progress** |
| **Phase 12 — Kagami Editor** | Component library on Kagami’s retained UI, `kagami_editor` from scene layout to packages, and the generic host `kagami_player` ([RFC 0006](./docs/rfc/0006-editor.md)) | **Built, owner acceptance open** |
| **Deferred / Optional** | Engine v2 (Pure 2D, HD-2D sprites, Box2D v3), NVIDIA `VK_NV_low_latency2` & DLSS-FG (awaiting display-attached NVIDIA GPU), Tier 2 GPU simulation, Research Tracks ([RFC 0005](./docs/rfc/0005-neural-denoising.md)) | **Deferred** |

### Hardware & Platform Verification Matrix

| GPU / Platform | Driver | Sync Validation | GPU-AV | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **AMD RX 7900 XT** (Linux) | Mesa RADV 26.2 / 26.3.3 | Pass (0 messages) | Pass (0 messages) | Primary reference GPU; full GPU, performance, acoustics, and VLM quality gates run here |
| **AMD RX 7900 XT** (Windows build via Proton / gamescope) | Mesa RADV (Vulkan 1.4) | Pass | Pass (RHI, render graph, smoke) | Accepted for 10a/10b; runs `kagami_diorama` packaged Windows build, FSR 4, XeSS, FSR-FG, `IDXGIOutput6`, WASAPI, XInput (FSR 4 vendor shaders emit layer notices) |
| **Intel Arc B390** (Linux) | Mesa ANV 26.2.8 (loader/layer 1.4.363) | Pass through 7a M7 (Dev + ASan/UBSan) | Pass through M4 + M7 Wayland | M8+ and later phases not yet rerun on ANV; performance informative only |
| **NVIDIA L4** (Linux, headless container) | 580.82.07 | Pass (`release`, DLSS SR/RR, FSR 3.1) | Blocked ([#154](https://github.com/carrotciallo/kagami/issues/154)) | GPU-AV hangs on visbuffer task/mesh pipeline; no Wayland/display attached |

- **TSan scope**: Instrumented ANV and RADV TSan sweeps found only documented Mesa-internal reports; prebuilt-driver runs retain whole-library suppressions ([docs/tsan-anv.md](./docs/tsan-anv.md)).
- **Unverified scope**: Physical HDR10 display presentation, native Windows GPU runtime / WASAPI / installed Windows IME (a tester's Intel Arc B580 crashes on Windows in first real GPU work, [#231](https://github.com/carrotciallo/kagami/issues/231)), NVIDIA window presentation / `VK_NV_low_latency2` / DLSS-FG, and vendor upscalers on Intel GPUs.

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

- **Graphics & Shaders**: Slang `v2026.22.1`, Vulkan-Headers & volk `vulkan-sdk-1.4.363.0`, VMA `v3.5.0`, AMD FidelityFX SDK `v1.1.4` (FSR 3.1 shader headers), wayland-protocols `1.47` (fallback)
- **Geometry, Assets & I/O**: cgltf `v1.15`, meshoptimizer `v1.3` (including `clusterlod.h`), stb (`6b5799b`), yyjson `0.13.0`, xxHash `v0.8.4`, AMD CMP_Core `V4.6.0` (offline cooker only), liburing `2.15` (Linux async I/O)
- **Simulation, Input & Scripting**: Jolt Physics `v5.7.0`, ozz-animation `0.17.0`, Recast/Detour `1.6.0`, Luau `0.748`, SDL_GameControllerDB (`f95fbc0`)
- **Audio**: Steam Audio `4.8.1` (DSP sources only), PFFFT (`e0bf595`), libopus `1.6.1`, dr_wav `0.14.6` (cooker only)
- **Text & UI**: HarfBuzz `15.2.0`, SheenBidi `v3.0.0`, libunibreak `8.0.1`, msdfgen `v1.13.1` (core)
- **Testing & Profiling**: doctest `v2.5.3`, Tracy `v0.15.0` (`profile` preset only)
- **Adapted Algorithms**: ACES 2.0 Output Transform (`aces-core`), AgX sigmoid (Godot 4.4)
- **Optional External Vendor SDKs** (never required to build or pass tests): pass `-DKAGAMI_NGX_ROOT=<path>` (Linux DLSS SR/RR), `-DKAGAMI_FSR_SDK_ROOT=<path>` (Windows FSR 4 / FSR-FG), or `-DKAGAMI_XESS_ROOT=<path>` (Windows XeSS SR) at configure time.

</details>

---

## Repository Layout & Documentation

```text
.
├── engine/      # L0–L5: core, platform, shader_lib, rhi, physics, animation, audio, navigation,
│                #        render_graph, renderer, render_2d, runtime, agent_mcp
├── shaders/     # Unified Slang (.slang) pass and kernel modules
├── apps/        # kagami_diorama gameplay sample, kagami_mirror0 viewer/MCP host, kagami_editor, kagami_player host for games without C++, common/widgets/ components, kagami_render_demo diagnostics
├── tools/       # kagami_schemac (schema generator), kagami_cook (asset cooker), kagami_export (packager), kagami_tsnc (neural texture codec), blender, denoiser_train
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
- [docs/rendering.md](./docs/rendering.md) — Lighting, ReSTIR, radiance cache, denoiser, TAAU, vendor upscalers/FG, HDR, toon, and gates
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
- [docs/rfc/0005-neural-denoising.md](./docs/rfc/0005-neural-denoising.md) — Learned denoiser research track (draft)
- [docs/rfc/0006-editor.md](./docs/rfc/0006-editor.md) — Kagami Editor on the engine's own UI (Phase 12)
- [docs/render_demo.md](./docs/render_demo.md) — Offscreen diagnostic demo formats and validation usage
- [docs/tsan-anv.md](./docs/tsan-anv.md) — TSan validation scope and driver-suppression notes

---

## License

Licensed under the [Apache License, Version 2.0](./LICENSE). Every first-party source file carries an `SPDX-License-Identifier: Apache-2.0` header.

Third-party software notices are maintained in [cmake/KagamiNotices.json](./cmake/KagamiNotices.json) (from which exported game packages generate `THIRD_PARTY_NOTICES.txt`); sample content and bundled font licenses are listed in [assets/LICENSES.md](./assets/LICENSES.md).
