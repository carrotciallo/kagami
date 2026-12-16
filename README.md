# Kagami Engine

[![CI](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml/badge.svg)](https://github.com/carrotciallo/kagami/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](./LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Vulkan 1.4](https://img.shields.io/badge/Vulkan-1.4-AC162C.svg)

An experimental cross-platform 3D game engine (HD-2D planned for engine v2) written in **C++23** and **Slang**, architected from the ground up around hardware ray tracing as the sole lighting truth, end-to-end GPU-driven execution on **Vulkan 1.4**, native wide-gamut HDR, and an agent-native **MCP** control plane.

> **Early Development**: Kagami is built incrementally against strict automated gates ([docs/roadmap.md](./docs/roadmap.md)). Subsystems through Phase 4 (*Mirror-0*, [go/no-go approved](./docs/rfc/0001-mirror-0-review.md)) are complete. Phases 5a (Schema, ECS & Cooker), 5b (Tier 1 Physics & Deterministic Replay) and 6 (MCP Control Plane v1 & Scripting) are complete. Phase 7a (Lighting Quality, Denoising, TAAU & Full HDR) is complete: milestones M0–M9 of the [rendering LLD](./docs/rendering.md#13-milestones) passed their gates, including the optical gallery's VLM gate; known limitations are listed in the [roadmap outcome](./docs/roadmap.md). Next: Phase 7b (culling, cluster LOD, TLAS residency and streaming; [geometry.md](./docs/geometry.md)), now in progress: B0's RHI and renderer prerequisites (#210, #211) have landed; its Stress-7b scene (#206, #212) and baseline measurements are pending.

---

## Status

| Phase | Scope | State |
| :--- | :--- | :--- |
| **0 — Foundation** | CMake presets, zero-warning toolchain, include-layering & SPDX gates, Slang scalar-ABI reflection tests | Done |
| **1 — Core & Platform** | Arenas, generational handles, work-stealing job system, deterministic math/color/PRNG/clock; Win32 & Wayland | Done |
| **2 — RHI** | Narrow Vulkan 1.4 backend (`RayQuery`, mesh shaders, bindless/BDA, BLAS/TLAS, VMA budgets, 2 frames in flight, swapchain, fault breadcrumbs) | Done |
| **3 — Render Graph** | Declarative multi-queue pass graph, automatic `synchronization2` barriers & queue-family transfers, transient aliasing, Tracy CPU/GPU zones | Done |
| **4 — Prototype "Mirror-0"** | Mesh-shaded Visibility Buffer, inline `RayQuery` direct + 1-bounce diffuse GI, ACES 2.0 SDR/HDR10, minimal runtime & stdio MCP server | Done (Go approved) |
| **5a — Schema, ECS & Cooker** | Schema-driven ECS, offline cooker, cooked asset formats, manifest-based runtime loading and model hot reload | Implementation, audit remediation and hosted CI complete |
| **5b — Tier 1 Physics & Deterministic Replay** | Jolt (double precision, cross-platform deterministic) on the core job system, `CharacterVirtual`, ECS-driven structural rollback, replay sessions with a 10-minute 3-run determinism gate | Done |
| **6 — MCP Control Plane v1 & Scripting** | Schema-generated, capability-scoped MCP tools, physics-validated semantic layout, luminance perception, sandboxed Luau host, action-mapped input with gamepad backends | Done |
| **7a — Lighting Quality, Denoising, TAAU & Full HDR** | ReSTIR DI/GI with a world-space radiance cache, specular GI, split-signal denoiser, TAAU & dynamic resolution, extended BRDFs & RT refraction, physical sky & froxel fog, scRGB & AgX | Done (2026-12-16): M0–M9 (reference path tracer, lights & sky, ReSTIR DI/GI, denoiser, TAAU & dynamic resolution, extended BRDFs & refraction, froxel fog with an Ultra grid, HDR & post, optical gallery with VLM gate); known limitations in docs/roadmap.md |
| **7b — Culling, Cluster LOD & Streaming** | Two-phase occlusion culling, cluster LOD, TLAS residency, async asset streaming ([geometry.md](./docs/geometry.md)) | In progress: B0 (RHI and renderer prerequisites landed; Stress-7b scene and baseline pending) |
| **8–10b — Text & UI, Animation, Audio, Export** | CJK text & retained UI, GPU skinning, Steam Audio, gameplay foundations (physics completion, navigation, cameras), Windows parity & standalone export | Planned |
| **11 — Showcase Game** | "Prism Atelier" ([RFC 0004](./docs/rfc/0004-showcase-game.md)): a diorama light-routing puzzle game with time-loop echoes, demonstrating all mandatory engine features, exportable as standalone Windows & Linux builds | Planned |
| **Engine v2 — Pure 2D, HD-2D & Box2D** | Sprites in RT lighting, pure-2D mode, Box2D physics | Deferred (after Phase 11) |

**Hardware verification scope**: GPU suites pass with zero messages under both Khronos Synchronization Validation and GPU-Assisted Validation on an AMD RX 7900 XT (Linux, Mesa RADV 26.2, Vulkan 1.4). On an Intel Arc B390 (Linux, Mesa ANV 26.2.8, Vulkan loader/layer 1.4.363), Phase 7a M0–M4 passed the `dev` split Sync/GPU-AV suites (26 CTest entries across two invocations) and ASan/UBSan Sync suites (15 entries), with zero validation messages ([#29](https://github.com/carrotciallo/kagami/issues/29)). M5 Gate T, TAAU D-b and scale-change checks passed focused Sync validation ([#37](https://github.com/carrotciallo/kagami/issues/37)). The suspected ANV lighting-time tail after M5 was traced to a static-light history bug (fixed in #61); no ANV-specific tail remained reproducible ([#39](https://github.com/carrotciallo/kagami/issues/39), closed). The M5–M7 changes passed the Sync sweep on Dev and ASan/UBSan and GPU-AV Wayland on the B390 ([#79](https://github.com/carrotciallo/kagami/issues/79), closed); the M8 additions after it were not rerun on ANV. Instrumented ANV and RADV TSan sweeps found only the documented Mesa-internal reports; prebuilt-driver runs retain whole-library suppressions, which limit visibility into driver-adjacent races ([TSan scope](./docs/tsan-anv.md)). Intel performance is informative; AMD reference deadlines are not enforced on Intel. On an NVIDIA L4 (Linux, driver 580.82.07, headless container), the `release` Sync GPU suites pass with zero validation messages (13 CTest entries); GPU-AV on the visbuffer task/mesh pipeline hangs there ([#154](https://github.com/carrotciallo/kagami/issues/154)), and window/present tests could not run because the container has no NVIDIA Wayland present support. Physical-display and HDR10 presentation, NVIDIA presentation, and native Windows GPU runtime remain unverified.

---

## Design Principles & Non-Goals

- **Ray tracing is the sole lighting truth** — no cascaded shadow maps, baked lightmaps, SSAO, SSR, or raster-captured reflection probes.
- **Single-source shaders** — Slang compiled offline to SPIR-V 1.6 with `-fvk-use-scalar-layout`; shared C++/Slang structs in `shader_lib` are cross-checked against Slang reflection in tests.
- **Hard RHI encapsulation** — `<vulkan/vulkan.h>` and vendor SDK headers never leave `engine/rhi/src/`; upper layers see only strongly typed generational `Handle<T>` values and POD descriptors.
- **Strict acyclic layering** — enforced by an automated include-graph check in CI (`repo.layering`).
- **Native HDR & standardized coordinates** — linear `Rec.2020` working space, ACES 2.0 DRT, right-handed `+Y`-up / `-Z`-forward (`1.0 = 1 m`), Infinite Reverse-Z (`D32_SFLOAT`).
- **Explicit non-goals**: no pre-RT legacy GPUs, no OpenGL, no legacy `VkRenderPass`/`VkDescriptorSet` churn, and no X11 support (Wayland-only on Linux for native HDR).

---

## Architecture

Dependencies flow strictly top-to-bottom. Same-layer edges are forbidden except `platform -> core` and `shader_lib -> core`.

```text
L5  engine/agent_mcp      [Phase 6]   Schema-generated MCP tools, capability scoping, semantic layout, perception
 ↓
L4  engine/runtime        [Phase 6]   Archetype ECS, cooked assets, hot reload, physics sync, replay, Luau, actions
 ↓
L3  engine/renderer       [Phase 7a]  VisBuffer, RT lighting, denoise/upscale, ACES 2.0 HDR, HD-2D
    engine/render_2d      [Phase 8]   Text shaping and on-demand MSDF glyph atlas; UI quad batcher next (sprites: engine v2)
 ↓
L2  engine/render_graph   [done]      Multi-queue pass graph, barrier derivation, transient aliasing
 ↓
L1  engine/rhi            [done]      Narrow Vulkan 1.4 backend (BDA/bindless, BLAS/TLAS, HDR swapchain)
    engine/physics        [done]      Tier 1 CPU physics (Jolt 3D; Box2D v3 2D in engine v2)
    engine/animation      [planned]   CPU pose evaluation (ozz-animation)
    engine/audio          [planned]   Real-time audio thread, Steam Audio DSP
 ↓
L0  engine/core           [done]      Arenas, generational handles, job system, math/color, PRNG/clock
    engine/platform       [done]      Win32, Wayland, input, gamepads, filesystem
    engine/shader_lib     [done]      Header-only C++23 / Slang scalar-layout ABI structs
```

---

## Requirements

| Component | Minimum | Notes |
| :--- | :--- | :--- |
| **Compiler** | GCC 14 · Clang 19 · MSVC 19.44 (VS 2022 17.14) | C++23 (`CMAKE_CXX_EXTENSIONS OFF`), `-Werror` / `/WX` |
| **Build Tools** | CMake ≥ 3.30, Ninja | Out-of-source builds via `CMakePresets.json` |
| **CPU** | x86-64 with AVX2, BMI, LZCNT and F16C | Jolt Physics is built with these instruction sets |
| **Vulkan Runtime** | Vulkan 1.4 driver + RT & mesh shader extensions | Hardware-RT GPU with ≥ 8 GB VRAM for GPU tests; loader & Khronos validation layers ≥ `1.4.357` |
| **Linux Packages** | `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libxkbcommon-dev`, `libdecor-0-dev`, `weston` | `weston` is used for private headless Wayland tests; system wayland-protocols < 1.47 uses the pinned MIT 1.47 release for color-management v2, and CPU protocol tests also need `libwayland-server` |

Pinned dependencies fetched automatically by CMake with SHA-256 verification (no manual `slangc` install needed):
- **Slang** `v2026.22.1`, **Vulkan-Headers** & **volk** `vulkan-sdk-1.4.363.0`, **VMA** `v3.5.0`, **cgltf** `v1.15`, **meshoptimizer** `v1.3` (including `clusterlod.h`), **stb** (pinned commit), **yyjson** `0.13.0`, **xxHash** `v0.8.4`, **Jolt Physics** `v5.7.0`, **Luau** `0.748`, **HarfBuzz** `15.2.0`, **SheenBidi** `v3.0.0`, **msdfgen** `v1.13.1` (core), **SDL_GameControllerDB** (pinned commit), AMD **CMP_Core** `V4.6.0` (offline cooker only), **doctest** `v2.5.3`, and optional **Tracy** `v0.15.0` (`profile` preset).

---

## Quickstart

### Linux

```bash
# Configure, build (Clang Debug + clang-tidy), and run tests
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Other Linux presets in [CMakePresets.json](./CMakePresets.json):

| Preset | Purpose |
| :--- | :--- |
| `dev` | Clang Debug + `clang-tidy` |
| `asan` | Clang Debug + ASan + UBSan |
| `tsan` | Clang RelWithDebInfo + TSan |
| `gcc-dev` | GCC Debug |
| `release` | Clang Release |
| `profile` | Clang RelWithDebInfo + Tracy |
| `mingw-cross` | MinGW-w64 cross-compile from Linux |

### Windows (VS Developer Prompt)

```powershell
cmake --preset msvc-dev
cmake --build --preset msvc-dev
ctest --preset msvc-dev
```

### GPU Validation, Live Display & Formatting

- **GPU tests**: Without a capable Vulkan 1.4 RT GPU, GPU suites skip cleanly (`exit 77`). Set `KAGAMI_REQUIRE_GPU=1` to treat missing GPU support as a hard failure. GPU suites run under Synchronization Validation (`*.sync`) and, except the image-quality gates (`gpu-quality`), GPU-Assisted Validation (`*.gpuav`), with zero-message enforcement; sanitizer presets run `*.sync` only. Set `KAGAMI_GPUAV_SERIAL_PIPELINES=1` to compile one pipeline at a time per GPU-Assisted device. GPU tests hold one of two locks, so `ctest -j2` (or higher) runs two at a time; `apps.mirror0.perf` holds both. Mesa's shader cache and the gates' Converge references are cached under the build directory.
- **Live Wayland tests**: Headless tests run inside an isolated Weston instance by default. Opt into the active desktop session with:
  ```bash
  ctest --test-dir build/dev -L live --output-on-failure
  ```
- **Mirror-0 viewer**: sample glTF models are fetched at configure time (SHA-256 pinned). Run the viewer in a window, offscreen, or as an MCP stdio server:
  ```bash
  cmake --build build/dev --target kagami_mirror0_assets # cook assets/mirror0 (also built with viewer)
  build/dev/apps/kagami_mirror0                       # window (add --hdr for HDR10)
  build/dev/apps/kagami_mirror0 --offscreen --mcp     # JSON-RPC MCP server on stdin/stdout
  build/dev/tools/kagami_cook --source assets/mirror0 --out build/dev/assets/mirror0 --search-path build/dev/_deps/kagami_sample_models --watch
  # Override the viewer cook output with --assets <directory>
  build/dev/apps/kagami_mirror0 --assets build/dev/assets/mirror0
  build/release/apps/kagami_mirror0 --perf --frames 400  # A4 timing and memory report: 1440p output, internal ≤ 1080p
  build/release/apps/kagami_mirror0 --quality medium --memory 12gb  # quality tier; 12 GB budgets
  build/release/apps/kagami_mirror0 --capture /tmp/kagami-gallery  # gallery PNGs: Converge 4096 + Temporal 64
  cmake --build build/dev --target kagami_gallery_assets   # optical gallery scenes (docs/rendering.md §15)
  build/dev/apps/kagami_mirror0 --assets build/dev/assets/gallery --scene gallery_metals --capture /tmp/kagami-gallery
  ```
- **Formatting**: CI enforces `clang-format` `23.1.4`:
  ```bash
  git ls-files '*.hpp' '*.cpp' '*.h' '*.c' | xargs clang-format --dry-run --Werror
  ```
- **Offscreen diagnostic demo**: `build/dev/apps/kagami_render_demo --validation sync` renders one fixed glTF model and exports SDR color, entity IDs, Reverse-Z depth and matching per-pass timings to a new temporary directory. See [docs/render_demo.md](./docs/render_demo.md) for formats and GPU-assisted validation.

---

## Repository Layout & Docs

```text
.
├── engine/      # L0–L2 modules, physics, runtime (ECS, assets, replay, scripting), renderer and agent_mcp
├── shaders/     # Slang pass and kernel modules
├── apps/        # kagami_mirror0 viewer and kagami_render_demo offscreen diagnostics
├── tools/       # schema generator, offline asset cooker, denoiser dataset and training scripts (Python + NumPy, PyTorch for training; optional)
├── assets/      # source-format Mirror-0 sample recipes and scene; bundled Noto fonts
├── tests/       # Unit, determinism, Slang ABI, layering, Wayland, headless Vulkan validation suites; goldens in tests/data/
├── cmake/       # Compiler flags, pinned FetchContent deps, Slang rules, layering/SPDX checks
├── docs/        # Delivery roadmap, Mirror-0 prototype spec, and subsystem designs
└── .github/     # Hosted CI workflows (Linux Clang/GCC + Windows MSVC + clang-format)
```

- [ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md) — Authoritative architecture specification and conventions
- [AGENTS.md](./AGENTS.md) — Engineering governance, code-shape rules, and verification requirements
- [docs/roadmap.md](./docs/roadmap.md) — Phased delivery plan, exit criteria, and recorded outcomes
- [docs/prototype.md](./docs/prototype.md) — Phase 4 *Mirror-0* vertical-slice architecture gate
- [docs/data_model.md](./docs/data_model.md) — Phase 5a schema, cooker and runtime asset design; Phase 5b physics and replay; Luau scripting
- [docs/mcp.md](./docs/mcp.md) — Phase 6 MCP control plane: tools, capabilities, semantic layout, perception
- [docs/rendering.md](./docs/rendering.md) — Phase 7a rendering LLD: ReSTIR, radiance cache, denoiser, TAAU, HDR and their gates
- [docs/geometry.md](./docs/geometry.md) — Phase 7b LLD: Hi-Z culling, cluster LOD, TLAS residency, streaming and memory budgets
- [docs/ui.md](./docs/ui.md) — Phase 8 LLD: linear-light UI composition, MSDF text and layout, IME, retained UI, debug overlay
- [docs/input.md](./docs/input.md) — Action-mapped input, gamepad backends and the replay input stream
- [docs/render_graph.md](./docs/render_graph.md) — Declarative Render Graph design
- [docs/rfc/0001-mirror-0-review.md](./docs/rfc/0001-mirror-0-review.md) — Mirror-0 go/no-go review with measured evidence
- [docs/rfc/0002-native-performance.md](./docs/rfc/0002-native-performance.md) — Native-resolution performance: measured baseline, 4K targets, literature and plan (draft)
- [docs/rfc/0005-neural-denoising.md](./docs/rfc/0005-neural-denoising.md) — Learned denoiser research track: cost model, dataset dump, hand-written baseline and gates (draft)

---

## License

The optional Wayland protocol XML pin is wayland-protocols 1.47 (MIT), fetched from the official release artifact with SHA-256 verification; its `COPYING` and per-protocol notices remain in the fetched source. AgX CPU math retains the Godot MIT sigmoid attribution in its header.

Licensed under the [Apache License, Version 2.0](./LICENSE). Every source file carries an `SPDX-License-Identifier: Apache-2.0` header.
