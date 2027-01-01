# Kagami Engine — Agent & Engineering Governance (`AGENTS.md`)

This file defines mandatory architectural, directory, build, verification, and Git workflow invariants for human contributors and AI coding agents working in the **Kagami** repository. Every change MUST comply with both this document and [ARCHITECTURE_CHARTER.md](./ARCHITECTURE_CHARTER.md). Section 1 below is a summary; on any conflict, the Charter is authoritative.

---

## 1. Architectural Non-Negotiables

1. **Charter Alignment**: Read `ARCHITECTURE_CHARTER.md` before designing or modifying any subsystem. Never introduce rasterized or baked lighting fallbacks (CSM, baked lightmaps, raster-captured reflection probes, SSAO, SSR), legacy `VkDescriptorSet` churn, legacy `VkRenderPass`/`VkFramebuffer` objects, or multi-language GLSL/HLSL shader forks. RT-updated world-space radiance caches and non-lighting post-processing (bloom, DoF, TAA, motion blur) are allowed (Charter §10.1). The editor's solid view (RFC 0006 §3.8) is a placement tool, not lighting: never fall back to it.
2. **Strict Six-Layer Acyclic Dependency Graph**:
   ```text
   L5: engine/agent_mcp      (MCP server, frame-boundary transactions, semantic layout, perception, CI harness)
    ↓
   L4: engine/runtime        (Data-oriented scene/ECS, deterministic 3D/2D simulation, action input, asset streaming)
    ↓
   L3: engine/renderer       (VisBuffer, RT lighting, neural reconstruction, FG, HDR DRT, stylized toon, HD-2D in v2)
       engine/render_2d      (Quad Batcher, bindless 2D atlases, MSDF text, retained UI)
    ↓
   L2: engine/render_graph   (Declarative multi-queue graph, barrier/layout derivation, transient aliasing)
    ↓
   L1: engine/rhi            (Narrow Vulkan 1.4 backend, BDA/bindless, BLAS/TLAS, HDR swapchain, vendor adapters)
       engine/physics        (Tier 1 gameplay physics: Jolt 3D; Box2D v3 2D in engine v2; CPU only)
       engine/animation      (CPU pose evaluation: ozz-animation)
       engine/audio          (Real-time audio thread, mixing, Steam Audio DSP, Opus)
       engine/navigation     (Navmesh tiles and path queries: Recast/Detour; CPU only)
    ↓
   L0: engine/core           (Arenas, generational handles, job system, math/color, deterministic PRNG/clock)
       engine/platform       (Win32, Wayland, IME, HID/gamepad backends, audio outputs, async filesystem)
       engine/shader_lib     (Header-only shared C++23 / Slang structs, scalar layout only, static_assert + reflection layout checks)
   ```
   - **Rule**: Upper layers may only depend on lower layers. Reverse or circular dependencies are build-breaking violations.
   - **Same layer**: Forbidden except `platform -> core` and `shader_lib -> core`. `renderer` and `render_2d` never include each other; L1 siblings never include each other (Charter §5).
   - **Direct dependencies only**: `engine/CMakeLists.txt` (`DEPS`) is the single source of truth; include access is non-transitive and enforced by `repo.layering`.
3. **Hard RHI Header Isolation**:
   - `<vulkan/vulkan.h>`, `volk`, `VMA`, and vendor SDK headers (NGX/Streamline/DLSS, FidelityFX/FSR) are **strictly forbidden** in public headers and in any translation unit outside `engine/rhi/src/`. Reconstruction, FG and low-latency adapters are private `.cpp` files inside `engine/rhi/src/`.
   - Cross-module APIs expose only strongly typed generational `Handle<T>` values and POD descriptors.
4. **Spatial, Color & Temporal Guardrails**:
   - **3D Space**: Right-handed, `+Y` up, `-Z` forward, `+X` right (`1.0 = 1 m`, glTF 2.0 native), Reverse-Z (`D32_SFLOAT`): infinite (`1.0 -> 0.0`) for perspective views, finite (`1.0` at `nearPlane` to `0.0` at `1 km`) for orthographic views (`docs/orthographic.md`, Charter §4).
   - **Color**: Linear `Rec.2020` working space; explicit `Rec.709 -> Rec.2020` primary conversion for sRGB assets; ACES 2.0 primary DRT (with AgX look); never multiply standalone RT-AO atop diffuse GI.
   - **Culling**: Frustum/Hi-Z culling applies *only* to primary `Visibility Buffer` draws—never to world-space `TLAS` instances.
   - **Stylized Lighting** (RFC 0003): Toon shading lives on the primary-view ray-traced path and must never leak into the physical reference path (`reference_pt`) or the unbiased `1/N` convergence bypass.
   - **HD-2D** (engine v2 scope, Charter §14; v1 design must not preclude it): Emit `Temporal Reactive Masks` / `HistoryResetMask` on sprite flipbook transitions; use light-oriented shadow proxies to prevent grazing-angle 1px line shadows; cook tight sprite hulls.
   - **MCP Transactions**: Commit or roll back scene mutations strictly at deterministic frame boundaries.

---

### Phase 12 — Editor

Read [RFC 0006](docs/rfc/0006-editor.md) and [UI §§5–6](docs/ui.md) before editor work. Keep editor code in `apps/editor/`, outside shipping builds. Use the retained UI, the existing text sources and cooker, and the same frame-boundary transactions as MCP. Keep engine modules independent of editor code.
- ED0a trials the outliner, inspector and menu over Mirror-0. Record owner feedback, Chinese IME composition, HDR10 paper white and idle quad reuse separately.
- After owner acceptance, ED0b builds shared widgets, docking among them, and the F3 debug panel from them. ED0c owns the shell of the editor and the viewport rectangle.

## 2. Canonical Repository Layout (Anti-Sprawl Policy)

Do **not** create ad-hoc top-level directories (e.g., `src/`, `utils/`, `helpers/`, `misc/`, `experimental/`, `tmp/`, `scripts/`). Keep the repository root minimal and place all files into their designated locations:

```text
kagami/
├── ARCHITECTURE_CHARTER.md   # Architectural constitution & technical guardrails
├── AGENTS.md                 # Engineering & agent workflow rules (this file)
├── CLAUDE.md                 # Lean Claude Code entry point (imports AGENTS.md + doc routing)
├── LICENSE                   # Apache-2.0 license text
├── README.md                 # Concise project overview & quickstart (maintained per §3.5)
├── CMakeLists.txt            # Root CMake entry point
├── CMakePresets.json         # Standardized out-of-source build/test presets
├── .clang-format             # Enforced C++23 formatting rules
├── .clang-tidy               # Static analysis & naming checks
├── .gitattributes            # LF line endings on every system
├── .gitignore                # Build, cache, capture & secret exclusions
├── .github/workflows/        # Hosted CI (build + CPU tests + packaging); GPU suites run locally/self-hosted
├── cmake/                    # CMake modules, compiler flags, Slang, policy/notices/strip helpers
├── assets/                   # Small, source-format (uncooked) sample content only; cooked output goes to build/
├── engine/                   # Core engine modules strictly mirroring L0–L5
│   ├── core/
│   ├── platform/
│   ├── rhi/
│   ├── physics/
│   ├── animation/
│   ├── audio/
│   ├── navigation/
│   ├── shader_lib/
│   ├── render_graph/
│   ├── renderer/
│   ├── render_2d/
│   ├── runtime/
│   └── agent_mcp/
├── shaders/                  # Unified Slang (.slang) shader modules only
├── tools/                    # Schema generator (schemac), asset cooker, packager (export) & dev tools
├── apps/                     # Runnable executables (kagami_diorama, kagami_mirror0, kagami_editor, kagami_player, kagami_bench, kagami_render_demo)
├── tests/                    # Headless unit, simulation, Slang ABI, policy & Vulkan validation tests
├── docs/                     # Roadmap, prototype plan, subsystem LLDs & RFCs
├── third_party/              # Optional; only when CMake FetchContent lock is unsuitable (not currently used)
└── build/                    # Gitignored out-of-source build directories ONLY
```

### Module Internal Layout
Each module under `engine/<module>/` MUST separate public headers from private implementation:
- `engine/<module>/include/kagami/<module>/` — Minimal public headers (`#pragma once`, forward declarations preferred, zero `using namespace` at file scope).
- `engine/<module>/src/` — Private `.cpp` and internal `.hpp` implementation files.
- Every first-party source file (`.hpp`, `.cpp`, `.h`, `.c`, `.slang`, `.cmake`, `.sh`, `CMakeLists.txt`) starts with an `SPDX-License-Identifier: Apache-2.0` comment (`repo.spdx`).

### Slang & Schema Placement
- `engine/shader_lib/` — Shared C++/Slang ABI structs and their `.slang` mirrors only.
- `shaders/` — Pass/kernel `.slang` modules that import `shader_lib` types; no struct definitions duplicated from `shader_lib`.
- **Generated schema outputs**: Never hand-edit files emitted by `kagami_schemac` (`engine/shader_lib/include/kagami/shader_lib/{aces,scene,passes,ui}.{hpp,slang}` and `engine/runtime/include/kagami/runtime/{components,cooked}.hpp`). Edit the source `schema/*.json` files, regenerate via `cmake --build build/dev --target kagami_schema`, and verify `schema.drift`.

---

## 3. Zero Tree Pollution & File Hygiene

1. **No In-Tree Trash**: Backup files (`*.bak`, `*.orig`, `*_old.*`, `*_v2.*`), debug dumps, ad-hoc repro scripts, RenderDoc captures (`*.rdc`), raw image dumps (`*.png`, `*.exr`) outside the allowed locations below, and compiled `.spv` blobs MUST NEVER be left in the source tree.
   - Intentionally committed images are allowed only as test goldens/fixtures under `tests/data/`, source sample content under `assets/`, and documentation figures under `docs/`. Any single committed binary file over 5 MB requires explicit user approval; each `assets/` item records its source and license in `assets/licenses.json`, from which `assets/LICENSES.md` is generated (`repo.asset_licenses`).
2. **Scratch Isolation**: Place all temporary test scripts, scratch data, frame captures, and intermediate inspection images exclusively under `/tmp/kagami-*`.
3. **Safe Deletion**:
   - Never run bare `rm -rf` against source directories or unquoted/potentially empty shell variables.
   - Use `trash-put` (`trash-cli`) when removing ordinary untracked files; clean allow-listed build caches (`build/`, `.cache/`) explicitly when needed.
4. **YAGNI & Dependency Gate**:
   - Do not add unrequested subsystems, speculative extension points, or boilerplate config layers.
   - Introducing any new third-party dependency requires explicit user approval and license verification (permissive licenses only: `MIT`, `MIT-0`, `Apache-2.0` (incl. `WITH LLVM-exception`), `BSD`, `Zlib`, `BSL-1.0`; content assets: `CC0-1.0` or `CC-BY-4.0` only, plus `OFL-1.1` for fonts (approved 2026-12-15); **no `GPL` / `AGPL` / `LGPL` code vendored or statically linked**).
   - Every added or updated FetchContent dependency must also be reflected in `cmake/KagamiNotices.json` (verified bidirectionally by `repo.notices`).
   - Dynamically linked OS system libraries (e.g., `glibc`, `libwayland`, `libudev`, Win32) are exempt.
   - Proprietary vendor runtimes (e.g., DLSS/Streamline, FSR FG) are allowed only as optional, runtime-loaded, capability-gated adapters whose redistribution terms were checked and approved; the engine must build and pass all tests without them.
5. **`README.md` Maintenance**:
   - Keep [README.md](./README.md) concise, factual, and strictly aligned with the current repository state; defer deep design rationale to `ARCHITECTURE_CHARTER.md` and `docs/`.
   - Update `README.md` in the same change (or milestone-closing commit) whenever any of the following changes:
     - A milestone closes or a new `engine/` module, `docs/` design doc, or top-level directory (`apps/`, `tools/`, `shaders/`, `assets/`) lands (`Capabilities`, `Architecture`, `Repository Layout`, `Delivery Summary`).
     - Toolchain minimums, `CMakePresets.json` presets, pinned dependency versions (`cmake/KagamiDependencies.cmake`), or build/test/format commands change (`Requirements`, `Quickstart`).
     - Hardware or platform verification coverage changes (e.g., new GPU vendor, native Windows runtime, or physical HDR10 verification).
   - Never list uncreated directories as present or claim unverified hardware/platforms as verified.

---

## 4. Build, Sanitizer & Closed-Loop Verification

1. **Out-of-Source Builds Only**: Always configure and build inside `build/<preset>` using `CMake` + `Ninja` via `CMakePresets.json`. Never invoke `cmake .` in the repository root.
2. **Zero-Warning Compilation & Formatting**:
   - C++23 targets compile with `-Wall -Wextra -Wpedantic -Werror` (Clang/GCC) or `/W4 /WX` (MSVC).
   - No `-ffast-math` / `/fp:fast`; simulation code builds with FP contraction disabled (Charter §4, Simulation Determinism).
   - Slang shaders compile to `spirv_1_6` with warnings treated as errors.
   - Shared C++/Slang structs in `engine/shader_lib` use `scalar` layout only (never `std430`); Slang is always invoked with `-fvk-use-scalar-layout` and an explicit matrix-layout flag. Each struct enforces `static_assert` on `sizeof`, `alignof` and `offsetof`, cross-checked against Slang reflection in tests.
   - Formatting is enforced in CI with `clang-format` `23.1.4`: `git ls-files '*.hpp' '*.cpp' '*.h' '*.c' | xargs clang-format --dry-run --Werror`.
3. **Risk-Tiered Verification**:
   Before claiming a change complete, run the checks of its tier once on the final diff and inspect real exit codes. While iterating, build only the affected target and run the one most relevant test. When unsure between two tiers, take the lower one and name what was not checked.
   - **Small** (local fix, UI tweak, constant, test or tool edit): build the affected target with zero warnings and run one relevant test. Documentation-only edits need neither.
   - **Normal** (new behaviour, multi-file change, ordinary renderer or `.slang` edit): the small tier, plus `clang-format` and the policy checks (`ctest --test-dir build/dev -R '^(repo\.|schema\.)'`) once the diff is final. Run touched GPU cases once under Synchronization Validation (`KAGAMI_TEST_VALIDATION=sync`), plus the image-quality gate if the change targets image quality.
   - **High risk** (`rhi`, `render_graph`, barriers, queue or frame scheduling, GPU synchronization): the normal tier, plus one separate GPU-Assisted Validation pass (`KAGAMI_TEST_VALIDATION=gpuav`) over the touched cases. Run full GPU suites only when requested.
   - **Sanitizers**: run the affected tests under `asan` when a change touches memory ownership, lifetimes or raw buffers, and under `tsan` when it touches the job system, the real-time audio thread, async asset streaming or multi-queue scheduling. Suppressions live under `tests/`, may match only GPU driver / Vulkan loader frames, and never suppress engine frames.
   - **GPU runs**: select cases with a doctest filter on the test binary (e.g. `kagami_renderer_gpu_tests -tc="*fog*"`), with `VK_LOADER_LAYERS_DISABLE=~implicit~` and `MESA_SHADER_CACHE_DIR=build/<preset>/mesa-shader-cache`. Each validation pass must produce **zero validation errors or warnings**. `gpu-quality` CTest entries and sanitizer presets run `sync` only. Never run GPU suites concurrently with other heavy GPU compute workloads on the host.
   - **Experiments** (probe scripts, captures, before/after or multi-seed comparisons): write down the question first and stop after two rounds. Without an answer by then, report the findings and let the maintainer decide whether to continue; in unattended work, record them and move on to the next item.
   - **Waiting**: run long builds, tests, CI and remote jobs in the background, never behind a foreground `sleep` or polling loop. Continue with independent work, or end the turn if there is none.
   - **Shipping & Packaging Changes**: Any change to export, release stripping, bundled notices, or runtime asset loading must also verify the `ship` preset and `repo.strip`.
   - **No live GPU-hang tests** in `ctest`/CI: on a single-GPU desktop a hang resets the driver and can take down the compositor. Device-lost handling is tested by fault injection; real hang reproducers are manual opt-in tools.
   - **Honest Reporting**: If objective hardware/environment constraints prevent verifying a specific path (e.g., physical HDR10 presentation, native Windows GPU drivers, or proprietary frame-generation DLLs), explicitly state the **unverified scope** and **exact technical reason**—never imply or fabricate test passage.
4. **Toolchain Baseline** (bump deliberately in a `build(deps)` commit, never implicitly):
   - **Compilers (minimum)**: GCC 14, Clang 19, MSVC 19.44 (VS 2022 17.14). CI builds with these minimum versions, plus the Windows runner image's latest MSVC.
   - **CMake** ≥ 3.30 with Ninja; **C++23**, `CMAKE_CXX_EXTENSIONS OFF`; **clang-format / clang-tidy** pinned at `23.1.4` in CI.
   - **Vulkan**: headers, loader and validation layers ≥ `1.4.357`; reference SDK `1.4.363.1`. Drivers are checked only for `apiVersion >= 1.4.0` plus required features (Mesa RADV 26.2/26.3 reports `1.4.354`+). Validation runs with the Khronos layer from the pinned SDK or distro package, never a vendored copy.
   - **Slang**: pinned to exact release `v2026.22.1`, fetched by CMake with a SHA-256 check. The `slangc` bundled with the Vulkan SDK or found on `PATH` is never used, so shader output cannot drift with the host setup. New pins must be releases at least two weeks old.
5. **C++ Language Policy**:
   - **Errors**: Recoverable failures return `std::expected<T, kagami::Error>`. Engine code never throws; exceptions from third-party APIs are caught at the adapter boundary and converted. Programmer errors and broken invariants go through `KAGAMI_ASSERT` and abort.
   - **RTTI**: No `dynamic_cast` / `typeid` in engine code. RTTI stays enabled at build level because UBSan's `vptr` check requires it.
   - **Modules**: No C++20 named modules or `import std` until compiler, CMake, `clangd` and `clang-tidy` support is stable on all three toolchains; headers plus `#pragma once`.
   - **Allocation**: Hot paths (per-frame, per-entity, per-draw, real-time audio callback) allocate from `core` arenas/pools, not global `new` / `malloc`.
6. **Code Shape** (complements §3.4 YAGNI):
   - No interface, wrapper, factory or config knob until it has a second real caller; inline single-use indirection.
   - Flat control flow: early returns; validate external input once at the module boundary (`std::expected`), then trust typed data. Broken invariants use `KAGAMI_ASSERT`, not defensive `if` branches.
   - Model states as `std::variant` or `enum class` with exhaustive `std::visit` / `switch`; no `default:` in enum switches, so `-Wswitch` flags new enumerators.
   - No `NOLINT`, `#pragma ... diagnostic ignored`, `reinterpret_cast` or C-style casts without an inline reason.
   - File size: hand-written sources aim for ≤ 500 lines. An edit that pushes a file past 800 splits it along a natural boundary in the same change, or states why not. Existing oversized hand-written files (e.g. `tests/platform/wayland_color_test.cpp`, `engine/renderer/include/kagami/renderer/renderer.hpp`, `engine/agent_mcp/src/tools_scene.cpp`) are flagged, not split unprompted. Generated schema outputs (`components.hpp`, `passes.hpp`, `scene.hpp`, `cooked.hpp`) and test data are exempt.
   - Once a change works, do one cleanup pass over its diff: dead branches, unused parameters, single-use helpers.

---

## 5. Git & Commit Discipline

**GitHub access**: Use the GitHub CLI (`gh`) by default for issues, pull requests, reviews, checks, and Actions logs. Use the GitHub plugin only when explicitly requested or when the CLI cannot perform the operation. Use Git for local history and branch pushes.

1. **Commit Identity**: commits carry the identity of the person whose work they are; an agent's commits carry the identity of the person who runs it.
   - The maintainer, and agents the maintainer runs, commit as:
     ```text
     Author: carrotciallo <69567867+carrotciallo@users.noreply.github.com>
     ```
   - Other contributors, and agents they run, commit under the contributor's own GitHub identity (their `users.noreply.github.com` address is fine). Set it per clone with `git config user.name` and `git config user.email`. Never use the maintainer identity above.
   - Agents never copy an identity from documentation. They use the identity configured for the clone, and stop and ask if none is set.
2. **Explicit Staging Only**:
   - **`git add .` and `git add -A` are strictly prohibited.** Always stage explicit file paths (`git add <file1> <file2>`).
   - Inspect `git status` and `git diff --cached` prior to every commit to verify `.gitignore` coverage and ensure zero build outputs, local configs, or credentials are staged.
3. **Credential Hygiene**: Never read, echo, log, hardcode, or commit API keys, tokens (e.g., `GH_TOKEN`), passwords, or private paths.
4. **Atomic Conventional Commits**:
   - Write concise commit messages in English following Conventional Commits:
     - `feat(<scope>): ...` | `fix(<scope>): ...` | `refactor(<scope>): ...` | `perf(<scope>): ...` | `test(<scope>): ...` | `build(<scope>): ...` | `ci(<scope>): ...` | `docs(<scope>): ...` | `style(<scope>): ...` (formatting only, no behaviour change) | `chore(<scope>): ...`
   - Valid `<scope>` examples: `core`, `platform`, `rhi`, `physics`, `animation`, `audio`, `navigation`, `shader-lib`, `render-graph`, `renderer`, `render-2d`, `runtime`, `mcp`, `shaders`, `tools`, `apps`, `tests`, `cmake`, `deps`, `charter`, `agents`, `repo`.
5. **Protected History**: Never run `git push --force`, `git reset --hard`, `git checkout -- .`, or rewrite published history without explicit user authorization.
