# Kagami Engine

[![CI](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml/badge.svg)](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](./LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Vulkan 1.4](https://img.shields.io/badge/Vulkan-1.4-AC162C.svg)

An experimental cross-platform 3D game engine (HD-2D planned for engine v2) written in **C++23** and **Slang**, built from the ground up around hardware ray tracing as the sole lighting truth, end-to-end GPU-driven execution on **Vulkan 1.4**, native wide-gamut HDR, and an agent-native **MCP** control plane.

> **Early Development**: Kagami is built incrementally against strict automated gates ([docs/roadmap.md](./docs/roadmap.md)). Phases 0–10c are complete (through [Mirror-0](./docs/rfc/0001-mirror-0-review.md), physics & deterministic replay, MCP v1 & Luau scripting, full RT lighting / denoising / TAAU / HDR, [geometry scaling & streaming](./docs/geometry.md), [text & UI](./docs/ui.md), [physics completion](./docs/physics.md), and [animation & GPU skinning](./docs/animation.md)). In progress: stylized lighting ([RFC 0003](./docs/rfc/0003-stylized-lighting.md); the toon key light with its Generic, Face and Hair models, its specular response, outlines, depth rim and brows through the hair are done).

### Current Capabilities

- **Ray-traced Vulkan 1.4 renderer**: Mesh-shaded Visibility Buffer, ReSTIR DI, path-traced GI with a world-space radiance cache, specular GI, split-signal denoising, TAAU & dynamic resolution, extended BRDFs & RT refraction, physical sky, froxel fog (up to Ultra grid), and linear `Rec.2020` HDR (ACES 2.0 / AgX / scRGB / HDR10).
- **Deterministic simulation & scripting**: Schema-driven archetype ECS, offline asset cooker with hot reload, double-precision cross-platform deterministic Jolt 3D physics with structural rollback and replay, sandboxed Luau scripting, and action-mapped input with gamepad backends.
- **Animation**: glTF skins and clips, poses bit-identical on every machine, and GPU skinning whose shadows, reflections and motion vectors follow the pose.
- **Agent-native MCP control plane**: Schema-generated, capability-scoped JSON-RPC tools over stdio, frame-boundary scene transactions, physics-validated semantic layout, and luminance perception.
- **Text & UI**: HarfBuzz + SheenBidi text shaping, on-demand MSDF glyphs and a mesh-shaded quad batcher in `engine/render_2d`, plus a retained UI tree (layout, input, IME text fields, drawing); the UI is composited in linear light before the single output encoding.

---

## Status

| Phase | Scope | State |
| :--- | :--- | :--- |
| **0 — Foundation** | CMake presets, zero-warning toolchain, include-layering & SPDX gates, Slang scalar-ABI reflection tests | Done |
| **1 — Core & Platform** | Arenas, generational handles, work-stealing job system, deterministic math/color/PRNG/clock; Win32 & Wayland | Done |
| **2 — RHI** | Narrow Vulkan 1.4 backend (`RayQuery`, mesh shaders, bindless/BDA, BLAS/TLAS, VMA budgets, 2 frames in flight, swapchain, fault breadcrumbs) | Done |
| **3 — Render Graph** | Declarative multi-queue pass graph, automatic `synchronization2` barriers & queue-family transfers, transient aliasing, Tracy CPU/GPU zones | Done |
| **4 — Prototype "Mirror-0"** | Mesh-shaded Visibility Buffer, inline `RayQuery` direct + 1-bounce diffuse GI, ACES 2.0 SDR/HDR10, minimal runtime & stdio MCP server | Done (Go approved) |
| **5a — Schema, ECS & Cooker** | Schema-driven ECS, offline cooker, cooked asset formats, manifest-based runtime loading, and model hot reload | Done |
| **5b — Tier 1 Physics & Replay** | Jolt (double precision, cross-platform deterministic) on the core job system, `CharacterVirtual`, ECS-driven structural rollback, 10-minute 3-run determinism gate | Done |
| **6 — MCP v1 & Scripting** | Schema-generated capability-scoped MCP tools, physics-validated semantic layout, luminance perception, sandboxed Luau host, action-mapped input & gamepads | Done |
| **7a — Lighting, Denoise, TAAU & HDR** | ReSTIR DI, ray-traced GI + radiance cache, specular GI, split-signal denoiser, TAAU & dynamic resolution, extended BRDFs & refraction, physical sky & froxel fog, scRGB & AgX, optical gallery VLM gate ([M0–M9](./docs/rendering.md#13-milestones)) | Done (2026-12-16; limitations in [roadmap](./docs/roadmap.md)) |
| **7b — Culling, Cluster LOD & Streaming** | Two-phase occlusion culling, cluster LOD, TLAS residency, async asset streaming ([docs/geometry.md](./docs/geometry.md)) | Complete (Stress-7b, GPU instance culling, two-phase Hi-Z occlusion, cluster LOD with the raster/RT offset, BLAS compaction, BLAS LODs and distance-only TLAS residency, texture-mip and geometry-page streaming, frame and memory budgets of the 8 GB tier) |
| **8 — Text & UI** | Linear-light UI composition, MSDF text with CJK & RTL shaping, IME, retained UI, debug overlay ([docs/ui.md](./docs/ui.md)) | Done |
| **8b — Tier 1 Physics Completion** | Cooked mesh, hull & compound colliders, physics materials, collision groups, contact events, joints, sweeps & queries for Luau and MCP ([docs/physics.md](./docs/physics.md)) | Done |
| **9a — Animation & GPU Skinning** | glTF skins & clips, deterministic pose evaluation, GPU skinning with per-instance BLAS refits, `Animator` for Luau, MCP & replay ([docs/animation.md](./docs/animation.md)) | Done |
| **9b — Audio & RT Acoustics** | Voice mixer with HRTF, convolution reverb & limiter, PipeWire/ALSA/WASAPI outputs, PCM & Opus sounds, `AudioSource` for Luau, MCP & replay, ray-traced occlusion & reflections ([docs/audio.md](./docs/audio.md)) | Done |
| **9c — Gameplay Foundations** | Prefabs, script events, timers, levels, saved state, animation graphs, root motion, IK, cameras, sequences, gameplay audio, application UI, navigation & a playable gray-box sample ([docs/gameplay.md](./docs/gameplay.md)) | Done |
| **10a — Vendor Adapters & Windows Parity** | FSR 3.1 and optional DLSS super-resolution, DLSS Ray Reconstruction, FSR 4 & XeSS, FSR frame generation, low latency, Windows HDR & TSF text input ([docs/rendering.md](./docs/rendering.md)) | Done (Windows builds run under Proton, not yet on physical Windows; NVIDIA low latency and DLSS frame generation deferred) |
| **10b — Export** | Standalone Windows & Linux packages ([docs/shipping.md](./docs/shipping.md)) | Done (the Windows package runs under Proton, not yet on physical Windows) |
| **10c — Lighting & Denoising in Motion** | Clean direct and sky light, shadows that follow moving characters, lower lighting and denoiser cost | Done |
| **11 — Showcase Game** | "Prism Atelier" ([RFC 0004](./docs/rfc/0004-showcase-game.md)): diorama light-routing puzzle game with time-loop echoes, exportable as standalone Windows & Linux builds | Planned |
| **Engine v2 — 2D, HD-2D & Box2D** | Sprites in RT lighting, pure-2D mode, Box2D physics | Deferred (after Phase 11) |

### Hardware Verification Matrix

| GPU / Platform | Driver | Sync Validation | GPU-AV | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **AMD RX 7900 XT** (Linux) | Mesa RADV 26.2 (Vulkan 1.4) | Pass (0 messages) | Pass (0 messages) | Primary reference GPU; full GPU & quality gates run here |
| **Intel Arc B390** (Linux) | Mesa ANV 26.2.8 (loader/layer 1.4.363) | Pass through M7 (Dev + ASan/UBSan) | Pass through M4 + M7 Wayland | M8+ additions not yet rerun on ANV; performance informative only |
| **NVIDIA L4** (Linux, headless container) | 580.82.07 | Pass (`release`, 13 CTest entries, 0 messages) | Blocked ([#154](https://github.com/carrotciallo/kagami/issues/154)) | GPU-AV hangs on visbuffer task/mesh pipeline; no Wayland present in container |

- **TSan scope**: Instrumented ANV and RADV TSan sweeps found only documented Mesa-internal reports; prebuilt-driver runs retain whole-library suppressions ([docs/tsan-anv.md](./docs/tsan-anv.md)).
- **Unverified scope**: Physical-display and HDR10 presentation, NVIDIA window presentation, and native Windows GPU runtime remain unverified.

---

## Design Principles & Non-Goals

- **Ray tracing is the sole lighting truth** — no cascaded shadow maps, baked lightmaps, SSAO, SSR, or raster-captured reflection probes.
- **Single-source shaders** — Slang compiled offline to SPIR-V 1.6 with `-fvk-use-scalar-layout`; shared C++/Slang structs in `shader_lib` are cross-checked against Slang reflection in tests.
- **Hard RHI encapsulation** — `<vulkan/vulkan.h>` and vendor SDK headers never leave `engine/rhi/src/`; upper layers see only strongly typed generational `Handle<T>` values and POD descriptors.
- **Strict acyclic layering** — enforced by an automated include-graph check in CI (`repo.layering`).
- **Native HDR & standardized coordinates** — linear `Rec.2020` working space, ACES 2.0 DRT, right-handed `+Y`-up / `-Z`-forward (`1.0 = 1 m`), Infinite Reverse-Z (`D32_SFLOAT`).
- **Explicit non-goals** — no pre-RT legacy GPUs, no OpenGL, no legacy `VkRenderPass`/`VkDescriptorSet` churn, and no X11 support (Wayland-only on Linux for native HDR).

---

## Architecture

Dependencies flow strictly top-to-bottom. Same-layer edges are forbidden except `platform -> core` and `shader_lib -> core`.

```text
L5  engine/agent_mcp      [done]         Schema-generated MCP tools, capability scoping, semantic layout, perception
 ↓
L4  engine/runtime        [done]         Archetype ECS, cooked assets, hot reload, physics sync, replay, Luau, actions
 ↓
L3  engine/renderer       [done]         VisBuffer, RT lighting, denoise/TAAU, HDR, cluster LOD, culling & streaming (HD-2D in v2)
    engine/render_2d      [done]         Text shaping, on-demand MSDF glyph atlas, retained UI tree, UI quad batcher (sprites in v2)
 ↓
L2  engine/render_graph   [done]         Multi-queue pass graph, barrier derivation, transient aliasing
 ↓
L1  engine/rhi            [done]         Narrow Vulkan 1.4 backend (BDA/bindless, BLAS/TLAS, HDR swapchain)
    engine/physics        [done]         Tier 1 CPU physics (Jolt 3D; Box2D v3 2D in engine v2)
    engine/animation      [done]         CPU pose evaluation (ozz-animation)
    engine/audio          [done]         Voice mixer, Steam Audio DSP, Opus
    engine/navigation     [done]         Navigation mesh tiles & paths (Recast/Detour)
 ↓
L0  engine/core           [done]         Arenas, generational handles, job system, math/color, PRNG/clock
    engine/platform       [done]         Win32, Wayland, input, gamepads, filesystem
    engine/shader_lib     [done]         Header-only C++23 / Slang scalar-layout ABI structs
```

---

## Requirements

| Component | Minimum | Notes |
| :--- | :--- | :--- |
| **Compiler** | GCC 14 · Clang 19 · MSVC 19.44 (VS 2022 17.14) | C++23 (`CMAKE_CXX_EXTENSIONS OFF`), `-Werror` / `/WX` |
| **Build Tools** | CMake ≥ 3.30, Ninja | Out-of-source builds via [CMakePresets.json](./CMakePresets.json) |
| **CPU** | x86-64 with AVX2, BMI, LZCNT, and F16C | Required by Jolt Physics |
| **Vulkan Runtime** | Vulkan 1.4 driver + RT & mesh shader extensions | Hardware-RT GPU with ≥ 8 GB VRAM for GPU tests; loader & Khronos validation layers ≥ `1.4.357` |
| **Linux Packages** | `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libxkbcommon-dev`, `libdecor-0-dev`, `libpipewire-0.3-dev`, `libasound2-dev`, `weston` | `weston` runs private headless Wayland tests; system `wayland-protocols` < 1.47 falls back to the pinned 1.47 release for color-management v2; CPU protocol tests also need `libwayland-server` |

<details>
<summary><strong>Pinned third-party dependencies</strong> (fetched automatically by CMake with SHA-256 verification; no manual <code>slangc</code> install needed)</summary>

- **Graphics & Shaders**: Slang `v2026.22.1`, Vulkan-Headers & volk `vulkan-sdk-1.4.363.0`, VMA `v3.5.0`, AMD FidelityFX SDK `v1.1.4` (FSR 3.1 shader headers only), wayland-protocols `1.47` (fallback)
- **Geometry & Assets**: cgltf `v1.15`, meshoptimizer `v1.3` (including `clusterlod.h`), stb (pinned commit), yyjson `0.13.0`, xxHash `v0.8.4`, AMD CMP_Core `V4.6.0` (offline cooker only)
- **Simulation, Input & Scripting**: Jolt Physics `v5.7.0`, ozz-animation `0.17.0`, Recast/Detour `1.6.0`, Luau `0.748`, SDL_GameControllerDB (pinned commit)
- **Audio**: Steam Audio `4.8.1` (DSP sources only), PFFFT (pinned commit), libopus `1.6.1`, dr_wav `0.14.6` (cooker)
- **Text & UI**: HarfBuzz `15.2.0`, SheenBidi `v3.0.0`, libunibreak `8.0.1`, msdfgen `v1.13.1` (core), Dear ImGui `v1.93.1` (debug overlay, not in release builds)
- **Testing & Profiling**: doctest `v2.5.3`, optional Tracy `v0.15.0` (`profile` preset)

</details>

---

## Quickstart

### Build & Test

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

All presets in [CMakePresets.json](./CMakePresets.json):

| Preset | Platform | Purpose |
| :--- | :--- | :--- |
| `dev` | Linux | Clang Debug + `clang-tidy` |
| `asan` | Linux | Clang Debug + ASan + UBSan |
| `tsan` | Linux | Clang RelWithDebInfo + TSan |
| `gcc-dev` | Linux | GCC Debug |
| `release` | Linux | Clang Release |
| `profile` | Linux | Clang RelWithDebInfo + Tracy |
| `mingw-cross` | Linux | MinGW-w64 cross-compile (tests run under Wine) |
| `msvc-dev` | Windows | MSVC Debug |
| `ship`, `msvc-ship` | Linux, Windows | Packages of games for players, no tests |

### Mirror-0 Viewer & MCP Server

Sample glTF models are fetched automatically at configure time (SHA-256 pinned):

```bash
# Cook Mirror-0 assets (also built automatically with the viewer target)
cmake --build build/dev --target kagami_mirror0_assets

# Interactive window (add --hdr for HDR10; F3 shows frame, pass and memory statistics)
build/dev/apps/kagami_mirror0

# Offscreen JSON-RPC MCP server on stdin/stdout
build/dev/apps/kagami_mirror0 --offscreen --mcp

# The same, and clients may save scenes below an existing directory
build/dev/apps/kagami_mirror0 --offscreen --mcp --project /path/to/project
```

### Asset Cooking, Benchmarks & Gallery Capture

```bash
# Watch and hot-reload cooked assets
build/dev/tools/kagami_cook --source assets/mirror0 --out build/dev/assets/mirror0 \
  --search-path build/dev/_deps/kagami_sample_models --watch
build/dev/apps/kagami_mirror0 --assets build/dev/assets/mirror0

# A4 timing & memory gate (1440p output, internal <= 1080p) and quality/memory tiers
build/release/apps/kagami_mirror0 --perf --frames 400
build/release/apps/kagami_mirror0 --quality medium --memory 12gb

# Stress-7b G-budget gate: replay the walk camera path (docs/geometry.md §2)
cmake --build build/release --target kagami_stress7b_assets
build/release/apps/kagami_mirror0 --perf --frames 2060 --camera-path walk \
  --assets build/release/assets/stress7b --scene stress7b

# Capture Converge 4096 + Temporal 64 gallery PNGs (docs/rendering.md §15)
build/release/apps/kagami_mirror0 --capture /tmp/kagami-gallery
cmake --build build/dev --target kagami_gallery_assets
build/dev/apps/kagami_mirror0 --assets build/dev/assets/gallery --scene gallery_metals --capture /tmp/kagami-gallery

# Ray-traced acoustics: a turning door between a room and a hall with music (docs/audio.md §7)
cmake --build build/dev --target kagami_acoustics_assets
build/dev/apps/kagami_mirror0 --assets build/dev/assets/acoustics --scene acoustics

# Gray-box gameplay sample: two short levels from scripts and data (docs/gameplay.md §11)
cmake --build build/dev --target kagami_diorama kagami_diorama_assets
build/dev/apps/kagami_diorama

# Its package for players, with notices and credits, in build/ship/packages (docs/shipping.md §7)
cmake --preset ship && cmake --build --preset ship
```

### GPU Validation, Wayland & Diagnostics

- **GPU tests**: Skip cleanly (`exit 77`) when no capable Vulkan 1.4 RT GPU is present; set `KAGAMI_REQUIRE_GPU=1` to fail instead.
- **Validation passes**: GPU suites run under Synchronization Validation (`*.sync`) and, except image-quality gates (`gpu-quality`), GPU-Assisted Validation (`*.gpuav`) with zero-message enforcement. Sanitizer presets run `*.sync` only.
- **Parallelism & caches**: GPU tests acquire one of two locks (`ctest -j2` runs two concurrently; `apps.mirror0.perf` holds both). Set `KAGAMI_GPUAV_SERIAL_PIPELINES=1` to serialize pipeline compilation under GPU-AV. Mesa shader caches and Converge references are stored under `build/`.
- **Live Wayland tests**: Headless tests run in an isolated Weston instance by default. Opt into the active desktop session with:
  ```bash
  ctest --test-dir build/dev -L live --output-on-failure
  ```
- **Offscreen diagnostic demo**: `build/dev/apps/kagami_render_demo --validation sync` renders a fixed glTF model and exports SDR color, entity IDs, Reverse-Z depth, and per-pass timings to a new temporary directory (details in [docs/render_demo.md](./docs/render_demo.md)).

### Formatting

CI enforces `clang-format` `23.1.4`:

```bash
git ls-files '*.hpp' '*.cpp' '*.h' '*.c' | xargs clang-format --dry-run --Werror
```

---

## Repository Layout & Documentation

```text
.
├── engine/      # L0–L5 modules: core, platform, shader_lib, rhi, physics, render_graph, renderer, render_2d, runtime, agent_mcp
├── shaders/     # Unified Slang (.slang) pass and kernel modules
├── apps/        # kagami_mirror0 viewer, kagami_diorama gameplay sample and kagami_render_demo offscreen diagnostics
├── tools/       # Schema generator (schemac), offline cooker, exporter of packages, camera track export from Blender, optional Python denoiser training scripts
├── assets/      # Source-format sample scenes (Mirror-0, acoustics, diorama), default HRTF; bundled Noto fonts
├── tests/       # Unit, determinism, Slang ABI, layering, Wayland, and headless Vulkan validation suites (goldens in tests/data/)
├── cmake/       # Compiler flags, pinned FetchContent deps, Slang rules, layering, SPDX, notices and strip checks
├── docs/        # Roadmap, subsystem LLDs, RFCs, and diagnostics guides
└── .github/     # Hosted CI workflows (Linux Clang/GCC + Windows MSVC + clang-format)
```

### Governance & Roadmap

- [ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md) — Authoritative architecture specification and conventions
- [AGENTS.md](./AGENTS.md) — Engineering governance, code-shape rules, and verification requirements
- [docs/roadmap.md](./docs/roadmap.md) — Phased delivery plan, exit criteria, and recorded outcomes

### Subsystem Designs (LLDs)

- [docs/prototype.md](./docs/prototype.md) — Phase 4 *Mirror-0* vertical-slice architecture gate
- [docs/render_graph.md](./docs/render_graph.md) — Declarative Render Graph design
- [docs/data_model.md](./docs/data_model.md) — Phase 5a schema, cooker & runtime assets; Phase 5b physics & replay; Luau scripting
- [docs/input.md](./docs/input.md) — Action-mapped input, gamepad backends, and replay input stream
- [docs/mcp.md](./docs/mcp.md) — Phase 6 MCP control plane: tools, capabilities, semantic layout, perception
- [docs/rendering.md](./docs/rendering.md) — Phase 7a rendering LLD: ReSTIR, radiance cache, denoiser, TAAU, HDR, and gates
- [docs/geometry.md](./docs/geometry.md) — Phase 7b LLD: Hi-Z culling, cluster LOD, TLAS residency, streaming, and memory budgets
- [docs/physics.md](./docs/physics.md) — Phase 8b LLD: collision groups, cooked colliders, contact events, joints, queries
- [docs/animation.md](./docs/animation.md) — Phase 9a LLD: pose evaluation, cooked skins & clips, GPU skinning, gates
- [docs/gameplay.md](./docs/gameplay.md) — Phase 9c LLD: scripts, prefabs, levels, animation graphs, cameras, gameplay audio, gates
- [docs/shipping.md](./docs/shipping.md) — Phase 10b LLD: settings, save files, pipeline cache, export, notices, gates
- [docs/audio.md](./docs/audio.md) — Phase 9b LLD: mixer, outputs, cooked sounds, ray-traced acoustics, gates
- [docs/ui.md](./docs/ui.md) — Phase 8 LLD: linear-light UI composition, MSDF text & layout, IME, retained UI, debug overlay

### RFCs & Diagnostics

- [docs/rfc/0001-mirror-0-review.md](./docs/rfc/0001-mirror-0-review.md) — Mirror-0 go/no-go review with measured evidence
- [docs/rfc/0002-native-performance.md](./docs/rfc/0002-native-performance.md) — Native-resolution performance: baseline, 4K targets, and plan (draft)
- [docs/rfc/0003-stylized-lighting.md](./docs/rfc/0003-stylized-lighting.md) — Stylized lighting on the ray-traced path (accepted)
- [docs/rfc/0004-showcase-game.md](./docs/rfc/0004-showcase-game.md) — Showcase game "Prism Atelier" & Phase 9c gameplay foundations (accepted)
- [docs/rfc/0005-neural-denoising.md](./docs/rfc/0005-neural-denoising.md) — Learned denoiser research track: cost model, dataset, baseline, and gates (draft)
- [docs/render_demo.md](./docs/render_demo.md) — Offscreen diagnostic demo formats and validation usage
- [docs/tsan-anv.md](./docs/tsan-anv.md) — TSan validation scope and driver-suppression notes

---

## License

Licensed under the [Apache License, Version 2.0](./LICENSE). Every source file carries an `SPDX-License-Identifier: Apache-2.0` header.

Third-party software and its licenses are listed in [cmake/KagamiNotices.json](./cmake/KagamiNotices.json), from which packages of games get their `THIRD_PARTY_NOTICES.txt`; sample content and bundled fonts in [assets/LICENSES.md](./assets/LICENSES.md).
