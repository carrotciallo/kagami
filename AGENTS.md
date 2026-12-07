# Kagami Engine — Agent & Engineering Governance (`AGENTS.md`)

This file defines mandatory architectural, directory, build, verification, and Git workflow invariants for human contributors and AI coding agents working in the **Kagami** repository. Every change MUST comply with both this document and [ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md).

---

## 1. Architectural Non-Negotiables

1. **Charter Alignment**: Read `ARCHITECTURE_CHARTER.md` before designing or modifying any subsystem. Never introduce rasterized lighting fallbacks (CSM, baked lightmaps, reflection probes, SSAO, SSR), legacy `VkDescriptorSet` churn, legacy `VkRenderPass`/`VkFramebuffer` objects, or multi-language GLSL/HLSL shader forks.
2. **Strict Six-Layer Acyclic Dependency Graph**:
   ```text
   L5: engine/agent_mcp      (MCP server, frame-boundary transactions, semantic layout, perception, CI harness)
    ↓
   L4: engine/runtime        (Data-oriented scene/ECS, deterministic 3D/2D simulation, action input, asset streaming)
    ↓
   L3: engine/renderer       (VisBuffer, RT lighting, denoise/upscale/FG, HDR DRT, HD-2D)
       engine/render_2d      (Quad Batcher, bindless 2D atlases, MSDF text)
    ↓
   L2: engine/render_graph   (Declarative multi-queue graph, barrier/layout derivation, transient aliasing)
       engine/shader_lib     (Shared C++23 / Slang scalar/std430 structs with static_assert layout checks)
    ↓
   L1: engine/rhi            (Narrow Vulkan 1.4 backend, BDA/bindless, BLAS/TLAS, HDR swapchain, low-latency hooks)
    ↓
   L0: engine/core           (Arenas, generational handles, job system, math/color, deterministic PRNG/clock)
       engine/platform       (Win32, Wayland/X11, HID/gamepad backends, filesystem)
   ```
   - **Rule**: Upper layers may only depend on lower layers. Reverse or circular dependencies are build-breaking violations.
3. **Hard RHI Header Isolation**:
   - `<vulkan/vulkan.h>` and vendor SDK headers (Streamline/DLSS, FidelityFX/FSR, XeSS) are **strictly forbidden** in public headers and in any translation unit outside `engine/rhi/` (and dedicated private upscaler/FG adapter `.cpp` files).
   - Cross-module APIs expose only strongly typed generational `Handle<T>` values and POD descriptors.
4. **Spatial, Color & Temporal Guardrails**:
   - **3D Space**: Right-handed, `+Y` up, `-Z` forward, `+X` right (`1.0 = 1 m`, glTF 2.0 native), Infinite Reverse-Z (`1.0 -> 0.0`, `D32_SFLOAT`).
   - **Color**: Linear `Rec.2020` working space; explicit `Rec.709 -> Rec.2020` primary conversion for sRGB assets; ACES 2.0 primary DRT; never multiply standalone RT-AO atop diffuse GI.
   - **Culling**: Frustum/Hi-Z culling applies *only* to primary `Visibility Buffer` draws—never to world-space `TLAS` instances.
   - **HD-2D**: Emit `Temporal Reactive Masks` on sprite flipbook transitions; use light-oriented shadow proxies to prevent grazing-angle 1px line shadows; cook tight sprite hulls.
   - **MCP Transactions**: Commit or roll back scene mutations strictly at deterministic frame boundaries.

---

## 2. Canonical Repository Layout (Anti-Sprawl Policy)

Do **not** create ad-hoc top-level directories (e.g., `src/`, `utils/`, `helpers/`, `misc/`, `experimental/`, `tmp/`, `scripts/`). Keep the repository root minimal and place all files into their designated locations:

```text
kagami/
├── ARCHITECTURE_CHARTER.md   # Architectural constitution & technical guardrails
├── AGENTS.md                 # Engineering & agent workflow rules (this file)
├── README.md                 # Concise project overview & quickstart (when added)
├── CMakeLists.txt            # Root CMake entry point
├── CMakePresets.json         # Standardized out-of-source build/test presets
├── .clang-format             # Enforced C++23 formatting rules
├── .clang-tidy               # Static analysis & naming checks
├── .gitignore                # Build, cache, capture & secret exclusions
├── cmake/                    # CMake modules, compiler flags, Slang compilation helpers
├── engine/                   # Core engine modules strictly mirroring L0–L5
│   ├── core/
│   ├── platform/
│   ├── rhi/
│   ├── shader_lib/
│   ├── render_graph/
│   ├── renderer/
│   ├── render_2d/
│   ├── runtime/
│   └── agent_mcp/
├── shaders/                  # Unified Slang (.slang) shader modules only
├── tools/                    # Offline asset cooker, schema generators & dev CLI tools
├── apps/                     # Runnable executables, viewer & minimal sandboxes
├── tests/                    # Headless unit, simulation, Slang ABI & Vulkan validation tests
├── docs/                     # Subsystem low-level design docs (LLDs) & RFCs
├── third_party/              # Pinned external dependencies (only when CMake package lock is unsuitable)
└── build/                    # Gitignored out-of-source build directories ONLY
```

### Module Internal Layout
Each module under `engine/<module>/` MUST separate public headers from private implementation:
- `engine/<module>/include/kagami/<module>/` — Minimal public headers (`#pragma once`, forward declarations preferred, zero `using namespace` at file scope).
- `engine/<module>/src/` — Private `.cpp` and internal `.hpp` implementation files.

---

## 3. Zero Tree Pollution & File Hygiene

1. **No In-Tree Trash**: Backup files (`*.bak`, `*.orig`, `*_old.*`, `*_v2.*`), debug dumps, ad-hoc repro scripts, RenderDoc captures (`*.rdc`), raw image dumps (`*.png`, `*.exr`), and compiled `.spv` blobs MUST NEVER be left in the source tree.
2. **Scratch Isolation**: Place all temporary test scripts, scratch data, frame captures, and intermediate inspection images exclusively under `/tmp/kagami-*`.
3. **Safe Deletion**:
   - Never run bare `rm -rf` against source directories or unquoted/potentially empty shell variables.
   - Use `trash-put` (`trash-cli`) when removing ordinary untracked files; cleanitelisted build caches (`build/`, `.cache/`) explicitly when needed.
4. **YAGNI & Dependency Gate**:
   - Do not add unrequested subsystems, speculative extension points, or boilerplate config layers.
   - Introducing any new third-party dependency requires explicit user approval and license verification (permissive licenses only: `MIT`, `Apache-2.0`, `BSD`, `Zlib`, `BSL-1.0`; **strictly no `GPL` / `AGPL` / `LGPL` static-link contamination**).

---

## 4. Build, Sanitizer & Closed-Loop Verification

1. **Out-of-Source Builds Only**: Always configure and build inside `build/<preset>` using `CMake` + `Ninja` via `CMakePresets.json`. Never invoke `cmake .` in the repository root.
2. **Zero-Warning Compilation**:
   - C++23 targets compile with `-Wall -Wextra -Wpedantic -Werror` (Clang/GCC) or `/W4 /WX` (MSVC).
   - Slang shaders compile to `spirv_1_6` with warnings treated as errors.
   - Shared C++/Slang structs in `engine/shader_lib` MUST enforce `static_assert(sizeof(...))` and `static_assert(alignof(...))` under `scalar` / `std430` layout.
3. **Mandatory Pre-Completion Verification**:
   Before claiming any implementation or bugfix is complete, run the relevant verification loop and inspect real exit codes:
   - **Compile & Static Checks**: Clean build of affected targets with zero warnings.
   - **Runtime Sanitizers**: Execute unit/simulation tests with `ASan + UBSan` enabled (`TSan` for job-system, async asset streaming, or multi-queue scheduling changes).
   - **Headless Vulkan Validation**: Any `rhi`, `render_graph`, `renderer`, `render_2d`, or `.slang` change MUST execute headless tests with `VK_LAYER_KHRONOS_validation` (including Synchronization Validation) producing **zero validation errors or warnings**.
   - **Honest Reporting**: If objective hardware/environment constraints prevent verifying a specific path (e.g., physical HDR display EDID negotiation or proprietary frame-generation DLLs), explicitly state the **unverified scope** and **exact technical reason**—never imply or fabricate test passage.

---

## 5. Git & Commit Discipline

1. **Commit Identity**:
   ```text
   Author: carrotciallo <69567867+carrotciallo@users.noreply.github.com>
   ```
2. **Explicit Staging Only**:
   - **`git add .` and `git add -A` are strictly prohibited.** Always stage explicit file paths (`git add <file1> <file2>`).
   - Inspect `git status` and `git diff --cached` prior to every commit to verify `.gitignore` coverage and ensure zero build outputs, local configs, or credentials are staged.
3. **Credential Hygiene**: Never read, echo, log, hardcode, or commit API keys, tokens (e.g., `GH_TOKEN`), passwords, or private paths.
4. **Atomic Conventional Commits**:
   - Write concise commit messages in English following Conventional Commits:
     - `feat(<scope>): ...` | `fix(<scope>): ...` | `refactor(<scope>): ...` | `perf(<scope>): ...` | `test(<scope>): ...` | `build(<scope>): ...` | `docs(<scope>): ...`
   - Valid `<scope>` examples: `core`, `platform`, `rhi`, `shader-lib`, `render-graph`, `renderer`, `render-2d`, `runtime`, `mcp`, `shaders`, `cmake`, `charter`.
5. **Protected History**: Never run `git push --force`, `git reset --hard`, `git checkout -- .`, or rewrite published history without explicit user authorization.
