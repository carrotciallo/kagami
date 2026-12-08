# RFC 0001 — Mirror-0 Go/No-Go Review

Status: Approved (Go) — 2026-12-08 (Phase 7b frame budget §4.2 and Charter amendments §4.8 ratified) · Date: 2026-12-07 · Phase 4 ([prototype.md](../prototype.md))

This document answers the review questions of [prototype.md §8](../prototype.md#8-gono-go-review-questions)
with measured evidence and lists every acceptance criterion with its verification state.

## 1. Test Environment

| Item | Value |
| :--- | :--- |
| GPU | AMD Radeon RX 7900 XT (RADV NAVI31), hardware RT, 20 GB |
| Driver | Mesa RADV 26.2.6 (Vulkan 1.4) |
| OS | Linux 7.3 (CachyOS); window tests on a headless Weston compositor, never the live desktop |
| Validation | Khronos layer from the distro package, `VK_LOADER_LAYERS_DISABLE=~implicit~` |
| Compilers | Clang (dev/asan/tsan presets, `clang-tidy` as errors), GCC 16 (`gcc-dev`), MSVC in hosted CI |

All GPU numbers are "RDNA 3 only". NVIDIA and Intel are unmeasured.

## 2. Acceptance Criteria

| ID | Result | Evidence |
| :--- | :--- | :--- |
| A1 | Pass | `dev`, `asan`, `tsan`, `gcc-dev` build with zero warnings locally (`clang-tidy` clean on `dev`); `release` and Windows `msvc-dev` build in hosted CI; layering/SPDX ctests green (`profile` and `mingw-cross` not part of the Phase 4 local matrix) |
| A2 | Pass | ASan+UBSan+LSan (`40/40`) and TSan (`40/40`) ctest presets pass (see §5); UBSan caught a null-span `memcpy` with zero lights (`36c3584`) and LSan caught a 5.5 MB `FLIP::image` double-init leak in `tests/support/flip_compare.cpp` (`d37dbeb`) |
| A3 | Pass | `agent_mcp.gpu.sync` (1,000 frames) and `agent_mcp.gpu.gpuav` (120 frames): camera orbit (with non-reset frames exercising temporal reprojection), spinning BoomBox, MCP spawn / commit / `set_transform` / `light_set` / rendered rollback / remove every 40 frames, 2 frames in flight, zero validation messages. The windowed viewer runs 120 frames under each pass on headless Weston (`apps.mirror0.window.{sync,gpuav}`) |
| A4 | Pass | `apps.mirror0.perf`: 1920×1080, 1,589,632 triangles submitted (asserted ≥ 1.5 M), 100 % coverage (camera inside the room), sun + spot + rect + one-bounce GI. GPU frame median **3.96 ms**, p95 5.71 ms (budget 8.0 ms). Memory **768.7 MiB** in categories, 955.3 MiB device-local reported by the driver (budget 2.0 GB) |
| A5 | Pass | (a) furnace 256 frames: \|mean − 1\| ≤ 0.01 and every pixel within 1e-3; (b) sun on a Lambertian plane = ρE/π within 1 %, point light inverse-square within 1 %; (c) D65 white through ACES 2.0 SDR: max channel spread ≤ 1 in 8 bit; (d) FLIP goldens of 3 room views (256 frames, 320×180) locked after (a)–(c) |
| A6 | Pass | `agent_mcp.gpu`: rollback restores the pre-transaction state hash; a capture after commit shows the edit and a single-frame capture carries no pre-commit history |
| A7 | Pass | `runtime.unit`: journal replay reproduces every per-tick state hash across 3 runs |
| A8 | Pass | 20 room-wall probe picks within 1 mm plus extra-entity ID verification at both origin and 100 km; p99 flags an over-driven emissive (p99_relative > 32) and not the normal room (16.5) |
| A9 | Done, manual | One stdio session recorded (§4.6); not a CI gate |
| A10 | Automated part passes; physical part **unverified** | PQ test pattern decodes to 100/203/400/1000 cd/m² within 2 %. The HDR10 swapchain path with `VK_EXT_hdr_metadata` runs on headless Weston, which exposes no HDR output, so presentation on the physical mini-LED display was not observed |
| A11 | Pass | Room at 100 km vs origin: mean FLIP 0, multi-step camera + spinning-entity Euclidean motion-vector difference ≤ 0.01 px (0 px measured) |

## 3. Pass Costs (A4 scene, median over 340 frames after 60 warm-up)

| Pass | Queue | Median (ms) |
| :--- | :--- | ---: |
| `indirect` (one-bounce diffuse GI rays) | graphics | 1.236 |
| `spatial` (spatial filter) | graphics | 0.895 |
| `direct` (shadow rays, 3 lights) | graphics | 0.627 |
| `accumulate` (temporal) | graphics | 0.359 |
| `visbuffer` (mesh-shaded VisBuffer) | graphics | 0.201 |
| `build_tlas` (full rebuild) | async compute | 0.161 |
| `resolve` (VisBuffer → G-buffer) | graphics | 0.129 |
| `drt` (ACES 2.0) | graphics | 0.122 |
| `encode`, `upload_instances` | — | < 0.02 |

Memory by category: textures 320.6 MiB, transient targets 432.0 MiB, acceleration structures 12.5 MiB,
geometry 3.5 MiB, staging 0.1 MiB.

Caveat: the 1.59 M triangles are 24 instances of one 65,536-triangle sphere plus the room and the four
sample models, so the geometry and BLAS memory are not representative of 1.5 M unique triangles. The
VisBuffer, shading and ray costs are representative, because every instance is rasterized and traced.

## 4. Review Questions

### 4.1 Render Graph barriers

Yes. Every pass declares its resource accesses to the render graph. The renderer, runtime and
agent_mcp modules contain no hand-written barrier, and both validation passes report zero messages
over the A3 runs and the windowed viewer runs. No design change is required.

### 4.2 Pass costs and the Phase 7b budget

Ray work dominates: indirect GI 1.24 ms, plus its spatial filter 0.90 ms, plus direct shadow rays
0.63 ms. Together that is 70 % of the 3.96 ms frame. The TLAS rebuild costs 0.16 ms and the
VisBuffer 0.20 ms.

**Proposed Phase 7b frame budget.** It needs the owner's approval at go/no-go.

- **Quality tier**: High.
- **Output**: 1440p.
- **Internal resolution**: 1080p (TAAU at 0.75 per axis).
- **Target**: 60 Hz, a GPU frame of **≤ 16.6 ms** on the development GPU.
- **Reference scenes**:
  1. The Mirror-0 A4 field.
  2. A Phase 7b streaming scene with ≥ 10 M unique triangles and ≥ 5,000 instances, defined at the
     start of Phase 7b.

| Stage | Budget |
| :--- | ---: |
| Phase 7a lighting (ReSTIR direct, specular GI, reflections, denoiser) | ≤ 8.0 ms |
| Phase 7b culling, cluster LOD and TLAS residency | ≤ 1.5 ms |
| VisBuffer + resolve | ≤ 1.0 ms |
| TAAU, DRT and UI | ≤ 1.5 ms |

The remaining 4.6 ms is headroom for frame generation and slower GPUs.

Mirror-0 already spends 3.96 ms at native 1080p with plain sampling. The lighting line therefore
leaves about 4 ms for ReSTIR, specular rays and the denoiser. That is tight, but plausible on
RDNA 3.

### 4.3 TLAS rebuild every frame

The rebuild is viable for Phase 5–6. At about 40 instances the full build takes 0.16 ms on async
compute, and it overlaps graphics work.

Phase 5–6 scenes are expected to reach low thousands of instances. Build cost scales roughly
linearly with instance count, which extrapolates to about 1–4 ms on async compute. That is still
hidden behind graphics work, but the number is an **extrapolation, not a measurement**.

Recommendation: keep rebuilds through Phase 6, and add a 1k / 10k-instance TLAS benchmark early in
Phase 5a. Move refit and residency earlier only if that benchmark exceeds 2 ms.

**Measured (Phase 5a, 2026-12-08)**: `tests/rhi/rhi_tlas_benchmark_gpu_test.cpp` builds the TLAS
over a grid of instances of one 12-triangle BLAS on async compute. Median of 32 frames on an
RX 7900 XT (RADV, Mesa 26.2.6), validation off: **1k instances 0.38 ms, 10k instances 0.47 ms**.
Each frame waits for the GPU, so clocks stay low; under load the numbers should be no worse.
Both are well under 2 ms, so full rebuilds stay through Phase 6 and refit/residency remain in
Phase 7b.

### 4.4 `shader_lib` layout adjustments

Two hand adjustments were needed. Neither required a Slang reflection override.

- Structs holding a `DeviceAddress` (8-byte aligned) need explicit tail `padding` fields. Without
  them, C++ `sizeof` (rounded to 8) differs from the Slang scalar size: `DirectParams`,
  `IndirectParams` and `SpatialParams`.
- Arrays of records read with a fixed stride carry explicit trailing `padding` (`LightRecord`,
  `Meshlet`), so that the stride is a declared multiple rather than an accident of member order.

The Phase 5a generator must emit both automatically: round each struct to its largest member
alignment, and generate the matching `static_assert` checks.

### 4.5 MCP commit-to-visible latency and capture convergence

**Latency.** The viewer drains MCP requests before advancing the world and recording a frame, so a
committed edit appears in the **next recorded frame (1 frame)**. A6 checks this directly: a capture
taken right after `commit` contains the edit. Presentation adds the swapchain queue depth (FIFO, 2
frames in flight), which headless Weston cannot measure faithfully.

**Convergence.** Captures were taken at 480×270 in the default view and compared against a 256-frame
reference:

| `accumulate_frames` | RMSE (SDR, 0–1) | p50 nits | p99 nits |
| ---: | ---: | ---: | ---: |
| 1 (continues temporal history) | 0.105 | 66 | 2498 |
| 4 | 0.321 | 19 | 2489 |
| 16 | 0.223 | 44 | 2516 |
| 64 | 0.114 | 68 | 2514 |
| 256 | reference | 72 | 2513 |

- p95 and p99 telemetry are stable within 1 % from 4 frames onward, so 16 frames is enough for exposure decisions.
- The median is biased low below 64 frames, because one-bounce GI noise is heavy-tailed.
- Visually clean images need at least 64 frames.
- A single-frame capture in Temporal mode is better than a short Converge run, because it reuses the history.

The noise level is the main quality gap. It is the expected consequence of the "plain light
sampling, simple spatial filter" debt (prototype §6), which Phase 7a retires.

### 4.6 A9 agent session

Claude (Opus) acted as the LLM client over stdio against `kagami_mirror0 --offscreen --mcp
--validation sync`. Brief: "add a display by the window and give the reading corner a brighter
ceiling light, keeping exposure in check". Condensed transcript:

1. `initialize`, `tools/list`, then `scene_describe`.
2. `txn_begin`, then `entity_spawn plinth (0,0,-3)` → id 12, then `entity_spawn Avocado (0,0.8,-3) ×3.18` → id 13.
3. `light_set panel 60000 nits`, then `txn_commit`.
4. `view_capture 16`: p99_relative 18.5, `overdriven: false`. The SDR image looked washed out, and the false-color image showed large `+2 to +5 stops over white` regions on the floor and wall.
5. Camera aimed at the panel from the default position. `view_capture`: max 60000 nits but p99_relative 10.9. The panel covers less than 1 % of pixels.
6. Camera moved close to the panel. `view_capture`: p99_relative **390.6, `overdriven: true`**.
7. Fix: `txn_begin`, then `light_set panel 4000 nits` (32 × 153.6 nits is the flag limit), then `txn_commit`. `view_capture`: p99_relative 26.0, `overdriven: false`.
8. Rejected edit: `txn_begin`, then `entity_set_transform BoomBox → window plinth`. `view_capture` showed the BoomBox crowding the Avocado and leaving its own plinth empty, so `txn_rollback`.
9. `scene_describe` confirmed the BoomBox back at (1.6, 1.0, 1.0), with the new plinth, the Avocado and the 4000-nit panel kept.

The session produced zero validation messages.

### 4.7 Perception gaps found in A9

1. **The over-driven flag misses off-screen or small emitters.** An over-bright light outside the
   view, or one covering less than 1 % of pixels, raised scene luminance without tripping p99. The
   agent had to read false color or `max` and then move the camera to confirm.
   - Proposal for Phase 6: report the fraction of pixels per false-color band.
   - Also report the light-source luminance relative to exposure, as part of `scene_describe`.
2. **There is no list of spawnable primitives.** `scene_describe.assets` lists only loaded meshes,
   so "a box" or "a lamp" had to be improvised from plinths and models. Phase 6 should list
   procedural primitives and give asset sizes in meters.
3. **Asset bounds are in raw glTF units.** For example, the BoomBox reports 0.02 m and the Lantern
   25 m. The agent had to copy scales from existing entities. Normalized "authored size" metadata
   would remove the guesswork.
4. **Low-sample captures mislead on the median.** Noise biases p50 low below 64 frames (see §4.5).
   Captures should report the per-pixel sample count, or warn when the frame count is too low.

### 4.8 Charter and roadmap amendments

| Topic | Finding | Proposal |
| :--- | :--- | :--- |
| Pipeline creation (Charter §8) | Mirror-0 creates its 9 pipelines (8 compute, 1 mesh) synchronously at start-up. The RHI already supports a persisted `VkPipelineCache`, but the job-system async path is unused | Track as debt until Phase 7a, when the pipeline count grows. No Charter change |
| Required features (Charter §1) | `geometryShader` must be enabled because Slang declares the Geometry SPIR-V capability when a fragment shader reads `SV_PrimitiveID` (the VisBuffer). No geometry stage exists | Amend §1/§9.1 to list `geometryShader` as a capability-only requirement. It is universal on the target desktop GPUs |
| MCP tool names (Charter §21) | Tool names use underscores (`view_pick`), because MCP clients reject dots in tool names; dotted aliases are accepted on input | Amend §21 examples to underscore names |
| Sample assets (AGENTS §3.1) | The four CC0 glTF sample models are 8–11 MB each, above the 5 MB commit limit, so CMake fetches them at configure time with SHA-256 pins instead of committing them | No change; record the pattern in `assets/LICENSES.md` once `assets/` exists |
| Noise (roadmap Phase 7a) | Agent captures need ≥ 64 frames for clean images | No reorder needed: the denoiser contract in roadmap revision 3 already covers it. Phase 6 perception should expose the convergence state |

No roadmap phase needs to change order. Two Phase 5a follow-ups come out of this review:
- §4.3: add the TLAS instance-count benchmark.
- §4.4: make the generator emit tail padding.

## 5. Verification Log

| Check | Result |
| :--- | :--- |
| `dev` build + 41 ctests | Pass (`41/41`; `platform.wayland.live` excluded by preset; zero warnings, `clang-tidy` clean, zero Vulkan validation messages across sync & GPU-AV) |
| `asan` (ASan + UBSan + LSan) ctest | Pass (`40/40`; `apps.mirror0.perf` excluded on sanitizer builds; zero leaks, UB, or validation messages) |
| `tsan` ctest | Pass (`40/40`; zero data races or validation messages) |
| `gcc-dev` build + 41 ctests | Pass (`41/41`; zero warnings, zero validation messages) |
| Hosted CI (Linux Clang `dev`/`asan`/`tsan`/`release`, GCC `gcc-dev`, Windows `msvc-dev`, `clang-format`) | Pass on `01c9a3a` (re-verified on audit-fix push) |

### Audit Disposition Notes

All 13 confirmed findings from the Phase 4 external audit (8 major, 5 minor) and 2 of the 4
speculative findings (`readback.cpp` pre-execute state overwrite; `World` constructor and `tick()`
invariants) were fixed before this review. Remaining audit notes:

- **Windowed + `--mcp` history resize**: `Session` captures at its configured extent (default
  960×540), which recreates history textures via `ensureHistory` if different from the swapchain
  extent. Acceptable for the prototype because windowed MCP captures are infrequent; Phase 6/7a
  will separate capture targets if needed.
- **Meshlet normal-cone culling**: exact under uniform scale, which Mirror-0's runtime and MCP
  commands enforce (scalar scale only). Phase 7b cluster culling will generalize for non-uniform
  scales if introduced.
- **File size flag (AGENTS.md §4.6)**: `engine/renderer/src/aces.cpp` is 707 lines (below the
  800-line split threshold; flagged for awareness).

## 6. Unverified Scope

- **A10 physical HDR presentation.** Headless Weston has no HDR output, and the user's desktop is
  out of bounds for automated tests. A manual run of `kagami_mirror0 --hdr` on DP-1 is needed.
- **Tracy capture.** It was not recorded for this review. Per-pass GPU timestamps (§3) cover the
  A4 requirement.
- **Non-AMD GPUs and native Windows GPU runtime.** No test hardware is available.
- **GPU suites in CI.** By the owner's decision (cost), there is no self-hosted GPU runner. GPU
  suites run locally on the development machine, and hosted CI covers build and CPU tests only.
