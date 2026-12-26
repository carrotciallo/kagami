# Prototype "Mirror-0" — Minimal Vertical Slice

Status: draft for review · Last updated: 2026-12-07 · Revision 2 (incorporates external audit) · Roadmap phase: 4 (architecture gate)

## 1. Purpose

Mirror-0 is the smallest end-to-end program that exercises the Charter's riskiest assumptions together. It is a **gate, not a product**: its outcome is a written go/no-go review that confirms or amends [ARCHITECTURE_CHARTER.md](../ARCHITECTURE_CHARTER.md) before breadth work (Phase 5a+) starts.

Prerequisites: Roadmap Phases 0–3 complete.

## 2. Risks Retired

| ID | Assumption under test | Evidence produced |
| :--- | :--- | :--- |
| R1 | Render Graph barrier derivation is correct across the graphics and async-compute families, with the logical transfer queue mapped per Charter §7.2, at 2 frames in flight | Zero messages in Synchronization and GPU-Assisted Validation over long headless runs with scene mutations |
| R2 | Mesh-shaded Visibility Buffer + compute material resolve + inline `RayQuery` lighting fits a real-time budget with headroom for Phase 7a/7b | Per-pass GPU timestamps and memory totals on named hardware |
| R3 | Shared C++/Slang `scalar`-layout ABI via `shader_lib` holds for real GPU-written data (instances, indirect args, VisBuffer payload) | Reflection ABI tests + correct images |
| R4 | Linear Rec.2020 working space, photometric units and ACES 2.0 output produce physically correct, neutral images in SDR and HDR10 | Analytic, furnace, neutrality and PQ checks |
| R5 | MCP frame-boundary transactions, rollback and deterministic CPU state work end to end | State-hash equality after rollback and across tick-exact replays |
| R6 | HDR-aware perception (luminance AOV + nit telemetry + VisBuffer pick) is usable by an agent before final-quality denoising exists | Scripted MCP session + one recorded LLM session |
| R7 | Large-world precision: camera-relative upload and motion-vector rebasing | Origin-vs-far-origin comparison |

## 3. Scope

### 3.1 Scene
- A closed room (walls, floor, ceiling, one window opening) plus 3–6 static glTF sample models and one continuously rotating object driven by the fixed-step simulation (exercises motion vectors and TLAS updates).
- Lights: one directional sun through the window (`lx`), one spot light (`cd`, authored in `lm`), one emissive panel (nits). Conversions per Charter §4.
- Test scenes: a Lambertian furnace sphere in a uniform environment; an analytic lighting plane; the room translated 100 km from the origin.
- Sample assets come only from `CC0-1.0` or `CC-BY-4.0` sources, recorded in `assets/licenses.json`, each file under 5 MB.

### 3.2 Rendering (in)
- Mesh-shaded Visibility Buffer: task/mesh shaders, per-meshlet frustum + backface-cone culling; writes IDs, Reverse-Z depth and motion vectors.
- Compute material resolve: glTF metallic-roughness with base color, normal and metal-rough textures; `Rec.709 -> Rec.2020` at shader ingest.
- Direct lighting via inline `RayQuery` shadow rays (light sampling, no ReSTIR).
- One-bounce diffuse GI via inline `RayQuery`, with MIS against the directly sampled emissive panel (or emissive hits excluded on GI bounces) so emission is never counted twice.
- Temporal accumulation driven by motion vectors, reset on scene/camera/light commits; simple edge-aware spatial filter; unbiased `1/N` accumulation mode for tests and `accumulate_frames` captures.
- BLAS per mesh built once; TLAS rebuilt every frame on async compute; per-frame instance uploads through the logical transfer queue.
- ACES 2.0 Output Transforms (from ASWF `aces-core`, Apache-2.0) for SDR and HDR10 PQ (1000 cd/m² preset), with Bradford-adapted `Rec.2020 -> AP0` input; SDR and `HDR10_ST2084` swapchains with `VK_EXT_hdr_metadata`; single linear-light output encode; headless offscreen mode with identical passes.
- 2 frames in flight with deferred resource retirement; Tracy CPU/GPU zones on every pass.

### 3.3 Runtime (in)
- Minimal scene store in `runtime`: entities with transform, mesh, material and light components; double-precision world positions converted to camera-relative `float32` at upload; previous-frame transforms rebased to the current origin.
- Fixed-step 60 Hz simulation with render interpolation; per-tick state hash.
- glTF loaded at runtime (temporary shortcut, §6).

### 3.4 MCP (in)
stdio transport only; no tool accepts filesystem paths. Tools, all applied at frame boundaries, journaled with the tick index of the commit:

| Tool | Behavior |
| :--- | :--- |
| `scene.describe` | Entities, components, units, bounds; JSON matching the tool's published schema |
| `txn.begin` / `txn.commit` / `txn.rollback` | Transaction control; commit/rollback take effect at the next frame boundary |
| `entity.spawn` / `entity.remove` | From the loaded mesh library |
| `entity.set_transform` | Absolute meters (`double`), degrees accepted and normalized (Charter §4) |
| `light.set` | Intensity in `lm` / `cd` / `lx` / nits, converted per Charter §4 |
| `view.set_camera` | Position/orientation, exposure (`EV100`) |
| `view.capture` | Optional `accumulate_frames` (pauses simulation ticks while accumulating). Returns inline: SDR PNG, false-color luminance PNG, nit percentiles (p50/p95/p99, max reported but not used for exposure decisions) |
| `view.pick` | `(u, v) -> EntityID / MaterialID / WorldPos` with `WorldPos` in absolute `double` meters |

### 3.5 Out of scope
Upscaling (any), frame generation, scRGB output, platform display peak-luminance query, low-latency pacing, 2D/HD-2D, text/UI and any debug overlay, physics, animation, audio, scripting, ECS/schema generator, asset cooker, streaming, ReSTIR, radiance cache, specular GI/reflections, sky/translucent 3D/particles, Hi-Z occlusion culling, cluster LOD, TLAS residency tiers, Windows runtime, multi-GPU-vendor performance claims.

## 4. Acceptance Criteria

Measured on the development machine: AMD RX 7900 XT (hardware RT, 20 GB), Mesa RADV (version recorded in the review), Linux/Hyprland, 4K mini-LED HDR display. All criteria except A10's physical-display part and A9 are automated.

| ID | Criterion | Threshold |
| :--- | :--- | :--- |
| A1 | Build hygiene | Every host-available preset builds with zero warnings; MSVC builds in hosted CI; `clang-tidy` clean; layering check green |
| A2 | Sanitizers | CPU unit tests clean under ASan+UBSan; job system clean under TSan |
| A3 | Validation | 1,000-frame headless Synchronization Validation run and a separate 120-frame GPU-Assisted Validation run, both with camera path, rotating object and MCP `spawn` / `remove` / `set_transform` / `light.set` / `rollback` edits at 2 frames in flight: **zero** messages in each |
| A4 | Performance & memory | 1920×1080 native, ≥ 1.5 M triangles inside the frustum, ≥ 90 % screen coverage, all three light types + GI active: total GPU frame ≤ 8.0 ms (leaving Phase 7a/7b headroom); total GPU allocation ≤ 2.0 GB with a per-category breakdown. Per-pass timestamps recorded. Labeled "RDNA 3 only" |
| A5 | Image correctness | (a) Furnace: convex Lambertian sphere (`F0 = 0`) in a uniform `L = 1` environment, 256-frame `1/N` accumulation, pre-DRT linear Rec.2020: `|mean − 1.0| ≤ 0.01`. (b) Analytic: Lambertian plane (albedo ρ) under a sun of E lx yields `ρE/π` nits within 1 %; point-light inverse-square falloff within 1 %. (c) Neutrality: sRGB-white albedo under a D65 light through Rec.709→Rec.2020→AP0→ACES 2.0 SDR yields `max(|R−G|, |G−B|, |R−B|) ≤ 1` in 8-bit output. (d) FLIP goldens for 3 room views are locked only after (a)–(c) pass and serve as regression tests, not correctness evidence |
| A6 | Transactions | `begin → spawn/move/light edits → rollback` restores a state hash equal to the pre-transaction hash; after `commit`, a capture with `accumulate_frames` reflects the edit and a capture of the very next frame shows no pre-commit history |
| A7 | Determinism | Replaying the tick-stamped MCP command log produces identical per-tick state hashes across 3 runs |
| A8 | Perception | `view.pick` returns the correct EntityID and a WorldPos within 1 mm for 20 scripted probe points (including in the 100 km scene); p99 nits flag a deliberately over-driven emissive and do not flag the normal scene |
| A9 | Agent demonstration (not a CI gate) | One recorded session in which an LLM client over stdio builds a small arrangement from a text brief, notices over-exposure from p99 telemetry, fixes it, and rolls back one rejected edit |
| A10 | HDR output | Automated: headless PQ captures of a test pattern decode to 100/203/400/1000 cd/m² within 2 %. Manual (recorded): the HDR10 swapchain presents on the HDR display with correct metadata and the steps are distinct below the display peak |
| A11 | Large-world precision | The room at 100 km from the origin renders within the FLIP threshold of the origin render, and motion vectors under an identical camera path differ by ≤ 0.01 px |

The A4 report distinguishes the **same-frame GPU span** (earliest pass begin to latest pass end)
from the **GPU completion interval** (the difference between adjacent sampled frames' final
timestamps). With two frames in flight, a span can include another frame's work; it is not the
steady-state frame interval, and a sum of per-pass medians does not measure idle GPU time.
Both metrics report median/p95 after 60 warmup frames. Missing timings break the completion
sequence, and a single timed frame has no completion interval. The gate applies to the **GPU frame
time**: the span less what overlaps the previous frame, so the smaller of the two. Until Phase 7b B6
it applied to the span on the RX 7900 XT only, where frames barely overlap; on an NVIDIA L4 the same
frames have a span of 18.8 ms and a completion interval of 9.5 ms. From Phase 7a M3 until M5 the gate was
relaxed (10.5 ms in M3, 11.5 ms in M4, 10.5 ms from M4b; docs/rendering.md §12). Since M5 the
scene renders at 2560×1440 through TAAU from at most 1920×1080 internal, with dynamic resolution
(docs/rendering.md §7.3), and the gate is back at 8 ms.

## 5. Work Breakdown

Each step ends green on its own headless tests (both validation passes) before the next starts.

1. **Skeleton & harness**: entity store, fixed-step loop with interpolation, state hash, camera-relative upload, offscreen mode, image readback, test harness for both validation passes.
2. **Geometry path**: glTF load → meshlets (meshoptimizer) → BDA buffers → mesh-shaded VisBuffer with culling, depth and motion vectors; ID debug visualization; large-world (A11) test.
3. **Material & color**: compute resolve with bindless textures, color conversion, ACES 2.0 SDR then HDR10 PQ output + swapchain; neutrality (A5c) and PQ decode (A10) tests.
4. **Acceleration structures**: BLAS per mesh, per-frame TLAS on async compute, instance uploads on the logical transfer queue, all through the Render Graph.
5. **Direct lighting**: `RayQuery` shadows for sun, spot and emissive panel; analytic tests (A5b).
6. **Indirect lighting**: one-bounce diffuse GI with MIS, temporal accumulation with commit resets, spatial filter, `1/N` mode; furnace test (A5a).
7. **Goldens**: lock FLIP goldens for the room views.
8. **MCP server**: stdio transport, tools in §3.4, tick-stamped journal, transactions at frame boundaries.
9. **Perception**: luminance AOV, percentiles, VisBuffer pick with absolute positions, `accumulate_frames`.
10. **Hardening**: full A3 runs, A4 performance/memory pass, Tracy capture for the review.
11. **Review**: write `docs/rfc/0001-mirror-0-review.md`.

## 6. Allowed Shortcuts (Tracked Debt)

Every Charter requirement not implemented by Mirror-0 is listed here. Shortcuts not in this table are not allowed.

| Shortcut | Charter rule temporarily bent | Removed in |
| :--- | :--- | :--- |
| glTF parsed at runtime instead of cooked binary | §19.3, §20 | Phase 5a |
| Hand-written component structs and `shader_lib` mirrors | §19.2 | Phase 5a |
| Hand-written MCP tool definitions and JSON schemas | §19.2 | Phase 6 (JSON Schema generator lands in Phase 5a) |
| Fixed component set instead of archetype ECS | §19.1 | Phase 5a |
| MCP without capability scoping or per-transaction budgets (stdio only, no path arguments) | §21.3 | Phase 6 |
| No two-phase Hi-Z occlusion culling, no cluster LOD | §9.1, §9.3 | Phase 7b |
| No reactive-mask consumers (mask buffer written but unused) | §9.1, §14.2 | Phase 8 |
| Diffuse one-bounce GI only; no specular GI, RT reflections, sky, or translucent 3D/particles | §10.1, §10.2, §13 | Phase 7a |
| Plain light sampling, no ReSTIR / radiance cache | §10.2 | Phase 7a |
| Temporal accumulation + simple spatial filter instead of the engine denoiser; no TAAU (native resolution only) | §10.4, §12 | Phase 7a |
| Full TLAS rebuild every frame | §9.2 | Phase 7b |
| No streaming or residency feedback | §20 | Phase 7b |
| HDR10 only (no scRGB), fixed 1000 cd/m² preset, no platform display peak-luminance query | §11.3 | Phase 7a |
| No 2D/UI pass, so Stage 7/8 composition is trivial (no UI target) | §13 | Phase 8 |

## 7. Dependencies Requiring Approval

| Library | License | Use |
| :--- | :--- | :--- |
| Slang (pinned) | Apache-2.0 WITH LLVM-exception | Shader compilation (approved with Phase 0) |
| Vulkan-Headers / loader | Apache-2.0 | Vulkan API |
| Vulkan Memory Allocator | MIT | GPU allocation |
| volk (optional) | MIT | Function loading |
| cgltf | MIT | Runtime glTF parsing (temporary) |
| meshoptimizer | MIT | Meshlet generation |
| stb_image / stb_image_write | MIT or public domain (dual) | Texture decode, PNG capture encode |
| yyjson (or equivalent) | MIT | JSON (scenes, MCP, cooker, schemac) |
| Tracy | BSD-3-Clause | Profiling |
| FLIP (NVlabs) | BSD-3-Clause | Image regression in tests; it bundles stb_image, so only one translation unit defines `STB_IMAGE_IMPLEMENTATION` |
| doctest (or equivalent) | MIT | Unit tests |
| ACES 2.0 (`aces-aswf/aces-core`) | Apache-2.0 (since 2025-09) | Output Transform reference; older Academy-licensed snapshots and ports are not used |

## 8. Go/No-Go Review Questions

The review document must answer each with measured evidence:

1. Did the Render Graph pass both validation passes without any hand-inserted barrier? If not, what design change is required?
2. What do the VisBuffer resolve, shadow rays, GI rays and TLAS rebuild cost per pass, and which one dominates? What is the frame budget for Phase 7b?
3. Is TLAS rebuild-every-frame viable for Phase 5–6 scene sizes, or must residency/refit move earlier?
4. Did any `shader_lib` layout need manual adjustments that the Phase 5a generator must handle?
5. What is the measured MCP commit-to-visible latency in frames (target ≤ 2), and how many `accumulate_frames` does a usable capture need?
6. Could the agent in A9 succeed from perception output alone? Which perception data was missing or misleading?
7. Which Charter sections need amendment, and which roadmap phases change order as a result?

### Deterministic camera sequence

Run a sample two-shot, 1080p SDR sequence from the repository root:

```sh
kagami_mirror0 --sequence tests/fixtures/camera-sequence.json --out capture
kagami_mirror0 --sequence tests/fixtures/camera-sequence.json --benchmark
kagami_mirror0 --sequence tests/fixtures/camera-sequence.json --benchmark --upscaler fsr3
```

`--sequence` takes the path of a JSON track or, without `.json`, the name of a cooked one in
`--assets`. `kagami_cook` cooks `<name>.track.json` with a meta into a `.ktrack`
(`runtime::CameraTrack`), which plays the same frames.

Sequence JSON version 1 has `version: 1`, optional `fps` (24 by default), and
`shots`, an ordered nonempty array of objects with nonempty `frames` arrays.
Each camera frame supplies `position` (meters), `rotation` (unit xyzw quaternion),
`verticalFov` and `shutterAngle` (radians), `focalLength` and `focusDistance`
(meters), `fNumber` (0 for a pinhole), and `ev100` (manual exposure). Optional
`bladeCount` and `tiltShift` use the scene Camera units. The app validates the
entire track before initializing Vulkan, and the cooker rejects an invalid one.
Each record drives exactly one rendered frame. The simulation stands still, or with `--animate` runs
on by `1 / fps` seconds from each frame to the next, so particles and moving bodies are the same at the
same frame each time. At the start of each shot the previous view equals the current view and temporal
history resets.

A shot can also hold settings for all of its frames:

- `post`: any of `bloom`, `flare`, `glare` and `vignette` (0 to 1) and `look` (`aces` or `agx`).
  Missing fields keep the value of the command line option of the same name.
- `sun`: replaces the scene's Sun light, and needs one. All of `rotation` (it shines along its
  local -Z), `intensity` (lx), `color` (linear Rec.2020) and `angularRadius` (radians) are
  required, as in the scene's `Light`. Without `sun` the shot uses the scene's light.

`tools/blender/camera_track.py` writes such a track from the camera of a Blender scene:

```sh
blender -b film.blend --python tools/blender/camera_track.py -- --out film.track.json --ev100 9
```

It samples every frame of the scene's range after constraints, drivers and frame handlers. A shot
starts where a marker binds a camera or the active camera changes. `--ev100` is the exposure of
frames whose Blender exposure is 0; an animated Blender exposure is subtracted from it. Orthographic
cameras and lens shifts are errors. The sequence renders 16:9, so other film formats lose or gain
image at the sides.

Export writes `000001.png`, etc., and `timings.csv` to a new or empty directory.
With `--exr` it also writes `000001.exr`, etc.: the scene radiance before the DRT in linear
Rec.2020 nits, as uncompressed 32-bit float R, G and B (24 MB per 1080p frame).
CSV times are authored times (`(frame - 1) / fps`), not wall time. GPU spans are
assigned by device submission frame and missing observations have blank cells.
Both modes use native render scale and honor `--upscaler taau|fsr3` (default TAAU).
Vendor upscalers are rejected here until their runtime fallbacks can be distinguished
from successful dispatches. The log identifies the observed GPU upscaler pass and
whether pixel readback was present in the first timed frame.
Benchmark mode uses the same track without any pixel readback or PNG encoding.
It reports GPU span p50/p95 separately from export throughput. Use
`python3 tests/support/mirror0_sequence.py PATH_TO_BINARY` for CPU-side CLI
validation, add `--gpu` for the Mirror-0 capture/history smoke, or `--upscalers`
for both export and benchmark of each supported upscaler.
