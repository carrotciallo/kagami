# Kagami Engine — Delivery Roadmap

Status: draft for review · Last updated: 2026-12-07 · Revision 2 (incorporates external audit)

This roadmap orders the work defined in [ARCHITECTURE_CHARTER.md](../ARCHITECTURE_CHARTER.md) into phases with measurable exit criteria. It is risk-driven: the earliest phases prove the assumptions the rest of the Charter depends on, and Phase 4 ([prototype.md](./prototype.md)) is an explicit go/no-go gate on the architecture itself.

## Planning Rules

1. **Exit criteria are gates.** A phase is done only when every exit criterion is met and verified per AGENTS.md §4 (real exit codes, zero validation messages in both validation passes, sanitizers clean). Unverifiable items are listed as such, never assumed.
2. **Automated gates only.** Every exit criterion is checked by a test or script with a pass/fail result. Visual inspection and profiler captures are supporting evidence, never the gate itself (the only exceptions are the physical HDR display check, recorded with a photo/measurement note, and the Phase 11 human playtest gate).
3. **One vertical path before breadth.** No subsystem is built ahead of the phase that consumes it (AGENTS.md §3.4, YAGNI).
4. **Dependencies are approved per phase.** Each phase lists the third-party libraries it intends to introduce; each still requires explicit approval and license verification at integration time.
5. **Shortcuts are tracked debt.** Any deviation from the Charter allowed inside a phase is listed with the phase that removes it.
6. **Rollback & determinism are cumulative.** Every phase that adds simulation state (ECS, Jolt, Luau-visible state, Box2D, animation) re-runs the snapshot → mutate → rollback hash test and the 3-run replay test with that state included.
7. **Hardware truth.** Performance numbers name the GPU, driver and resolution. The development machine is an AMD RX 7900 XT (RDNA 3, hardware ray tracing, 20 GB, Mesa RADV) on Linux/Hyprland with a 4K mini-LED HDR display (10-bit output; Wayland color management active; RADV exposes `HDR10_ST2084` and `EXTENDED_SRGB_LINEAR` surface color spaces). Memory gates are measured against the Charter's 8 GB baseline, not the 20 GB available. RDNA 2, NVIDIA Turing+ and Intel Arc numbers are **unverified** until test hardware is obtained.
8. **README sync.** Closing any phase (or changing presets, pinned dependencies, or verified hardware scope) updates [README.md](../README.md) per AGENTS.md §3.5.

## Phase Overview

| Phase | Name | Primary risk retired |
| :--- | :--- | :--- |
| 0 | Repository & Toolchain Foundation | Build hygiene, layering enforcement, Slang pinning, scalar-layout ABI |
| 1 | Core & Platform | Job system correctness, Wayland/Win32 platform layer |
| 2 | RHI Bring-Up | Vulkan 1.4 + RT + mesh shading, queue fallbacks, 2 frames in flight, headless validation |
| 3 | Render Graph | Automatic barrier derivation passing both validation passes; async compute |
| 4 | **Prototype "Mirror-0"** (gate) | VisBuffer + inline-RayQuery lighting viability; HDR10 output; MCP transactional loop end to end |
| 5a | Schema, ECS & Cooker | Single schema source, archetype ECS, offline cooker |
| 5b | Tier 1 Physics & Deterministic Replay | Jolt determinism, snapshot/rollback, replay |
| 6 | MCP Control Plane v1 & Scripting | Full agent workflow on the real data model; stateless Luau |
| 7 | Lighting Quality, Culling & Residency | ReSTIR, specular GI/reflections, denoiser, TAAU, Hi-Z, cluster LOD, TLAS residency, streaming, full HDR |
| 8 | 2D, HD-2D, Text & UI | HD-2D temporal/shadow guardrails, CJK text, UI composition, Box2D |
| 9a | Animation & GPU Skinning | Skinned motion vectors and BLAS refit without ghosting |
| 9b | Audio & RT Acoustics | Real-time audio thread, Steam Audio, acoustic rays |
| 10 | Vendor Adapters & Windows Parity | Optional FSR/DLSS/XeSS-SR, FG, low-latency; Windows runtime |
| 11 | Showcase Game | End-to-end proof of all engine features in a genuinely fun, exportable Windows & Linux game |
| T2 | Tier 2 GPU Simulation (optional) | AVBD / MLS-MPM, benchmark-gated |
| R | Research Tracks (continuous) | Charter §23 items, never blocking |

Phases 0–4 are sequential. 5a precedes 5b and 6. Later phases may overlap only where their inputs are complete; Phase 11 closes after all earlier numbered phases are complete.

---

## Phase 0 — Repository & Toolchain Foundation

**Goal**: An empty but fully enforced engine skeleton.

- Root `CMakeLists.txt`; `CMakePresets.json` with presets `dev` (Clang, Debug), `asan` (ASan+UBSan), `tsan`, `release`, `gcc-dev`, `msvc-dev`, using host-OS `condition` blocks so each host only sees presets it can build.
- `cmake/` helpers: warning flags per AGENTS.md §4.2, FP-determinism flags for simulation targets, Slang fetch with SHA-256 pin, Slang→SPIR-V rule with warnings-as-errors, `-fvk-use-scalar-layout` and an explicit matrix-layout flag.
- Empty module targets for every `engine/<module>` with layered `target_link_libraries`; a layering check (include-graph scan) run in CI.
- `.clang-format`, `.clang-tidy`, test framework, SPDX header check.
- `shader_lib` ABI test using the Slang reflection API (CPU only): `float` followed by `float3`, `float3[2]` stride, nested structs, `float3x4` and `float4x4` orientation/stride — all must match the C++ `static_assert`s.
- Hosted CI: build + CPU tests on Linux (Clang, GCC) and Windows (MSVC).

**Exit criteria**
- Every preset available on the host configures and builds with zero warnings; `clang-tidy` clean; MSVC builds in hosted CI.
- Layering check rejects an injected upward include, an injected same-layer include, and a `<vulkan/vulkan.h>` include outside `engine/rhi/src/`.
- Slang reflection ABI test passes for every case above and fails when the scalar-layout flag is removed (proving the test is sensitive).

**Dependencies to approve**: Slang, test framework (e.g., doctest), Vulkan-Headers.

**Outcome (2026-12-07)**: Slang v2026.22.1 and doctest v2.5.3 integrated with SHA-256 pins. Vulkan-Headers was approved but is integrated in Phase 2, its first consumer (YAGNI). Post-audit hardening: the layering check normalizes include paths, rejects `..` segments, misplaced public headers, prefixed vendor SDK paths and transitive includes (`DEPS` lists direct dependencies only); negative fixtures assert both a failing exit and the diagnostic; the ABI test derives its Slang session from the build's `KAGAMI_SLANG_FLAGS` and also covers struct tail padding, `uint64_t` device addresses, nested arrays and `float3x3`; FP contraction is disabled for every first-party target.

---

## Phase 1 — Core & Platform

**Goal**: The L0 services everything else stands on.

- `core`: arenas/pools, generational `Handle<T>`, `kagami::Error` + `std::expected` conventions, `KAGAMI_ASSERT`, math (vectors, quaternions, double-precision world positions, camera-relative conversion), color matrices (Rec.709→Rec.2020, Bradford-adapted Rec.2020→AP0), photometric conversions (Charter §4), deterministic PRNG, fixed-step clock, logging, work-stealing job system.
- `platform`: Wayland (xdg-shell, fractional scale, `libxkbcommon` keymaps, `relative-pointer-unstable-v1` + `pointer-constraints-unstable-v1` for mouse-look, `libdecor` loaded at runtime for compositors without server-side decorations), Win32 (X11 is not supported, Charter §1); timestamped keyboard/mouse events; file I/O abstraction. Gamepad backends move to Phase 6, where action mapping first consumes them (tracked debt).

**Exit criteria**
- Unit tests pass under ASan+UBSan; job-system stress tests pass under TSan with zero reports.
- Platform tests at protocol level: surface creation, configure/ack, keymap, pointer lock, input timestamps. A visible window is mapped in tests with a test-only `wl_shm` buffer on the installed compositor (Hyprland; compositor name and version recorded). Other compositors are listed as unverified. Interactive window gating moves to Phase 2, once a swapchain exists.
- Win32 path builds in hosted CI (**runtime on Windows unverified** until a Windows test machine exists).
- Determinism test: PRNG, fixed-step clock and color/photometric conversions produce identical results across 3 runs.

**Dependencies to approve**: wayland-protocols, libxkbcommon, libdecor (runtime-loaded system library).

**Outcome (2026-12-07)**: `core` and `platform` landed; X11 dropped (Charter §1). Wayland verified on Hyprland 0.57.2 (scale 1, `wp_fractional_scale_v1` available, server-side decorations via `xdg-decoration`); Hyprland does not advertise `zwp_input_timestamps_v1`, so event times fall back to receive-time `CLOCK_MONOTONIC` and the nanosecond path is unverified at runtime. Pointer-lock tests cover the request and release only: activation (`locked` + relative motion) needs pointer focus and is unverified in unattended runs. Window tests run on a private headless Weston (`tests/support/headless_wayland.sh`), never the developer session; the live-session variant is opt-in (`ctest --test-dir build/<preset> -L live`) and requires real input devices. Weston has no xdg-decoration, so headless windows go through libdecor; sanitizer builds point libdecor at its built-in fallback plugin, because its GTK/Cairo plugins pull in uninstrumented GLib/fontconfig (LSan/TSan reports in third-party frames that the suppression policy does not allow masking). Headless Weston has no seat, so the keyboard and pointer-lock cases skip there and run only in the live variant. The `mingw-cross` preset (MinGW-w64 GCC) runs the CPU tests and a real Win32 window test under Wine on the same headless compositor; it is local-only because hosted Ubuntu lacks a MinGW GCC >= 14. `platform.win32` also runs natively on the hosted Windows runner (no GPU, no interactive user), so window creation, DPI scale, UTF-16 titles and pointer-lock release are verified on Windows; DPI changes, raw-input deltas, focus-driven lock activation and multi-monitor behaviour remain unverified until a Windows test machine exists. Other compositors and the Win32 runtime remain unverified; gamepad backends are tracked debt for Phase 6.

---

## Phase 2 — RHI Bring-Up

**Goal**: A narrow, validated Vulkan 1.4 backend covering exactly what Phases 3–4 consume.

- Device creation: `apiVersion >= 1.4.0` + full Charter §1 feature/extension check + precise refusal report.
- Logical queues with family fallbacks (Charter §7.2); host-reset timestamp pools.
- Global bindless set, BDA buffers, VMA allocation with per-category budgets, timeline semaphores, **2 frames in flight** with deferred resource retirement.
- Swapchain (SDR and HDR10) plus a **headless offscreen mode** with no surface; window resize/close on Wayland.
- Pipeline creation from pinned-Slang SPIR-V, async creation + `VkPipelineCache`.
- BLAS/TLAS build and refit API; device-fault reporting and breadcrumb markers.
- Self-hosted GPU CI runner on the development machine: trusted branches only (no fork PRs), concurrency 1, timing gates only when the GPU is otherwise idle.

**Exit criteria**
- Headless tests: mesh-shader triangle, compute `RayQuery` against a one-triangle BLAS/TLAS, bindless texture sampling, buffer upload on the logical transfer queue — expected pixels with **zero** messages in both the Synchronization and GPU-Assisted validation passes.
- Resize/close stress test on Wayland passes with zero validation messages.
- Device-lost handling verified by fault injection (simulated `VK_ERROR_DEVICE_LOST` + mock fault info → breadcrumb dump). No live GPU hang in automated tests.

**Tracked debt**: test-only manual barriers in Phase 2 tests (Charter §8.1) — removed in Phase 3.

**Dependencies to approve**: Vulkan Memory Allocator, optionally volk.

**Outcome (2026-12-07)**: `rhi` landed with Vulkan-Headers and volk at `vulkan-sdk-1.4.363.0` (Apache-2.0 OR MIT; MIT) and VMA `v3.5.0` (MIT), fetched with SHA-256 checks; volk loads every entry point, so one `Device` exists per process. Verified on an AMD RX 7900 XT (RADV, Mesa 26.2.6, Vulkan 1.4): mesh-shader triangle with +Y-up orientation, compute `RayQuery` against a one-triangle BLAS/TLAS before and after a TLAS refit (every ray compared with a CPU point-in-triangle test), bindless sampling of three textures, transfer-queue upload with a queue-family ownership transfer (RADV maps the logical transfer queue to the compute family), GPU timestamps, async pipeline creation with a persisted `VkPipelineCache`, memory budgets and deferred retirement, and device-lost fault injection with a breadcrumb report. All of them report zero validation messages in both passes (`rhi.gpu.sync`, `rhi.gpu.gpuav`), as does the Wayland swapchain stress test (`rhi.wayland.*`: three window lifetimes, client-driven extent changes, a zero-extent frame, HDR10 request) on a private headless Weston with its GL renderer. The GPU-AV pass runs with Core Check disabled, as the layer recommends (the Synchronization pass keeps it), and filters only `WARNING-Setting-Limit-Adjusted`, the layer's notice about limits and features it changes for its own instrumentation. Loader warnings about disabled implicit layers are logged, not counted. GPU suites keep driver libraries loaded until exit (`VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING=1`), because LeakSanitizer otherwise reports allocations rooted in unloaded driver globals; TSan suppresses one lock-order inversion inside the loader and validation layer (`tests/support/tsan_suppressions.txt`). **Unverified**: HDR10 output (headless Weston offers only `SRGB_NONLINEAR`, so only the SDR fallback ran), compositor-initiated resizes during presentation, real `VK_EXT_device_fault` data (only the injected path ran), NVIDIA/Intel drivers, and the Windows runtime (`mingw-cross` and MSVC only build the RHI; Wine is not a validation target). Hosted CI has no GPU, so the GPU suites skip there (exit 77). The self-hosted GPU runner is not registered yet: it needs a registration token and a persistent service on the development machine, and waits on the owner's approval. Until then, GPU suites run locally with `KAGAMI_REQUIRE_GPU=1`. The external audit (Gemini 4 Neon) found these defects, all fixed:
- Abandoned command lists could hang `beginFrame()` on unwritten timestamp queries, or be submitted in a later frame.
- Swapchains could select a format `rhi::Format` cannot describe, and could rebuild every frame when the surface clamps or dictates the extent; a zero-extent (minimized) surface now builds nothing.
- Error paths leaked the storage of acceleration structures and swapchain images.
- Barrier, build and submit recording allocated from the heap on every call.
- Several calls skipped device-lost checks or input validation.
- The tests could pass vacuously for pipeline-cache persistence and deferred retirement, and did not catch validation messages emitted during device destruction. ctest now also fails on any logged validation message.

---

## Phase 3 — Render Graph

**Goal**: All GPU work flows through the declarative graph.

- Pass declaration API, resource versioning, `synchronization2` barrier/layout derivation, queue-family ownership transfers, timeline waits across logical queues, transient aliasing, dead-pass culling.
- Tracy integration with GPU timestamp zones per timed queue; calibrated timestamps when available.

**Exit criteria**
- Graph test suite (diamond dependencies, cross-family producer/consumer, aliased transients, culled branches) passes with **zero** messages in both validation passes; Phase 2 manual barriers removed.
- Cross-family ownership tests run on default RADV (graphics ↔ compute family) and, if stable, with `RADV_PERFTEST=transfer_queue` (result recorded either way).
- Automated overlap assertion: calibrated GPU timestamps show async-compute and graphics intervals overlapping in a synthetic workload.
- Aliasing reduces transient memory in a synthetic graph by a measured amount; result recorded.

**Dependencies to approve**: Tracy.

**Outcome (2026-12-07)**: `render_graph` (L2, design in [render_graph.md](./render_graph.md)) owns all synchronization: the Phase 2 GPU suites and the Wayland swapchain test now record through it, and no test writes a barrier by hand. The CPU plan is unit-tested without a GPU (`render_graph.unit`: diamond, culled branch, cross-queue ownership halves and waits, wait ordering, aliasing intervals, presentation and queue hand-over on export, external waits). On the RX 7900 XT (RADV, Mesa 26.2.6) the GPU suite (`render_graph.gpu.*`) passes with zero validation messages in both passes: a diamond across the graphics and async-compute families with a culled branch, a texture uploaded on the transfer queue and sampled on the graphics queue, a six-buffer transient chain, and async-compute / graphics overlap. Cross-family ownership was run on default RADV (logical transfer queue on compute family 1, index 1) and with `RADV_PERFTEST=transfer_queue` (dedicated transfer family 3); both are stable and registered as separate ctest variants. Measured results: the transient chain needs 24 MiB unaliased and 8 MiB aliased (66.7 % saved), and the busy-loop passes on the two queues ran ≈3.5 ms each with ≈3.1 ms of overlap. Overlap is measured on raw device ticks, which share one time domain across queues; `calibrateTimestamps()` additionally maps them onto the host clock. Tracy v0.15.0 (BSD-3-Clause, SHA-256 pinned) is built only by the `profile` preset (`KAGAMI_ENABLE_TRACY`): CPU zones in `core`, GPU zones per timed queue forwarded from resolved pass timestamps. The RHI gained placed resources in memory blocks, memory requirements queries, concurrent acceleration-structure storage and calibrated timestamps. **Unverified**: a live Tracy capture (the client builds and runs with the suites, but no profiler was connected), GPU-zone placement without calibrated timestamps, and every non-RADV driver. The external audit (Gemini 4 Neon) found these defects, all fixed:
- Cross-queue concurrent acceleration structures kept a source scope from the previous queue in the consumer's barrier.
- Aliasing a texture over a write-only predecessor dropped the predecessor's accesses from the layout transition.
- Buffers and textures could share a `bufferImageGranularity` page; they are now packed in separate regions.
- `calibrateTimestamps()` was advertised without checking the device and host time domains; AS-scratch buffers ignored their alignment in placement queries.
- Tracy GPU contexts and query ids were per graph, so two graphs collided; unwritten (zero) timestamps were published; `execute()` could run twice in one frame and overwrite a slot's timings.
- Untouched resources exported an invalid sync point, swapchain images could be used off the graphics queue, unexported, or presented twice from one batch; read-only depth attachments were missing from the RHI.
- The tests did not cover mixed texture/buffer aliasing on the GPU, memory-block budgets, or unwritten and uncalibrated timestamps in the overlap test.

---

## Phase 4 — Prototype "Mirror-0" (Architecture Gate)

Defined in [prototype.md](./prototype.md): a closed room rendered through the mesh-shaded Visibility Buffer, lit only by inline-RayQuery direct lighting and one-bounce diffuse GI, output through ACES 2.0 in SDR and HDR10, driven by a minimal fixed-step runtime and a stdio MCP server with frame-boundary transactions, HDR-aware capture and VisBuffer picking.

**Exit**: all acceptance criteria in prototype.md, followed by a written go/no-go review (`docs/rfc/0001-mirror-0-review.md`) that confirms or amends the Charter and fixes the Phase 7 frame budget.

---

## Phase 5a — Schema, ECS & Cooker

**Goal**: Replace the prototype's data shortcuts with the Charter's data model.

- Schema language + generator in `tools/` emitting C++ structs, reflection, binary serializer, JSON Schema, and `shader_lib` mirrors (Charter §19.2).
- Archetype ECS with declared read/write system scheduling on the job system.
- JSON source scenes with schema version + migration; cooked binary runtime format.
- Offline cooker: glTF ingest, meshlets + cluster LOD (meshoptimizer), BLAS LODs, BC7/BC6H KTX2, GUID + content-hash cache, incremental re-cook, file watching, hot reload at frame boundaries.

**Exit criteria**
- Generated shader_lib mirrors pass the Phase 0 reflection ABI test; no hand-written duplicates of generated types remain.
- Cooker re-cooks only changed assets (cache-hit counters); prototype glTF runtime loading removed.
- Snapshot → mutate → rollback restores a byte-identical ECS state hash; 3-run replay identical.

**Dependencies to approve**: KTX/BCn encoder, content hash (xxHash or BLAKE3), JSON library if not approved in Phase 4.

---

## Phase 5b — Tier 1 Physics & Deterministic Replay

**Goal**: Gameplay-truth physics under the determinism contract.

- Jolt (double precision, cross-platform-deterministic build) on the core job system.
- Replay capture: input + tick-stamped command log + snapshot.
- Large-world test scene (≥ 100 km extents) exercising origin rebasing.

**Exit criteria**
- 10-minute recorded session replays with identical per-tick state hashes across 3 runs (same binary, same machine).
- Snapshot → mutate → rollback restores a byte-identical hash including Jolt state.
- Physics at 100 km from origin behaves within tolerance of the same scene at the origin.

**Dependencies to approve**: Jolt Physics.

---

## Phase 6 — MCP Control Plane v1 & Scripting

**Goal**: The agent-native workflow on the real data model.

- MCP tools generated from the schema; capability scoping, journaling with tick indices, per-transaction budgets, stdio/loopback-only transport (Charter §21.3).
- Semantic layout primitives validated by Tier 1 physics queries.
- Perception: false-color luminance AOV, nit percentiles, VisBuffer pick (absolute `double` positions), geometric queries, `accumulate_frames` captures.
- Luau host: stateless per-tick handlers, state only in ECS components, PRNG wired to `core`, no wall clock/filesystem/network, instruction budget, errors contained in the host adapter.
- Action-mapped input (Charter §18) and gamepad backends in `platform` (Linux evdev, Windows GameInput/XInput), recorded into the replay input stream.

**Exit criteria**
- An LLM-driven session (recorded transcript) builds a multi-object scene from a text brief, detects an over-exposed light from p99 telemetry, fixes it, and rolls back a rejected edit — with zero manual intervention.
- Security tests: tools reject paths outside the project and `/tmp/kagami-*`, shell-like inputs, oversize transactions.
- Rollback/replay gates (Planning Rule 6) pass with Luau-driven state; Luau scripts cannot reach filesystem/network/wall clock; budget overrun aborts only that script.

**Dependencies to approve**: Luau.

---

## Phase 7 — Lighting Quality, Culling & Residency

**Goal**: Production-grade lighting, visibility and memory behavior.

- ReSTIR DI; ReSTIR GI (or path-traced bounces) with world-space radiance cache; specular GI and RT reflections; specular occlusion only (no AO multiply); MIS throughout.
- Engine-owned spatiotemporal denoiser; engine-owned TAAU; dynamic resolution.
- Two-phase Hi-Z occlusion culling; runtime GPU cluster-LOD selection; raster/BLAS LOD ray-origin offset verification (Charter §9.3).
- TLAS residency tiers and BLAS LODs (Charter §9.2); async BLAS refit/TLAS build tuned with timestamps.
- Streaming v1: `io_uring` (via liburing under its MIT option, or raw syscalls) / `IoRing`, VisBuffer-driven texture residency feedback, budgets and eviction.
- HDR completion: scRGB, EDID peak-luminance negotiation, full ACES 2.0 HDR preset set, AgX looks.

**Exit criteria**
- Frame budget (fixed in the Phase 4 review) met at 1440p output on the development GPU; total GPU memory within the 8 GB baseline budget for the reference scenes.
- Full furnace tests (dielectric and conductor, with multiscatter compensation) and analytic lighting tests within tolerance; FLIP regression suite green.
- Camera-rotation test shows no shadow/reflection popping from TLAS residency changes (automated FLIP over a rotation path).
- scRGB output and EDID-driven peak negotiation verified on the development HDR display; KDE/GNOME Wayland HDR listed as unverified unless tested.

**Dependencies to approve**: liburing (MIT option) if used.

---

## Phase 8 — 2D, HD-2D, Text & UI

**Goal**: First-class 2D and HD-2D.

- `render_2d` Quad Batcher, bindless atlases, Stage 7/8 linear-light UI composition, pure-2D dead-pass culling.
- HarfBuzz shaping + SheenBidi + `hb-draw` outlines into msdfgen core (no FreeType); font fallback; on-demand MSDF atlas; IME (`text-input-v3`, IMM/TSF).
- HD-2D sprites in RT lighting: reactive/history-reset masks on flipbook changes, light-oriented shadow proxies, cooked tight hulls.
- Box2D v3 with `b2World_GetSnapshot` / `RestoreFromSnapshot` rollback; retained UI layer; Dear ImGui debug overlay.

**Exit criteria**
- Flipbook test: no temporal smearing through denoiser/TAAU (FLIP vs. reference).
- Grazing-light test: no 1-px line shadows.
- CJK + RTL text with IME composition renders correctly on the installed Wayland compositor; pure-2D mode presents at native refresh with 3D stages culled (graph dump).
- Rollback/replay gates pass with Box2D state, including post-restore stacking stability.

**Dependencies to approve**: HarfBuzz, SheenBidi, msdfgen, Box2D, Dear ImGui.

---

## Phase 9a — Animation & GPU Skinning

- Cooker: glTF skins and animation clips. ozz-animation pose evaluation; once-per-frame GPU skinning feeding VisBuffer, motion vectors and BLAS refit.

**Exit criteria**
- Skinned characters show no motion-vector ghosting under TAAU/denoiser (FLIP test).
- Rollback/replay gates pass with animation poses.

**Dependencies to approve**: ozz-animation.

## Phase 9b — Audio & RT Acoustics

- Cooker: audio assets and acoustic material properties. Audio thread (PipeWire/ALSA, WASAPI), Steam Audio HRTF/reverb (built without FFTW), RT acoustic parameter pass with async readback.

**Exit criteria**
- Audio thread shows zero allocations/locks (instrumented test) and no underruns over a 30-minute soak.
- Acoustic occlusion responds to a door open/close within 3 frames (automated parameter check).

**Dependencies to approve**: Steam Audio (inspect its bundled third-party notices at the pinned tag), audio decoders (e.g., dr_wav, libopus).

---

## Phase 10 — Vendor Adapters & Windows Parity

- Adapters inside `engine/rhi/src/` per Charter §12 per-OS availability: FSR, DLSS-SR/RR via NGX, `VK_NV_low_latency2`, `VK_AMD_anti_lag` on Linux and Windows; XeSS-SR and DLSS-FG (Streamline) on Windows only.
- Windows runtime parity (WASAPI, HDR, gamepads) on a Windows test machine.

**Exit criteria**
- Full test suite passes with every vendor adapter absent.
- Each adapter validated on its vendor's hardware or listed as unverified with the exact reason.
- Frame generation: automated FLIP on UI regions shows no UI warping.

**Dependencies to approve**: each vendor SDK separately, including redistribution terms.

---

## Phase 11 — Showcase Game

**Goal**: Build a complete, playable game with Kagami Engine that demonstrates all delivered engine features, is genuinely fun to play, and exports as standalone finished builds runnable on both Windows and Linux. The specific game design is intentionally left open.

**Exit criteria**
- Exercises and demonstrates all delivered core engine features end to end.
- Exports into standalone Windows and Linux release builds (containing only the release binary, cooked assets, and required runtime dependencies, runnable outside the source tree and dev toolchain) and runs end to end on both platforms.
- Passes the engine's standard verification gates (zero-warning build, sanitizers, and zero messages in both Vulkan validation passes).
- Confirmed genuinely fun and playable through human playtesting (manual review gate).

---

## Phase T2 — Tier 2 GPU Simulation (Optional)

AVBD (rigid/cloth/soft) and MLS-MPM behind benchmarks; collider mirror + sparse SDF collisions; async readback summaries only. Not on the critical path: it becomes a default feature only after benchmarks on all three baseline vendors (Charter §15).

**Exit criteria**: no synchronous readback (graph dump); Tier 1 state hashes unchanged with Tier 2 on/off.

**References** (reviewed 2026-12-07, not adopted):
- [NeDO — Neural Deformable Optimizer](https://github.com/zhojyu/nedo) (Apache-2.0; CUDA/Warp/PyTorch, so algorithms only, never code). Candidate inputs: its DAT (division-plane step truncation, adapted from NVIDIA Newton) as the penetration-free projection paired with AVBD cloth; its incremental-potential energy terms (stretch, bending, contact, friction, stitching) as a cross-check. The learned optimizer itself is a Research Track item only (Charter §23: mandatory non-neural fallback; training code unreleased).

## Research Tracks (Continuous)

Charter §23 items proceed only as isolated experiments with baseline fallbacks and never block a phase.

---

## Cross-Cutting Risks

| Risk | Impact | Mitigation |
| :--- | :--- | :--- |
| Only one GPU (RDNA 3, 20 GB) available | Baseline claims for RDNA 2 / Turing / Arc unverified; large VRAM hides 8 GB overruns | Memory gates measured against the 8 GB budget; acquire or rent RDNA 2, NVIDIA and Intel GPUs before Phase 7 budgets are frozen; label numbers "RDNA 3 only" until then |
| No Windows test machine | Win32/WASAPI/MSVC runtime paths unverified | MSVC build in hosted CI from Phase 0; Windows runtime verification no later than Phase 10 |
| HDR verified on one display/compositor (Hyprland + RADV) | Other compositors and Windows HDR may behave differently | Test other compositors when installed; Windows HDR in Phase 10 |
| RADV has no default transfer-only queue | Transfer-queue ownership paths less exercised | Logical-queue fallbacks; optional `RADV_PERFTEST=transfer_queue` runs; NVIDIA/Intel tests when hardware exists |
| Solo developer + agents | Scope creep | Strict phase gates, YAGNI, split phases, Phase 4 go/no-go review |
| GPU hangs on the only desktop GPU | Driver reset can kill the session | No live hang tests in automation (AGENTS.md §4.3) |
| Hosted CI runners have no RT-capable GPU | GPU tests cannot run there | Self-hosted runner (trusted branches only) from Phase 2 |
| Self-hosted runner on a desktop | Untrusted code execution; noisy timings | No fork PRs; concurrency 1; timing gates only on an idle GPU |
