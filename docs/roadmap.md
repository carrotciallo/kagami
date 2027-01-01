# Kagami Engine — Delivery Roadmap

Status: active · Last updated: 2026-12-26 · Revision 4 (Phase 4 Go approved; adds RT optics extensions & multimodal VLM self-verification gates)

This roadmap orders the work defined in [ARCHITECTURE_CHARTER.md](../ARCHITECTURE_CHARTER.md) into phases with measurable exit criteria. It is risk-driven: the earliest phases prove the assumptions the rest of the Charter depends on, and Phase 4 ([prototype.md](./prototype.md)) is an explicit go/no-go gate on the architecture itself.

## Planning Rules

1. **Exit criteria are gates.** A phase is done only when every exit criterion is met and verified per AGENTS.md §4 (real exit codes, zero validation messages in both validation passes, sanitizers clean). Unverifiable items are listed as such, never assumed.
2. **Automated & multimodal self-verification gates.** Every exit criterion is checked by an automated test/script with a pass/fail result. Visual phases (7a, 8, 9a, 10a) additionally run a **multimodal model (VLM) self-verification gate** over high-sample SDR + false-color/diagnostic captures (catching artifacts such as fireflies, banding, light leaks, refraction/TIR defects, or text/UI glitches that FLIP alone may miss). No manual human visual gate is required during intermediate phases; consolidated human visual, physical HDR, and playtest sign-off happens once in Phase 11.
3. **One vertical path before breadth.** No subsystem is built ahead of the phase that consumes it (AGENTS.md §3.4, YAGNI).
4. **Dependencies are approved per phase.** Each phase lists the third-party libraries it intends to introduce; each still requires explicit approval and license verification at integration time.
5. **Shortcuts are tracked debt.** Any deviation from the Charter allowed inside a phase is listed with the phase that removes it.
6. **Rollback & determinism are cumulative.** Every phase that adds simulation state (ECS, Jolt, Luau-visible state, Box2D, animation) re-runs the snapshot → mutate → rollback hash test and the 3-run replay test with that state included.
7. **Hardware truth.** Performance numbers name the GPU, driver and resolution. The development machine is an AMD RX 7900 XT (RDNA 3, hardware ray tracing, 20 GB, Mesa RADV) on Linux/Hyprland with a 4K mini-LED HDR display (10-bit output; Wayland color management active; RADV exposes `HDR10_ST2084` and `EXTENDED_SRGB_LINEAR` surface color spaces). Memory gates are measured against the Charter's 8 GB baseline, not the 20 GB available. RDNA 2, NVIDIA Turing+ and Intel Arc numbers are **unverified** until test hardware is obtained.
8. **README sync.** Closing any phase (or changing presets, pinned dependencies, or verified hardware scope) updates [README.md](../README.md) per AGENTS.md §3.5.

## Phase Overview

| Phase | Name | Depends on | Primary risk retired |
| :--- | :--- | :--- | :--- |
| 0 | Repository & Toolchain Foundation | — | Build hygiene, layering enforcement, Slang pinning, scalar-layout ABI |
| 1 | Core & Platform | 0 | Job system correctness, Wayland/Win32 platform layer |
| 2 | RHI Bring-Up | 1 | Vulkan 1.4 + RT + mesh shading, queue fallbacks, 2 frames in flight, headless validation |
| 3 | Render Graph | 2 | Automatic barrier derivation passing both validation passes; async compute |
| 4 | **Prototype "Mirror-0"** (gate) | 3 | VisBuffer + inline-RayQuery lighting viability; HDR10 output; MCP transactional loop end to end |
| 5a | Schema, ECS & Cooker | 4 | Single schema source, archetype ECS, offline cooker & asset manifest |
| 5b | Tier 1 Physics & Deterministic Replay | 5a | Jolt determinism, structural rollback, `CharacterVirtual`, replay |
| 6 | MCP Control Plane v1 & Scripting | 5a, 5b | Full agent workflow on the real data model; stateless Luau; action input & gamepads |
| 7a | Lighting Quality, Denoising, TAAU & Full HDR | 4, 5a | ReSTIR, specular GI/reflections, sky, translucent/particles, denoiser, TAAU, linear post-processing, full HDR |
| 7b | Culling, Cluster LOD, TLAS Residency & Streaming | 5a, 7a | Two-phase Hi-Z, cluster LOD, TLAS residency tiers, async streaming & 8 GB budget eviction |
| 8 | Text & UI | 5a, 7a | CJK/RTL text & IME, linear UI composition, retained UI |
| 8b | Tier 1 Physics Completion | 5a, 5b, 7b | Cooked mesh/convex colliders, layers, materials, deterministic trigger/contact events, joints, CCD |
| 9a | Animation & GPU Skinning | 5a, 5b, 7a, 7b, 8b | Once-per-frame GPU skinning, motion vectors & BLAS refit without ghosting |
| 9b | Audio & RT Acoustics | 5a, 5b, 7b, 8b | Real-time audio thread, Steam Audio DSP, acoustic rays |
| 9c | Gameplay Foundations | 5a, 6, 8b, 9a, 9b | Navigation, animation state machines, cameras, gameplay framework, gameplay audio |
| 10a | Vendor Adapters & Windows Parity | 6, 7a, 7b, 8, 9a, 9b | Optional FSR/DLSS/XeSS-SR, FG, low-latency; physical Windows RT-GPU parity |
| 10b | Shipping Export, Save/Settings & Compliance | 5a, 6, 7b, 8, 9a, 9b, 9c, 10a | Standalone Windows & Linux packaging, Release stripping, notices/credits, save/settings & pipeline warmup |
| 10c | Lighting & Denoising in Motion | 7a, 9a, 9c | Clean direct and sky light, shadows that follow moving characters, cost of direct lighting and denoising |
| 11 | Showcase Game | 0–10c | End-to-end proof of all mandatory engine features in a genuinely fun, exportable Windows & Linux game |
| 12 | Editor | 5a, 6, 7a, 8, 9a, 9b, 9c, 10b, 10c | Making a game without hand-written JSON: undo, stable scene files, prefabs, play mode, agents and people in one project |
| T2 | Tier 2 GPU Simulation (optional) | 5b, 7b | AVBD / MLS-MPM, benchmark-gated |
| R | Research Tracks (continuous) | — | Charter §23 items, never blocking |

Pure 2D, HD-2D and Box2D are deferred to engine v2 (see *Engine v2 — Pure 2D, HD-2D & Box2D* below) and are not part of Phases 0–11.

Phases follow the `Depends on` column above; independent phases may overlap only where every listed input is complete. One exception: the stages of 10b start before 10a (see there). Phase 11 closes after all earlier numbered phases (`0–10c`, including 9c) are complete; its G0 prototype may start once Phase 8b lands (RFC 0004 §9). Phase 12 may overlap Phase 11 and is no condition of it.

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

**Exit**: all acceptance criteria in prototype.md, followed by a written go/no-go review (`docs/rfc/0001-mirror-0-review.md`) that confirms or amends the Charter and fixes the Phase 7b frame budget.

**Outcome (2026-12-08 — Approved / Go)**: Mirror-0 implemented, externally audited (all 13 confirmed findings and 2 speculative items fixed), and verified across `dev` (41/41), `gcc-dev` (41/41), `asan` (40/40, zero leaks after fixing `FLIP::image` double-init), and `tsan` (40/40) with zero warnings and zero Vulkan validation messages (Sync + GPU-AV). A1–A8 and A11 pass automatically; A9 manual stdio session is recorded; A10 automated PQ decode passes while physical HDR10 display presentation is deferred to Phase 11 consolidated sign-off. Review recorded in [docs/rfc/0001-mirror-0-review.md](./rfc/0001-mirror-0-review.md) and **approved (Go)**: Charter amendments (§1 `geometryShader` capability-only, §21 underscore MCP tool names) applied, Phase 7b frame budget ratified (1440p output, 1080p internal TAAU 0.75×, High tier, ≤ 16.6 ms at 60 Hz on RX 7900 XT), and Phase 5a follow-ups queued (1k/10k TLAS instance benchmark, schema generator struct tail padding).

---

## Phase 5a — Schema, ECS & Cooker

**Goal**: Replace the prototype's data shortcuts with the Charter's data model.

- Schema language + generator in `tools/` emitting C++ structs, reflection, binary serializer, JSON Schema, and `shader_lib` mirrors (Charter §19.2).
- Archetype ECS with declared read/write system scheduling on the job system.
- JSON source scenes with schema version + migration; cooked binary runtime format with a GUID-indexed asset manifest structured so Phase 10b can export self-contained shipping bundles without redesigning runtime asset lookup.
- Offline cooker: glTF ingest, meshlets + cluster LOD (meshoptimizer), BLAS LODs, BC7/BC6H KTX2, GUID + content-hash cache, incremental re-cook, file watching, hot reload at frame boundaries.

**Exit criteria**
- Generated `shader_lib` mirrors pass the Phase 0 reflection ABI test; no hand-written duplicates of generated component or `shader_lib` types remain.
- Cooker re-cooks only changed assets (cache-hit counters); prototype glTF runtime loading removed.
- Schema migration test (v1 → v2 scene load) and frame-boundary asset hot-reload test pass with zero validation messages.
- Snapshot → mutate → rollback restores a byte-identical ECS state hash; 3-run replay identical.

**Dependencies**: xxHash v0.8.4 (BSD-2-Clause) and AMD Compressonator CMP_Core V4.6.0 (MIT), approved for Phase 5a and fetched as SHA-256-pinned files; CMP_Core is linked only to the offline cooker. `yyjson` 0.13.0 was integrated in Phase 4.

**Outcome (2026-12-08 — implementation, audit remediation and hosted CI complete)**: Schema-driven archetype ECS and generated shader ABI remain in place; `tools/cooker` ingests glTF/procmesh/image/scene sources, emits content-addressed KMesh/KTX2/KModel/KScene assets and a GUID manifest, and incrementally re-cooks watched changes. Mirror-0 consumes cooked assets through `AssetLibrary`, which reloads changed resident models at frame boundaries. Scene hot reload is not implemented and remains deferred; frame-boundary asset reload does not replace MCP-owned ECS state. Replaced GPU resources are retained until shutdown because renderer removal/eviction is not implemented; this is tracked as a Phase 7 streaming/resource-lifetime follow-up. Runtime glTF loading and the hard-coded Mirror-0 scene were removed; `assets/mirror0` and `kagami_mirror0_assets` provide the sample. Read-only external audit findings were addressed: cooked-record bounds and source paths are validated; frame history, retry-safe manifest publication, mesh deduplication, watcher portability, filesystem error propagation, HDR mip sanitization, scene enum/string handling, and CMP_Core ISA selection were hardened. Watch-mode garbage collection is deferred to avoid racing readers of the previous manifest; offline cooking reclaims orphaned outputs. Renderer resource eviction remains deferred as noted above. Verification after these fixes: `cmake --build --preset dev` and `ctest --preset dev --output-on-failure` passed (47/47; includes Sync/GPUAV, Wayland, Mirror-0 and render_demo); `cmake --build --preset mingw-cross` and `ctest --preset mingw-cross` passed (24/24 under Wine). Hosted run 47992377753 passed Linux release/dev/GCC/ASan/TSan jobs and formatting, and MSVC compiled and passed all unit tests except `schema.drift`: Windows CRLF checkout made bytewise comparison report every generated file stale. `tools/schemac` now reads generated outputs in text mode to normalize platform line endings; hosted run 47994137420 passed all seven jobs (clang-format, Linux dev/release/GCC/ASan/TSan, and MSVC dev). CMP_Core initially used `-fno-sanitize=all` due upstream BC6H NaN-to-int undefined behavior; this was narrowed to `-fno-sanitize=float-cast-overflow` on only the BC6H encoder TU, preserving ASan/TSan and other UBSan checks. This remaining sanitizer-policy exception still requires user confirmation.

---

## Phase 5b — Tier 1 Physics & Deterministic Replay

**Goal**: Gameplay-truth physics under the determinism contract.

- Jolt (double precision, cross-platform-deterministic build) on the core job system, including `CharacterVirtual` controllers (Charter §15).
- **ECS-driven structural rollback**: because Jolt's `PhysicsSystem::SaveState` / `RestoreState` captures only step-modified dynamic state (not body/constraint additions, removals, or property changes such as `SetFriction`), rollback reconciles body/constraint topology and config from the ECS snapshot using deterministic `BodyInterface::CreateBodyWithID`, then restores Jolt dynamic state and `CharacterVirtual` state separately.
- Replay capture: input + tick-stamped command log + snapshot.
- Large-world test scene (≥ 100 km extents) exercising origin rebasing.

**Exit criteria**
- 10-minute recorded session replays with identical per-tick state hashes across 3 runs (same binary, same machine, per Charter §4).
- Snapshot → mutate → rollback restores a byte-identical hash including Jolt dynamic state, `CharacterVirtual` state, and **structural mutations** (adding/removing bodies and modifying shape/friction parameters before rollback).
- Physics at 100 km from origin behaves within tolerance of the same scene at the origin.

**Dependencies**: Jolt Physics v5.7.0 (MIT), approved 2026-12-08 and fetched as a SHA-256-pinned archive with `DOUBLE_PRECISION` and `CROSS_PLATFORM_DETERMINISTIC`.

**Outcome (2026-12-09 — complete)**: `engine/physics` wraps Jolt behind POD descriptors and caller-chosen ids, with Jolt jobs running on the core job system. `RigidBody`, `Character` and `CharacterInput` are schema components; the runtime steps physics after the schedule each tick, and rollback rebuilds topology from the registry snapshot under the same ids before restoring Jolt and `CharacterVirtual` state. Replay sessions (`.krpl`) hold the start snapshot, the committed journal and per-tick hashes. The design is in [data_model.md §6](./data_model.md#6-physics-and-replay). Large worlds use double-precision positions end to end instead of physics origin rebasing; the 100 km test compares the same scene at the origin and at (100 km, 0, −100 km) within 1 mm. Exit criteria: the 36000-tick scripted session (debris, kinematic sweeper, four characters, committed and rolled-back structural edits) replays with identical per-tick hashes in three processes on four workers; structural rollback (bodies added and removed, shape and friction changed) is byte-identical; the 100 km test passes. Jolt is compiled with optimization in Debug presets, which cut the probe from ~34 s to ~6 s per run. Verification: `dev`, `gcc-dev`, `release` (50/50), `asan`, `tsan` (49/49; replay gate 23 s + 88 s under ASan), and `mingw-cross` (27/27 under Wine; MinGW needs `-Wa,-muse-unaligned-vector-move` for Jolt's AVX2 code). MCP tools for physics are deferred to Phase 6. The external audit (agy, Gemini 4 Neon) found contact-cache, wake and character-teleport bugs, all fixed with regression tests (3fbf392, 6500739). The Jolt state stream inside snapshots and `.krpl` files is documented as trusted same-binary data, because Jolt's parser cannot be hardened. Hosted CI run 48144353532 (9705c80) passed all seven jobs.

---

## Phase 6 — MCP Control Plane v1 & Scripting

**Goal**: The agent-native workflow on the real data model.

- MCP tools generated from the Phase 5a schema (removing Mirror-0's hand-written MCP tool schemas); capability scoping, journaling with tick indices, per-transaction budgets, stdio/loopback-only transport (Charter §21.3).
- Semantic layout primitives validated by Tier 1 physics queries (Phase 5b).
- Perception: false-color luminance AOV, nit percentiles, VisBuffer pick (absolute `double` positions), geometric queries, `accumulate_frames` captures.
- Luau host: stateless per-tick handlers, state only in ECS components, PRNG wired to `core`, no wall clock/filesystem/network, instruction budget, errors contained in the host adapter.
- Action-mapped input (Charter §18), deadzones/response curves, automatic keyboard/mouse ↔ gamepad glyph switching, and gamepad backends in `platform` (Linux `evdev` + `hidraw` for DualSense + `libudev` hot-plugging + `SDL_GameControllerDB` mapping table; Windows GameInput with XInput fallback), recorded into the replay input stream.

**Exit criteria**
- **Automated gate**: a scripted deterministic MCP session builds a multi-object scene via physics-validated semantic layout primitives, detects an over-exposed light from p99 telemetry, fixes it, and rolls back a rejected edit — zero manual intervention. A recorded LLM-driven session is captured as supporting evidence (same rule as Mirror-0 A9, not a CI gate).
- Security tests: tools reject paths outside the project and `/tmp/kagami-*`, shell-like inputs, oversize transactions.
- Action-input & gamepad tests: deadzone/curve mapping, glyph switching, hot-plug event handling, and gamepad replay-stream determinism (identical state hashes across 3 replays).
- Rollback/replay gates (Planning Rule 6) pass with Luau-driven state; Luau scripts cannot reach filesystem/network/wall clock; budget overrun aborts only that script.

**Dependencies**: Luau 0.748 (MIT) and `SDL_GameControllerDB` commit `f95fbc0` (Zlib), approved 2026-12-09 and fetched as SHA-256-checked archives.

**Outcome (2026-12-09 — complete)**: MCP tools are generated from the schema, and each session's `Policy` scopes capabilities, transaction size and time, and message size; transport is stdio only ([mcp.md](./mcp.md)). Semantic layout primitives are validated by Jolt ray and overlap queries. Perception returns false-color luminance, nit percentiles and absolute-position picks from captures. The Luau host runs stateless per-tick handlers with no filesystem, network or wall clock, an instruction budget, and errors contained per script ([data_model.md §7](./data_model.md#7-scripting-luau)). Action maps, deadzones, response curves, glyph switching and gamepad backends (Linux evdev + hidraw + udev hot-plug with `SDL_GameControllerDB`; Windows XInput) feed the replay input stream, replay format v4 ([input.md](./input.md)). Windows GameInput is tracked debt: its header ships only with the GDK and its redistribution terms are unreviewed. CPU verification: `dev`, `gcc-dev`, `release`, `asan`, `tsan` 32/32, GCC 14 `gcc-dev` and `release` 32/32 with zero warnings, `mingw-cross` 31/31. GPU suites (including the automated gate) passed 22/22 before the final fixes, and the serial re-run after them at 7506ab2 passed `dev` 21/21 and `asan` 20/20 with no ring timeouts. Hosted CI run 48218264370 (eff9330) passed all seven jobs, including `msvc-dev` (46/46, 13 GPU-labelled tests skipped without a device). A GPU hang on 2026-12-09 during a test run was traced to contention with an external HIP compute workload under the kernel's 2 s lockup timeout, after which MES firmware stopped answering; no engine fault was found, and a serial GPU re-run before the audit fixes passed 21/21 (`dev`) and 20/20 (`asan`) with no ring timeouts. GPU suites must not run beside other GPU compute work on this machine.

The external audit (agy, Gemini 4 Neon) reported 17 findings, 14 confirmed by repro. Fixed with regression tests: `scene_save` could write outside the sandbox through a `/tmp/kagami-*` symbolic link (and hang on a FIFO); a Luau allocation failure outside `lua_pcall` aborted the process and one script's garbage could exhaust the next one's memory; `txn_begin` inside an open transaction reset its budgets; degenerate `query_overlap` input reached a Jolt assertion; host calls and plain string search escaped the instruction budget; `tostring` exposed heap addresses to scripts (replay nondeterminism); the stdio reader buffered without bound; `layout_row` was not atomic inside a caller transaction and bounded rotated spheres too loosely; non-finite pixels hid from the luminance percentiles; out-of-range action-map enums threw; the unfiltered `SDL_GameControllerDB` failed to parse; split axis halves overwrote each other; evdev button indices above 255 aliased. The Linux hot-plug startup race (speculative) is not addressed.

A recorded LLM-driven session (Claude over stdio, `kagami_mirror0 --offscreen --mcp --validation sync`) built a row of plinths with physics-validated layout, loaded a Luau script, raised a ceiling panel to 60000 nits (p99_relative 18.6 from the default view, not flagged; 390.6 framed closely, flagged), fixed it at 4000 nits (26.0), and rolled back a rejected edit, with zero validation messages. It found three more problems: `layout_row` rested members on siblings still at their spawn point (fixed with the atomicity fix), the offscreen MCP host never advanced the simulation (new `sim_step` tool), and a `RigidBody` is centered on the entity origin while meshes such as the plinth have their origin at the base (documented; a body offset is follow-up work). The A9 small-emitter gap in p99 telemetry remains open.

---

## Phase 7a — Lighting Quality, Denoising, TAAU & Full HDR

**Goal**: Production-grade RT lighting, translucent/sky rendering, temporal upscaling, and full HDR output.

**Design**: [rendering.md](./rendering.md) (LLD, owner sign-off 2026-12-09) fixes the quantitative thresholds referenced below. **Dependency approved**: a SHA-256-pinned wayland-protocols release (MIT), fetched only when the system copy predates `color-management-v1` (1.41).

- ReSTIR DI (punctual, directional, emissive meshes, sky/environment, **IES photometric profiles** & gobos); path-traced GI bounces (ReSTIR GI until 2026-12-22) with world-space radiance cache; specular GI and RT reflections; specular occlusion only (no AO multiply); MIS throughout.
- **Physical sky & participating media**: Rayleigh + Mie physical atmosphere and aerial perspective; quality-gated **Froxel volumetric fog / god rays** with ray-traced visibility.
- **Extended surface & refractive optics**: glTF `KHR_materials_clearcoat`, `KHR_materials_sheen`, `KHR_materials_anisotropy`, `KHR_materials_iridescence`, thin-walled translucency (foliage/fabric backlighting); quality-gated **Subsurface Scattering (SSS)** and **ray-visible decals**; **RT refraction, Total Internal Reflection (TIR) & Beer-Lambert volume absorption** (`KHR_materials_transmission`, `KHR_materials_ior`, `KHR_materials_volume`, optional `KHR_materials_dispersion`) via bounded multi-bounce inline `RayQuery`.
- 3D alpha-cutout geometry (`Any-Hit` / VisBuffer); dedicated forward translucent, refractive & 3D particle pass in linear `Rec.2020` composited **after** opaque denoising/remodulation and **before** TAAU/super-resolution (Charter §13 Invariant 6, writing upscaler-only `ReactiveMask` coverage without resetting opaque denoiser history); optional non-lighting linear post-processing at the start of Stage 6 (auto-exposure, bloom, physical lens glare/flare, vignette, depth of field / tilt-shift, motion blur per Charter §10.1).
- Engine-owned pure-Slang split-signal spatiotemporal denoiser (Charter §10.4): demodulated opaque Diffuse (`max((1 − metallic) · baseColor, ε)`) and Specular (`max(preintegrated_BRDF_DFG, ε)`) signals with hit distances, diffuse/specular albedo guide buffers, and firefly suppression; emissive, sky/miss, and `roughness ≈ 0` mirror bypass; temporal accumulation with plane-distance/normal/instance disocclusion for diffuse, roughness-blended surface vs. virtual motion vectors (with hit-distance/normal consistency fallback) for specular, fast-history + variance-clamping antilag, and `HistoryResetMask` resets; separate direct-light signal; energy-conserving hit-distance and roughness-guided multi-scale À-Trous spatial filtering; remodulation with the same clamped factors; unbiased `1/N` convergence bypass preserved for furnace/analytic tests and MCP captures.
- Engine-owned TAAU; dynamic resolution.
- HDR completion: scRGB, platform display peak-luminance query (`wp-color-management-v1` preferred image description on Linux/Wayland, `IDXGIOutput6::GetDesc1` on Windows via `platform`; `VK_EXT_hdr_metadata` outbound only per Charter §11.3), full ACES 2.0 HDR preset set, AgX and AgX-HDR looks.

**Progress (as of 2026-12-13; superseded by the outcome below)**: milestones follow the design document of that time.
- **Done and merged**: M0 (`reference_pt`, BSDF compensation LUTs, in-house LDR-FLIP), M1 (lights, IES, gobos, physical sky and aerial perspective), M2 (ReSTIR DI), M3 (radiance cache, ReSTIR GI, specular trace), M4 (split-signal denoiser), M4b (lighting performance audit and fixes), and M5 (TAAU and dynamic resolution, with the A4 frame back under 8 ms).
- **M6, done**: extended BRDFs (clearcoat, sheen, anisotropy, iridescence, thin-walled transmission), double-sided and alpha-cutout geometry, the forward translucent pass with RT refraction, TIR and volume absorption, and particles. Rough glass got interface NEE with MIS, exact delta dielectrics, Russian roulette with a terminal ray, a compute resolve, and its own temporal/spatial denoiser with refraction-anchor reprojection (#50, #60). Ray-visible decals (schema v9, §14) and ray-traced subsurface scattering (§14, set per material by the model meta's `"subsurface"` override, cooked schema v5) are done. Ultra-tier rough transmission (4 paths) and dispersion (one path per channel) are built behind `FrameDesc::ultraTransmission` (§9.2). **Open**: in the glass view, opaque surfaces still read 4–9 % under Converge, and the glass shadows miss part of their transmitted indirect light (#58).
- **M7, done**: the `Fog` resource (density, height falloff, albedo, `g`; schema v7) and the reference path tracer's analytic exponential-height fog are done, gated on Beer–Lambert transmittance and single scattering (taken over from #46). The froxel path (in-scattering with multiple scattering by feedback, temporal blend, front-to-back integration, fog-lit GI and specular segments) passes the fog FLIP gate at 0.057 for 0.82 ms. The Medium-tier grid (80×45×64, `RendererDesc::fogGrid`, `--fog-grid`) landed in #82 at FLIP 0.059 against the 0.06 limit, cutting froxel injection by about 73% on the B390. Froxels behind the farthest surface of their column update at a quarter rate instead of being skipped, because GI and specular lookups still read them (`fog_inject` 0.82 → 0.69 ms on the Mirror-0 perf view). The gallery fog room (#168 view 10) was brought to Temporal256 RMSE 4.71 against Converge by #202, #208, #209, #214 and #215 (froxel rest lobes, column filter, history leak, shaft edge, warm-up); #217 added the Ultra grid (320×180×64). The room's remaining bright bias was removed on 2026-12-22 (docs/rendering.md §4.5), and the fog gate tightened to 0.03 (measured 0.023–0.024).
- **M8, done**: AgX and peak-aware HDR color math (`core`, #31) and the Wayland `wp-color-management-v1` peak-luminance query (`platform`, #30) have landed. Energy-conserving bloom (#88), lens-flare ghosts (#89), the `Camera` lens and shutter fields (schema v8, #90), thin-lens DoF with tilt-shift (#91), camera motion blur, scRGB output with the DRT presets, AgX in the output pass and vignette (#126), histogram auto-exposure (#132) and aperture glare (#134) are done. ANV (B390) verification of M5–M7 passed in #79 (closed); the M8 additions were not rerun on ANV.
- **M9, done**: gallery capture mode (#114) and scenes for views 1–11, 13–15 and the DoF, tilt-shift, bloom and flare parts of 16 (#118, #123, particles with `--animate`). Motion blur is captured with a camera pan (`--pan`, `gallery_post_motion`). Glare and vignette are captured on the bloom scene. View 12 is the default Mirror-0 scene; view 14 (SSS and decals) is `gallery_sss_decals`. The VLM gate passed on 2026-12-16 (see the outcome below).
- **Hardware**: M0–M4 pass the split validation suites on Intel Arc B390 (#29). The suspected ANV lighting-time tail after M5 came down to a static-light history bug, fixed in #61; #39 closed with no ANV-specific tail left reproducible.

**Exit criteria**
- Full furnace tests (dielectric, conductor, and transmissive/refractive with multiscatter compensation & TIR energy conservation) and analytic lighting tests within tolerance; FLIP regression suite green (covering opaque, sky/atmosphere, IES, alpha-cutout, glass/prism refraction+TIR+volume absorption, extended BRDFs, volumetric fog, and translucent/particle reference views, verifying translucents do not trigger opaque denoiser noise).
- Denoiser gates (vs. unbiased `1/N` reference; quantitative FLIP and frame-count thresholds fixed in the Phase 7a LLD): (a) demodulation fidelity on high-frequency albedo/normal textures and metallic surfaces (zero NaN/Inf, no texture blurring); (b) dynamic-light antilag convergence within bounded frames after a light toggle/move; (c) specular reflection stability on smooth (`roughness ≈ 0`), rough, curved (sphere), and moving-reflected-object scenes under camera motion.
- TAAU & dynamic resolution: automated FLIP comparison across multiple internal render scales against native reference within threshold.
- scRGB output and Wayland `wp-color-management-v1` peak-luminance query verified via automated test/protocol checks (physical HDR visual sign-off consolidated in Phase 11); KDE/GNOME Wayland HDR and Windows `IDXGIOutput6` listed as unverified until tested there.
- **VLM self-verification gate**: multimodal model inspects high-sample SDR + false-color captures of the Phase 7a optical test gallery (reflections, glass/TIR, extended materials, atmosphere/fog, HDR tone mapping) and confirms zero visible lighting/denoising/refraction defects.

**Outcome (2026-12-16 — complete)**: M0–M9 are merged. Every exit criterion maps to an automated gate: the furnace and analytic tests, the FLIP suite, D-a/D-b/D-c, R-DI and R-GI, the TAAU static and dolly gates, the M7 fog gate, the scRGB and peak-luminance protocol tests, and the frame budget: `apps.mirror0.perf` (A4, 8 ms on the RX 7900 XT) and `runtime.gpu.perf` (the §7.3 dynamic-resolution controller). Per-stage §12 budgets are reported, not asserted; the planned `renderer.gpu.budget` test was replaced by these two. The VLM gate ran twice. The first run (2026-12-15, 0c298d4) filed #168: anisotropy grain, night mirrors, glass behind glass, fog walls. Those were fixed by #171, #172, #174, #191 and the fog series #202, #208, #209, #214, #215 and #217; #168 is closed with its residuals moved to #219. The rerun (2026-12-16, 638b45a) covered 19 views × {ACES, AgX} at High, plus the prism and fog views at Ultra: 42 captures, all exit 0, 0 non-finite pixels, each reviewed side by side against its Converge reference. The rerun found grainy mirror reflections in `gallery_sunset`, which predate the first run. The cause was the single NEE sample at mirror hits; #218 fixed it with 8 samples. Accepted as known limitations (owner decision 2026-12-16; [rendering.md §15](./rendering.md#15-optical-gallery-and-vlm-gate)):
- #184, bright dots at Mirror-0 creases; the diffuse pre-blur before temporal accumulation landed in #220, but the dots remain;
- #219, low-frequency mottling on the anisotropic spheres and a darker cache term at mirror hits;
- #58, the 4–9 % opaque offset in the glass view;
- view 14 (`gallery_sss_decals`), denoiser blotches on the candle and the marble sphere;
- #163 and #154, NVIDIA-only and moved to Phase 10a.

**Unverified**: the HDR presets in the VLM gate (offscreen capture is SDR only; physical HDR sign-off is in Phase 11), KDE/GNOME Wayland HDR, Windows `IDXGIOutput6`, and the ANV verification of M8 (#79 covered M5–M7). RFC 0003 toon shading and RFC 0005's learned denoiser moved out of 7a.

---

## Phase 7b — Culling, Cluster LOD, TLAS Residency & Streaming

**Goal**: Scale geometry, acceleration structures, and GPU memory cleanly to the 8 GB baseline.

**Design**: [geometry.md](./geometry.md) (owner sign-off 2026-12-16; milestones B0–B6).

- Two-phase Hi-Z occlusion culling; runtime GPU cluster-LOD selection; raster/BLAS LOD ray-origin offset verification (Charter §9.3).
- TLAS residency tiers and BLAS LODs (Charter §9.2); async BLAS refit/TLAS build tuned with timestamps.
- Streaming v1: `io_uring` (via `liburing` under its MIT option, or raw syscalls) / overlapped I/O on Windows, VisBuffer-driven texture residency feedback, VMA per-category budgets and eviction.

**Exit criteria**
- Frame budget (fixed in the Phase 4 review, with named internal resolution, quality tier, and reference scenes) met at 1440p output, by dynamic resolution on every GPU (B6 restated the budget, which named the development GPU); total GPU memory enforced within the **8 GB baseline budget** using VMA budget caps (not merely measured on 20 GB).
- Hi-Z occlusion culling correctness: FLIP match between culled and unculled renders with non-zero culled cluster count, and no self-intersection artifacts under mismatched raster/BLAS LODs.
- Camera-rotation test shows no shadow/reflection popping from TLAS residency changes (automated FLIP over a rotation path).
- Streaming eviction under an artificially lowered VMA budget: completes without OOM and residency falls back within budget.

**Dependencies**: approved 2026-12-15 — `liburing` (MIT option; only the library sources are built).

**Progress (2026-12-22)**: B0–B6 are done (instance culling, two-phase Hi-Z, cluster LOD, BLAS compaction and LODs, TLAS residency, streaming, budget closure). In B5, texture mips and geometry pages stream through `AsyncReader` (#213) within their budgets, and G-evict and G-io pass on an NVIDIA L4 (G-io only with the `pread` backend). B6 closed the two blockers of the budget gate: BLAS LODs are now evicted to fit the 8 GB tier's AccelerationStructures cap (1280 MiB, taken from Geometry), and the two-level emitter table (#251) is the only one. G-budget passes on the RX 7900 XT with a frame p95 of 16.2 ms at a mean internal scale of 0.658, and memory peaks of 5.44 GiB, and on an NVIDIA L4 with 15.7 ms at 0.517. The gate holds the frame time on every GPU through dynamic resolution, instead of naming one GPU ([geometry.md §9](./geometry.md#9-gates)).

---

## Phase 8 — Text & UI

**Goal**: The text and UI every 3D game needs. Pure 2D, HD-2D and Box2D are deferred to engine v2
(below).

**Design**: [ui.md](./ui.md) (owner sign-off 2026-12-16; milestones U0–U5).

- `render_2d` Quad Batcher and bindless atlases for UI, Stage 7/8 linear-light UI composition (`PaperWhiteNits` scaling, premultiplied alpha before single output encode).
- HarfBuzz shaping + SheenBidi + `hb-draw` outlines into msdfgen core (no FreeType); **bundled asset font fallback chains** (avoiding system `fontconfig` for cross-platform shipping consistency and sanitizer hygiene); on-demand MSDF atlas; IME (`text-input-v3`, IMM/TSF).
- Retained UI layer; Dear ImGui debug overlay (dev builds only, stripped from Release builds per Charter §14.4).

**Exit criteria**
- Stage 7/8 linear-light UI composition test: premultiplied alpha + `PaperWhiteNits` scaling verified in SDR and HDR10 captures; retained UI layout/input tests pass; symbol/build check confirms Dear ImGui is absent from Release binaries.
- CJK + RTL shaping and on-demand MSDF atlas render correctly (FLIP); `text-input-v3` preedit/commit verified automatically (headless `sway` + scripted `input-method-v2` when available, or protocol-level mock test + opt-in live Hyprland verification; Windows IMM/TSF verified in Phase 10a).
- **VLM self-verification gate**: multimodal model inspects linear-light UI composition and CJK/RTL MSDF text captures for visual artifacts.

**Dependencies**: approved 2026-12-15 — HarfBuzz `15.2.0` (Old MIT), SheenBidi `v3.0.0` (Apache-2.0), msdfgen `v1.13.1` core (MIT), Dear ImGui `1.93.1` (MIT), and SIL OFL-1.1 for bundled fonts (AGENTS.md §3.4); libunibreak (zlib) approved 2026-12-16 for
UAX #14 line breaking.

**Progress (2026-12-22)**: U0 to U5 are done.
- **Composition (U0)**: the `render_2d` quad batcher draws solid, image and rounded quads into `UIColorAndAlpha`; `encodeMain` composites it in linear light (G-compose passes in SDR, HDR10 and scRGB); menu-only frames skip the 3D passes.
- **Text (U1)**: `shapeLine` splits UTF-8 into SheenBidi bidi runs, script runs and font-fallback runs and shapes them with HarfBuzz. Paragraph layout adds libunibreak line breaking (#222). `GlyphAtlas` renders glyphs on demand from `hb-draw` outlines with msdfgen on the job system into up to 8 shelf-packed RGBA8 pages with least-recently-used eviction; the quad batcher uploads them and draws text, outlines, shadows and underlines. G-text passes: ink FLIP ≤ 0.06 and stem weight within 5 % of supersampled outlines, for Latin, CJK, Arabic, Hebrew and mixed text from 12 px. Bundled fonts: Noto Sans, Noto Sans Arabic, Noto Sans Hebrew, and Noto Sans SC subset to GB2312 level 1 (`assets/fonts`).
- **IME (U2)**: preedit and commit on Wayland (`text-input-v3`) and Win32 (IMM32) (#221), text fields (#240).
- **Retained UI (U3)**: UI tree, layout, input routing (#240) and drawing in `render_2d`, with preedit, caret and masked passwords in text fields; UI documents, bindings, string tables and UI-driven replay in `runtime` (#244); MCP `ui_describe` and `ui_activate` in `agent_mcp`.
- **Debug overlay (U4)**: Dear ImGui `1.93.1` behind `render_2d::DebugOverlay`, built only outside release builds; Mirror-0 shows frame, pass, memory and streaming statistics on F3. G-strip scans every release program and library for ImGui. Phase 12 replaced it with a panel of the retained UI.
- **Close-out (U5)**: the budget gate, the VLM gate and the external audit.

**Outcome (2026-12-22 — complete)**: every gate of [ui.md §8](./ui.md#8-gates) passes.
- G-budget measures 0.099 ms for stages 7 and 8 at 1440p on the RX 7900 XT, against a limit of 0.15 ms.
- The VLM gate reviewed a settings screen and text specimens in English, Chinese, Arabic and Hebrew, in SDR and as false color of the HDR10 output. The first captures showed that boxes ignored the size of their content; after the fix no visible artifacts remain.
- The external audit found four serious defects, all fixed with regression tests: an endless commit loop with some Wayland input methods, typed keys that also reached gameplay, list rows that kept an old content scale, and password fields that used the Windows input method. Its smaller findings are fixed as well.

**Deferred to Phase 9c**, where the first application UI needs them: fonts as cooked assets with per-locale fallback chains as data, and ellipsis truncation. Both landed there with stage G5.

**Unverified**: live input methods on Hyprland (the mock compositor drives the real window and text field), native Windows IME (IMM32 runs under Wine with injected messages; TSF followed in Phase 10a), and the UI on a physical HDR display (Phase 11).

---

## Phase 8b — Tier 1 Physics Completion

**Goal**: Complete the Tier 1 gameplay physics a 3D game needs, on the pinned Jolt. The scope comes from the 2026-12-15 read-only physics audit (Gemini 4 Carbon), which recommended staying on Jolt v5.7.0 on the CPU and placing this phase after 7b, so cooked collision assets build on 7b's streaming, and before 9a/9b, which need contact events, materials and jointed doors. The audit's correctness fixes (BodyID sequence and character support refresh, waking at the destination, physics ids decoupled from entity indices, MSVC/Ninja SIMD and sanitizer flags for Jolt) land ahead of this phase as a focused fix PR.

**Design**: [physics.md](./physics.md) (milestones P0–P6).

**Progress (2026-12-23)**: P0 to P6 are done. P0: 15 collision groups with masks for bodies and characters, and per-body role, linear sweep, damping, gravity factor, locked axes and shape offset. P1: mesh, hull and compound colliders cooked from glTF models and procmeshes, physics material assets with per-triangle slots, collider scale, and `CollisionLibrary`; the gates P-cook, P-edge and P-ccd pass. P2: sorted enter, stay and exit events with impact impulses for sensors and bodies that ask for them, as part of the simulation state (gate P-events). P3: characters have a body that sensors, dynamic bodies, queries and other characters meet, report their ground and wall contacts, crouch and stand up where there is room, and turn to a facing (gate P-character). P4: fixed, hinge, slider and distance joints as entities of their own, with limits and motors, solved in entity order (gate P-joint). P5: ray, sweep and overlap queries with filters whose results do not depend on the broad-phase tree (gate P-query), and queries, contacts, character state, impulses and joint motors for Luau scripts and MCP tools. P6: the extended replay probe, the step benchmark and the external audit.

- Offline collision cooker: triangle `MeshShape` (per-triangle material indices, internal-edge removal), `ConvexHullShape`, `StaticCompoundShape`, collider local offset/rotation and `ScaledShape`, shared immutable shapes per asset.
- Collision layers and filters (group + mask), and a physics material table (friction, restitution, a surface tag shared with 9b audio), re-bound after `CharacterVirtual` state restore.
- Sensors with deterministic enter/stay/exit events and contact impulses, sorted by entity pair after each step; `LinearCast` CCD; damping, gravity factor and allowed DOFs on `RigidBody`.
- Characters: inner body shape (visible to sensors and moving bodies), character-vs-character collision, shape resize, facing control from `CharacterInput`.
- Joints: fixed, hinge, slider and distance, with limits and motors, rebuilt in entity-index order on rollback.
- Queries and bindings: layer-filtered closest/all-hit rays, `castShape` sweeps, allocation-free; budgeted Luau bindings (raycast, sweep, overlap, character state, contacts, impulses) and the matching MCP layout updates.

**Exit criteria**
- Zero new third-party dependencies; all presets warning-free, ASan/TSan clean with Jolt's temp allocator disabled under sanitizers.
- Incremental cooking hits the cache for every collider type; degenerate hulls and non-uniformly scaled spheres/capsules are rejected at the boundary; a sphere rolling over a multi-triangle mesh floor shows no internal-edge impulse spikes.
- Trigger and contact event buffers are identical on 1 and 4 workers and across transaction rollback.
- A 50 m/s, 0.1 m `LinearCast` sphere does not tunnel through a 0.05 m mesh wall; a motorized hinge door and a slider platform carrying a character match within 1 mm at the origin and at (100 km, 0, −100 km).
- The 36000-tick replay probe, extended with every new feature and a mid-session (`start.tick > 0`) `.krpl` round trip, matches every per-tick hash across 3 processes (rule 6).

**Outcome (2026-12-23 — complete)**: every gate of [physics.md §9](./physics.md#9-gates) passes, with no new dependency.
- P-replay covers every feature of the phase in 36,000 ticks and resumes from a snapshot at tick 32,400; sanitizer and MSVC Debug builds run 6,000 ticks.
- P-perf: 1,000 dynamic boxes on a cooked mesh and 100 characters take 1.5 ms per step with 4 workers; events for every body add 9 %. The first measurement was 17 %; recording contacts without a lock fixed it.
- The external audit found no critical defect. Fixed with regression tests: a resumed snapshot lost the surface names of contacts whose bodies were gone; extreme positions, speeds, factors and query arguments could reach Jolt's broad phase as infinities; MCP rounded world anchors of joints to single precision (3 mm at 100 km). Its smaller findings are fixed as well.

**Unverified**: step times on other machines (`kagami_physics_bench` is run by hand).

**Stays out of engine v1**: vehicles (unless the Phase 11 design needs them), runtime fracture, automatic convex decomposition (V-HACD/CoACD), Tier 2 for gameplay truth.

---

## Stylized Lighting — RFC 0003 (after Phase 8, before 9a)

Moved out of Phase 7a at its close (owner decision 2026-12-16). [RFC 0003](rfc/0003-stylized-lighting.md), accepted 2026-12-13, covers toon shading models driven by an analytic key light with ray-traced visibility, light groups, a ray-traced character ambient probe, depth rim and outlines. S0's DRT presets and looks shipped with M8 (#126); its CDL and 3D LUT remain. S1–S5 yield to RFC 0002 where they compete for the denoiser. The S1 data side is done (#110): toon parameters per `.kmodel` material (cooked schema v4), imported from `VRMC_materials_mtoon` 1.0 or set by a model meta's `"toon"` overrides. The S1 renderer side is done (2026-12-23): toon key light with a ray-traced, denoised visibility and the Generic model, gates 1–5 ([rendering.md §4.6](rendering.md#46-key-light-of-toon-surfaces)). S2 is done (2026-12-23): the Face model (shadow SDF) and the Hair model (two strand highlights) in the frame of the instance, cooked schema v8; the frame of a head that turns by itself follows its joint since 9a. The specular response to the key light (S2b) is done (2026-12-23): the material's own BSDF with an adjustable strength and edge, cooked schema v9. Before it, metals under a toon key light were black. S5 is done (2026-12-23): outlines and the depth rim, found in the depth inside `toon_shade`, gate 7, cooked schema v10. S7 is done (2026-12-23): brows and lashes show through the hair in front of them by a short ray, cooked schema v11. S3, S4 and S6 (light groups, ambient probe, caster exclusion) come after 9a.

---

## Phase 9a — Animation & GPU Skinning

- Cooker: glTF skins and animation clips. ozz-animation pose evaluation; once-per-frame GPU skinning on async compute feeding VisBuffer, motion vectors, and BLAS refit, with a periodic BLAS rebuild policy to prevent long-term refit BVH quality degradation.

**Exit criteria**
- Skinned characters show no motion-vector ghosting after reconstruction (FLIP test).
- Animated BLAS refit test: RT shadows and reflections track the animated pose (not bind pose), and periodic BLAS rebuild is verified.
- Render Graph dump asserts each skinned instance runs GPU skinning exactly once per frame.
- Rollback/replay gates pass with animation poses.
- **VLM self-verification gate**: multimodal model inspects skinned character captures (motion, shadows, reflections) for ghosting or pose-tracking artifacts.

**Dependencies to approve**: ozz-animation (0.17.0, approved 2026-12-23).

**Outcome (2026-12-23 — complete)**: every gate of [animation.md §6](./animation.md#6-gates) passes on an RX 7900 XT (RADV, Mesa 26.3.3) and an NVIDIA L4.
- G-ghost: a limb that swings with its shadow and its mirror image has at most 0.014 more LDR-FLIP than the same limb held still, at render scales 1, 0.67 and 0.5. Without motion vectors it is 0.043 or more.
- The frame of a toon head follows the joint named by the model meta's `"head"`.
- VLM gate: a multimodal model compared 64 frames of `gallery_animation` in motion with Converge of the same pose. Bodies, shadows and mirror images track the pose. It found residue: noisy edges on the moving mirror images (ears, tails), a light fringe behind the running fox's tail in the mirror, and thin grey fringes at the tips of moving shadows. Faint stripes in the mirror also appear without motion, so skinning does not cause them.
- A4 holds its budget on the RX 7900 XT: 7.64 ms median at a mean render scale of 0.63. It has no skinned instance. In `gallery_animation`, skinning takes 0.005 ms and the refits 0.023 ms for two foxes of 576 triangles each.

**Unverified**: ANV, and the cost of skinning a character of production size.

## Phase 9b — Audio & RT Acoustics

- Cooker: audio assets and acoustic material properties. Real-time audio thread via `platform` backends (PipeWire runtime-loaded via `dlopen` with ALSA fallback on Linux so graphics-only targets need not link PipeWire; WASAPI on Windows; plus a **headless null/capture backend for CI**); Steam Audio HRTF/reverb DSP only (**built without GPL FFTW, without proprietary Intel IPP, and with Steam Audio's built-in Embree / Radeon Rays / TrueAudioNext ray tracers disabled** — acoustic rays use Kagami's own TLAS per Charter §17); RT acoustic parameter pass with async readback.

**Exit criteria**
- Automated CI gate (headless null/capture backend): audio thread shows zero allocations/locks (instrumented test) and zero underruns in a short run; a separate **opt-in 30-minute soak test** (`-L soak`) verifies long-running stability on real audio output.
- Acoustic occlusion responds to a door open/close within 3 frames (automated parameter check on headless GPU + capture backend).

**Dependencies**: Steam Audio 4.8.1 with PFFFT (DSP sources only), dr_wav 0.14.6 and libopus 1.6.1, approved 2026-12-23 after a check of the bundled notices. Design: [audio.md](./audio.md).

**Outcome (2026-12-24 — complete)**: every gate of [audio.md §9](./audio.md#9-gates) passes on an RX 7900 XT (RADV, Mesa 26.3.3).
- Rendering calls no allocation function and locks no mutex; the null output reports no underrun, and neither did 30 minutes on PipeWire.
- The door gate runs from the cooked sample scene `assets/acoustics` to the samples of the mixer: the gains follow within 3 frames and the sound falls by 16 dB.
- A closed room returns the energy of the statistical theory within 15 % and decays as it says within 2 %.
- 64 spatial voices with reverb take 11 % of a block; the acoustic rays take 0.11 ms in the sample scene.

**Unverified**: WASAPI on a physical Windows machine, sound cards that only ALSA drives, and the acoustic pass on ANV, on NVIDIA and in a large scene. Sound does not bend around edges.

---

## Phase 9c — Gameplay Foundations

**Goal**: The gameplay systems a complete engine needs whatever game is built on it. The scope comes from [RFC 0004](./rfc/0004-showcase-game.md) §7; Tier 1 physics completion moved to Phase 8b after the 2026-12-15 physics audit.

**Design**: [gameplay.md](./gameplay.md) (stages G0–G7).

**Stages**: G0 is done: the simulation loads scripts and prefabs as cooked assets, scripts get contacts and messages as events, messages work as timers, and prefabs, removals and teleports are part of rollback and replay, for Luau and MCP. G1 is done: scripts and MCP change the level, the viewer loads it behind a progress bar, and a saved game survives new versions of its level. G2 is done: models have clip events, root motion, animation graphs, and IK for limbs and feet. G3 is done: cameras blend, cut and follow through rigs that walls do not block, and sequences play shots, placements, clips, sounds and messages. G4 is done: buses with ducking, sound cues with variants and limits, and music whose states fade at bar lines. G5 is done: UI documents take fonts from cooked sets with a fallback chain per locale, show cooked textures as nine-slice images, and end text that does not fit in an ellipsis. G6 is done: the solid static bodies of a world give a navigation mesh, the same on every platform and after every edit or rollback; scripts and MCP ask it for paths, and agents walk along them. G7 is done: `kagami_diorama`, a small game of two levels, uses all of the above from scripts and data, and a minute of recorded input plays it to its end with equal hashes. It showed what scripts and applications lacked, which is now there: action input in Luau and per tick, facing under root motion, and UI nodes that bindings hide.

- Navigation: cooked navmeshes (Recast/Detour), deterministic path queries and steering in the tick, rebuild on committed edits.
- Animation gameplay layer on 9a: state machine with blending, root motion, animation events, two-bone/foot IK.
- Camera system: orbit/follow/diorama cameras with collision; scripted shots and a simple sequencer.
- Gameplay framework: per-entity teleports that keep scene-wide temporal history (no global history or particle reset; motion blur skipped for the teleported object), runtime prefab instantiation from Luau, level load/unload/transitions with a loading screen, gameplay events (contacts, triggers, animation events) to Luau, timers, save/load hooks for 10b.
- Gameplay audio on 9b: buses, music states, sound events.
- First application UI: fonts as cooked assets with per-locale fallback chains as data, KTX2 images for UI documents, and ellipsis truncation (deferred from Phase 8).

**Exit criteria**
- Every item above has a deterministic replay test and a rollback test (rule 6).
- A gray-box sample diorama in the engine repository exercises all six areas.
- MCP tools expose every new component.

**Dependencies**: Recast/Detour 1.6.0 (Zlib), approved 2026-12-24.

**Outcome (2026-12-24 — complete)**: the CPU gates of [gameplay.md §10](./gameplay.md#10-gates) pass with GCC and Clang and under ASan, UBSan and TSan.
- The diorama plays its recorded minute to the end with equal hashes, with and without workers and from a snapshot in the middle.
- It holds 60 frames per second at 1440p on an RX 7900 XT: 12.3 ms GPU median, 14.8 ms p99. At 4K, dynamic resolution holds them with 1440 internal lines; native 4K takes 27.5 ms, most of it in lighting and the denoiser.
- A path costs 3 µs in a room; a door that opens costs 2 to 3 ms per tile in the tick that asks next.
- The replay gate found that a character under a falling crate could step differently after a rollback: Jolt broke ties between sweep hits in the order of its broad-phase tree. It is patched ([physics.md §6.2](./physics.md#62-determinism)).

**Unverified**: the diorama on ANV and on physical Windows, and its frame times since the companion joined.

---

## Phase 10a — Vendor Adapters & Windows Parity

- Adapters inside `engine/rhi/src/` per Charter §12 per-OS availability: FSR-SR, DLSS-SR/RR via NGX, `VK_AMD_anti_lag` on Linux and Windows; FSR-FG (Windows; Linux/Wayland FidelityFX swapchain proxy verified if supported, else listed unverified with exact reason) and XeSS-SR (Vulkan, supports AMD/NVIDIA/Intel via DP4a/XMX) on Windows. `VK_NV_low_latency2` and DLSS-FG moved to [their own section](#nvidia-low-latency--frame-generation-deferred). (XeSS-FG and XeLL remain out of scope until Intel ships a Vulkan API; Linux XeSS-SR remains out of scope until Intel ships native Linux `.so` binaries.)
- Windows runtime parity (Win32, WASAPI, HDR via `IDXGIOutput6`, GameInput/XInput, overlapped I/O) on a physical Windows RT-GPU machine.

**Exit criteria**
- Full test suite passes with every vendor adapter absent.
- On the Linux development machine (RX 7900 XT / RADV): **FSR-SR** and **`VK_AMD_anti_lag`** (in RADV since Mesa 26.3) are verified with zero validation messages; **FSR-FG** is verified on Linux/Wayland if the FidelityFX Vulkan proxy swapchain functions there, or listed as unverified with the exact reason.
- With the Windows build, under Proton and gamescope (accepted by the owner on 2026-12-25) or on a Windows RT-GPU machine: full GPU validation suite (both Sync and GPU-AV passes, zero messages), WASAPI audio, HDR (`IDXGIOutput6` + swapchain), gamepad input, **FSR-SR/FG**, and **XeSS-SR** (Vulkan DP4a path on AMD, or XMX on Intel) pass; NVIDIA/Intel-exclusive adapters are validated on their respective hardware or listed as unverified with the exact reason.
- Frame generation: automated FLIP on UI regions shows no UI warping.
- **VLM self-verification gate**: multimodal model inspects upscaler/FG comparison captures for UI warping or disocclusion artifacts.

**Outcome (2026-12-25 — complete)**: the owner closed the phase and moved the two adapters that need an NVIDIA GPU with a display to [their own section](#nvidia-low-latency--frame-generation-deferred). Against the exit criteria:
- GPU-AV on the Windows build covered RHI, render graph and the smoke suites, not the quality suites. Its messages, and those of Synchronization Validation, were only about the shaders of AMD's FSR 4 library.
- Under Proton the GPU driver, the audio and the gamepad code are not those of Windows.

What was built and checked:
- FSR super-resolution runs as passes of the render graph on Linux and Windows ([rendering.md](./rendering.md) §7.4). Checked on an NVIDIA L4 and on the RX 7900 XT (RADV). Physical Windows is not verified.
- DLSS super-resolution is an optional build option on Linux, with TAAU as its fallback ([rendering.md](./rendering.md) §7.5). Checked on the same L4 with DLSS 310.4.0.
- DLSS Ray Reconstruction denoises and upscales in one step, in place of the engine denoiser ([rendering.md](./rendering.md) §7.6). It is the closest to the reference in most scenes, but not at night with many small lights, and costs the most. Checked on the same L4.
- FSR 4 is an optional build option for Windows targets ([rendering.md](./rendering.md) §7.7). Checked with version 4.1.2 under Proton on the RX 7900 XT, not on Windows.
- XeSS is an optional build option for Windows targets ([rendering.md](./rendering.md) §7.8). Checked with version 2.0.2 under Wine on the RX 7900 XT, not on Windows or an Intel GPU.
- FSR frame generation comes with the same SDK ([rendering.md](./rendering.md) §7.10). The UI is composed after generation; a test checks its regions with FLIP in SDR and HDR10. Checked with version 3.1.6 under Proton in gamescope on the RX 7900 XT. A multimodal model reviewed comparison captures on 2026-12-25: no UI warping and no blend across cuts. It found double images of moving reflections and particles, partly transparent feet and hands, and thin lines along moving edges, mostly at 30 rendered frames per second. The upscalers TAAU, FSR 3.1, FSR 4 and XeSS were reviewed as well ([rendering.md](./rendering.md) §7.3): no trails, but rough edges with TAAU and FSR 3.1. DLSS and Ray Reconstruction followed on the L4: no trails either.
- Packages carry the runtimes of these SDKs only on request ([shipping.md](./shipping.md) §7). Checked with a Linux package that has the DLSS libraries: it plays its self-test on the RX 7900 XT, which has no DLSS. Loading them from a package is not verified on an NVIDIA GPU, and no Windows package has been built with vendor runtimes.
- `VK_AMD_anti_lag` and a wait before the input is read shorten the way from input to image on every GPU ([rendering.md](./rendering.md) §7.9): 26.7 to 12.4 ms at 9.3 ms per frame on the RX 7900 XT (RADV), with zero validation messages.
- The offscreen GPU suites of the Windows build (`mingw-cross`) pass under Proton on the RX 7900 XT (RADV): RHI, render graph, renderer, runtime, agent MCP and the Stress-7b gates with Synchronization Validation, and RHI, render graph and the smoke suites with GPU-AV. The validation layer checked the calls that reach the Linux driver. It had messages only about the shaders of AMD's FSR 4 library ([rendering.md](./rendering.md) §7.7).
- The same suites, without the Stress-7b gates, pass on an NVIDIA L4 with Synchronization Validation. That run kept only the messages of the last Vulkan instance of each program, so it does not show that there were none. With GPU-AV the suites with the whole renderer hang the device, as they did for the Linux build on that GPU ([#154](https://github.com/carrotciallo/kagami/issues/154)).
- The performance suites and Mirror-0's `--perf` run under Proton on the RX 7900 XT within their budgets, like the Linux build on the same day: 7.34 ms GPU median at a mean render scale of 0.616, against 7.65 ms at 0.630 on Linux. Both use the same GPU driver.
- WASAPI and XInput run under Proton. The output played ten seconds of test tones without an underrun; the recording has no discontinuity except for one gap of about 21 ms after the default device changed ([audio.md](./audio.md) §5). A virtual Xbox 360 pad reported every button and axis correctly and survived unplugging ([input.md](./input.md) §4). Both go through Proton's own implementations, not those of Windows.
- On 2026-12-25 the owner accepted runs under Proton and gamescope in place of the physical Windows machine. These do not show GPU drivers for Windows, WASAPI on real hardware or installed input methods, which stay listed as unverified. The engine has no `IoRing` backend: Windows streaming uses overlapped reads.
- The peak luminance and primaries of a Windows monitor in HDR mode come from `IDXGIOutput6` ([rendering.md](./rendering.md) §10.2). Checked under Proton with DXVK in gamescope, not on Windows.
- Windows text input goes through TSF, with IMM32 next to it for older input methods ([ui.md](./ui.md) §5.3). A test acts as a text service: hosted Windows CI runs all of it, Wine only the part without compositions. Typing through an installed input method is not verified.

**Unverified**: GPU work, sound, gamepads and HDR on physical Windows, vendor adapters on Intel GPUs, typing through an installed Windows input method, and loading the DLSS libraries from a package on an NVIDIA GPU. A tester's Arc B580 crashes on Windows in its first real GPU work; the cause is not known ([#231](https://github.com/carrotciallo/kagami/issues/231)).

**Dependencies**: the owner approved the FidelityFX SDK, NGX, Streamline and the XeSS SDK on 2026-12-24. The redistribution terms of each are checked before it is integrated.

---

## Phase 10b — Shipping Export, Save/Settings & Release Compliance

**Goal**: Turn any game built on Kagami into self-contained, legally compliant Windows and Linux release packages.

**Design**: [shipping.md](./shipping.md) (stages E0–E6). They needed nothing from Phase 10a, so they started before it closed.

- Standalone export/packaging pipeline in `tools/`: packages a game target's reachable cooked asset bundle, precompiled `.spv` shaders, Luau scripts, bundled fonts, audio, and release binary into self-contained **Windows** and **Linux** distribution packages runnable outside the source tree and dev toolchain.
- Shipping build stripping (roadmap release-package policy; Dear ImGui also per Charter §14.4): compile-time exclusion of the MCP server (unless explicitly enabled for test builds), Dear ImGui debug overlay, Tracy client, and Slang compiler/runtime libraries; explicit runtime dependency manifest (e.g., Windows GameInput redistributable if used).
- Distribution compliance: automated generation of `THIRD_PARTY_NOTICES` and CC-BY-4.0 asset credits, cross-checked against `assets/LICENSES.md` and the packaged asset manifest.
- Game-essential runtime plumbing: versioned save-game serialization & migration (reusing Phase 5a schema), persistent user settings (resolution, HDR toggle, `PaperWhiteNits`, audio volume, key/gamepad rebinding), and first-run `VkPipelineCache` warmup written to the user cache directory (never the install directory) and invalidated on driver version or `pipelineCacheUUID` change.

**Exit criteria**
- Exported Linux and Windows release packages launch and run a sample scene cleanly from an isolated directory with no repository checkout, no build tree, and no dev toolchain installed.
- Binary symbol and manifest checks confirm no Dear ImGui, Tracy, or Slang compiler runtime ships in Release packages, and `THIRD_PARTY_NOTICES` + asset credits match every packaged dependency and `assets/LICENSES.md` entry.
- Save/load round-trip (including schema version migration) and settings persistence pass automated tests.

**Outcome (2026-12-25)**: Phase 10b is closed. All stages of [shipping.md](./shipping.md) are in. CI builds and checks the Linux and Windows packages; the packaged diorama plays its recorded minute through both levels from a read-only directory without source or build trees, with the state hash of the development build. The Windows package, built by MSVC, did so under Proton, as the owner accepted in place of a physical Windows machine (shipping.md §9).

**Unverified**: the packages on physical Windows, where a tester's Arc B580 still crashes in its first real GPU work ([#231](https://github.com/carrotciallo/kagami/issues/231)).

---

## Phase 10c — Lighting & Denoising in Motion

**Goal**: Outdoor scenes with moving characters look clean, at a lower cost than today. Added on 2026-12-25 after the owner played the diorama at 4K (High, render scale 0.75, FSR 3) and found blotches and smeared shadows. It starts when 10b closes and comes before the showcase game, which needs it.

**Findings** (diorama, RX 7900 XT). Neither the upscaler, the render scale nor indirect light is the main cause: TAAU, native resolution and direct light alone show the same. The direct light signal has two faults:
- A sky shadow ray that a moving instance blocks marks its pixel as dynamic, which cuts the history of direct light to 3 frames. That was about 70–78 % of the image in the garden.
- Sun, sky and lamps are resampled into one sample per pixel, and some pixels draw no sun candidate at all. The denoiser takes this signal for nearly noise-free ([rendering.md](./rendering.md) §6) and filters it narrowly.

A prototype samples every directional light and the sky once per frame, adds them up, filters sky light with indirect light, and lets only the sun and lamps mark direct light as dynamic. RMSE of 16×16 block means around the hero fell from 3.40 to 2.24 SDR levels and the bias from −1.19 to +0.25, for 20.25 ms instead of 19.8 ms per 4K frame.

**Stages**
1. Tests that see the fault: outdoor scene, running characters and frame rates above the tick rate, against converged references. The present gates mostly use indoor or still views.
2. The prototype as a real implementation, also with ReSTIR DI reuse, checked against the indoor, night, fog and glass gates.
3. Remaining defects: ragged edges of moving shadows, faint lamp shadows in the study that the filter erases, and the dark side of the garden platform, whose cause is not known.
4. Cost: direct lighting (about 4.0 ms at 4K, scale 0.75) and `dn_temporal` (2.35 ms) are the largest parts to reduce.

**Status** (2026-12-25)
- Stages 1 and 2 are done: gate D-d ([rendering.md](./rendering.md) §6.3) and the separate sun and sky samples (§4.2 step 6). In the garden the RMSE of 16×16 block means over the whole image fell from 2.85 to 0.72 SDR levels, in the study from 0.73 to 0.47.
- Stage 3: moving shadow edges are sharper (§6.2). The dark side of the platform lacked the light of the planet's ground below the horizon (§5.2). The faint lamp shadows in the study are visible again, but still weaker than in the reference.
- Stage 4: the frame takes 19.4 ms instead of 19.7 ms in the same session. Direct lighting (3.9 ms) and `dn_temporal` (2.35 ms) stay the largest parts.

**Exit criteria**
- The new motion gates pass, with limits set from stage 2, and fail on the renderer before it.
- No existing lighting or denoiser gate gets a looser limit.
- The diorama at 4K, High and scale 0.75 takes no more GPU time than before the phase (19.8 ms median).
- The owner plays the diorama again and accepts the image (manual review gate).

**Outcome (2026-12-25 — complete)**: gate D-d and the wall test pass, no existing gate got a looser limit, and the frame takes 19.4 ms against the limit of 19.8 ms. The owner played the packaged diorama at 4K and accepted the image as much better. A faint impression of noise that grows with motion remains and is left for later ([#442](https://github.com/carrotciallo/kagami/issues/442)), as are the weak lamp shadows in the study.

---

## Neural Reconstruction (After 10c)

Decided by the owner on 2026-12-31 and 2027-01-01, after the denoiser written by hand still left blotches and grain in
dense scenes in motion. One published network, Open Image Denoise 3, denoises and upscales every frame on every GPU
([rendering.md §6–§7](./rendering.md#6-from-noisy-light-to-the-network-charter-104)).

- **Removed**: the denoiser with its passes, sample reuse (ReSTIR DI), TAAU as an upscaler, FSR 3.1, FSR 4, DLSS and
  XeSS super-resolution, the lighting grid (`lighting_rows`) and the training tools of [RFC 0005](./rfc/0005-neural-denoising.md).
  Phases 7a, 10a and 10c above describe them as they were. DLSS Ray Reconstruction and FSR frame generation stay.
- **Changed in the engine**: noise that is independent between pixels, light without its materials as the input,
  materials at native resolution, one image behind glass, and indirect rays per block of pixels.
- **Measured**: on the RX 7900 XT, the A4 room takes 7.3 ms at 1440p (p50, scale 0.54), G-budget 13.3 ms (p95, scale 0.75), and
  the Bistro played live at 4K 15.1 ms (p50) and 17.8 ms (p95), 66 frames a second on average. 13 % of those frames miss 16.7 ms.
- **Not verified**: the network on GPUs other than the RX 7900 XT, and on Windows; DLSS Ray Reconstruction with the new inputs.

---

## Phase 11 — Showcase Game

**Goal**: Build a complete, playable game with Kagami Engine that demonstrates all delivered mandatory engine features (Phases 0–10c), is genuinely fun to play, and exports via Phase 10b as standalone finished builds runnable on both Windows and Linux. The design is "Prism Atelier", a diorama light-routing puzzle game with time-loop echoes ([RFC 0004](./rfc/0004-showcase-game.md)). It lives in a separate repository that consumes the engine (RFC 0004 §8), takes its art direction from the look and feel of *Monument Valley* (RFC 0004 §11), and starts with the G0 beam prototype as soon as Phase 8b lands.

**G0 (in progress since 2026-12-26)**: the game's puzzles need sunlight that mirrors throw onto walls, which is an engine feature: directional light over flat mirrors ([rendering.md §4.7](./rendering.md#47-directional-light-over-flat-mirrors)). The grey-box cabinets and the agreement test of RFC 0004 §4 live in the game's repository.

**Exit criteria**
- Feature coverage matrix maps every delivered mandatory engine feature (Phases 0–10c, excluding optional Phase T2 and Research Tracks; vendor SDK adapters capability-gated with engine baseline fallback) to a concrete playable moment in the game.
- Exported via Phase 10b into standalone Windows and Linux release packages and verified running end to end on both platforms outside the source tree and dev toolchain.
- A recorded deterministic replay playthrough exercises the game end to end, passing zero-warning builds, sanitizers, both Vulkan validation passes (zero messages), the target real-time frame budget, and the **8 GB GPU memory baseline** (enforced via VMA budget).
- Confirmed genuinely fun and playable through human playtesting, together with consolidated human visual and physical HDR display sign-off (manual review gate).

---

## Phase 12 — Editor

**Goal**: One person makes a small game with Kagami, from an empty project to a package that runs on another machine, without writing JSON by hand. The owner asked for a complete editor on 2026-12-26; the design is [RFC 0006](./rfc/0006-editor.md). It lives in `apps/editor/`, uses the cooker, the exporter and the MCP tools that exist, and is left out of shipping builds.

**Status (2026-12-29)**: All stages are built, ED0a to ED7. The owner accepted ED0a and ED0b on 2026-12-26 and 2026-12-27, and the shell and the first steps of ED1 on 2026-12-28. [editor.md](./editor.md) is the user guide, and [RFC 0006 §4.1](./rfc/0006-editor.md#41-state-and-decisions) lists what was decided on the way. **Open**: the owner makes a level and accepts the editor; one cabinet of the showcase game is rebuilt in it; packages for Windows from the editor, which need a player kit from MSVC; and a validation run on the Intel Arc B390. The owner decided on 2026-12-26 that the editor uses the engine's own UI (RFC 0006 §5) and chose the visual direction (§6).

**Stages** (RFC 0006 §4)
- **ED0a — Trial of the look**: outliner, inspector and menu from the engine's own UI over Mirror-0. The owner judges look and feel before the rest is built.
- **ED0b — Components**: a modern component library on `render_2d` with popups, text selection, clipboard, tree, table and docking; the debug panel of Mirror-0 moves to it, and Dear ImGui leaves the repository.
- **ED0c — Shell**: the scene in a part of the window, history kept while objects are dragged, file drop, docked panels, theme. The viewport draws on demand: once the image has settled, it is held until something changes (RFC 0006 §3.8).
- **ED1 — Scene editing**: documents with undo and byte-stable saving, outliner, inspector from the schema, gizmos, recovery after a crash, and a solid view without ray tracing for placing things.
- **ED2 — Assets**: full view with floating tools, browser, import, background cooking, scene reload, thumbnails.
- **ED3 — Play and diagnostics**: a generic game host, play controls, console, profiler, physics and navigation overlays. From here on the showcase game can use the editor.
- **ED4 — Prefabs and groups**: instances with overrides.
- **ED5 — Look**: material assets, light and sky, exposure tools, comparison with the reference path tracer.
- **ED6 — Specialized editors**: sequences, animation graphs, UI documents, sound cues and music.
- **ED7 — Agents, packages, close**: MCP in the running editor with a shared history, packages, templates, user guide.

**Exit criteria**
- Both diorama levels and one cabinet of the showcase game are rebuilt in the editor from their models, sounds and scripts, and packaged for Linux and Windows from it.
- Random edit sequences, undone completely, restore the document bit for bit. Opening and saving any scene of the repository changes no byte.
- The diorama played in the editor gives the state hashes of its recorded playthrough, and Stop leaves the document unchanged.
- While an object is dragged, the image meets the limits of gate D-d ([rendering.md](./rendering.md) §6.3). A game without the editor costs no more GPU time than before.
- An open editor whose scene has settled and that gets no input submits no GPU work. The solid view traces no ray and is absent from shipping builds (RFC 0006 §3.8).
- Zero validation messages, sanitizers clean, and gate G-strip finds nothing of the editor in shipping builds.
- The owner makes a level with it and accepts it (manual review gate).

**Dependencies**: none added; Dear ImGui is removed in ED0b. A monospaced font (OFL-1.1) and the icons need an approved source or are drawn for the editor.

---

## Phase T2 — Tier 2 GPU Simulation (Optional)

AVBD (rigid/cloth/soft) and MLS-MPM behind benchmarks; collider mirror + sparse SDF collisions; async readback summaries only. Not on the critical path: it becomes a default feature only after benchmarks on all three baseline vendors (Charter §15).

**Exit criteria**: no synchronous readback (graph dump); Tier 1 state hashes unchanged with Tier 2 on/off.

**References** (reviewed 2026-12-07, not adopted):
- [NeDO — Neural Deformable Optimizer](https://github.com/zhojyu/nedo) (Apache-2.0; CUDA/Warp/PyTorch, so algorithms only, never code). Candidate inputs: its DAT (division-plane step truncation, adapted from NVIDIA Newton) as the penetration-free projection paired with AVBD cloth; its incremental-potential energy terms (stretch, bending, contact, friction, stitching) as a cross-check. The learned optimizer itself is a Research Track item only (Charter §23: mandatory non-neural fallback; training code unreleased).

## Engine v2 — Pure 2D, HD-2D & Box2D (Deferred)

Deferred on 2026-12-15 by the owner: engine v1 concentrates on 3D, and the text and UI that 3D games need stay in Phase 8. This scope is planned after Phase 11 as part of engine v2. Charter §14.1–14.2 still binds it, and v1 work must not close it off. The `HistoryResetMask` path of Charter §13 Invariant 6 stays in the renderer.

- `render_2d` sprites and pure-2D dead-pass culling (Charter §13 Invariant 3).
- HD-2D sprites in RT lighting: `HistoryResetMask` on flipbook changes (resetting both denoiser and upscaler history per Charter §13 Invariant 6), light-oriented shadow proxies, cooked tight hulls.
- Box2D v3 (**pinned ≥ v3.2**, where `b2World_GetSnapshot` / `RestoreFromSnapshot` exist as experimental APIs; `userData` is zeroed on snapshot and remapped from ECS).

**Exit criteria** (carried over from the former Phase 8):
- Flipbook test: no temporal smearing through denoiser/TAAU (FLIP vs. reference).
- Grazing-light test: no 1-px line shadows.
- Pure-2D mode presents at native refresh with 3D stages culled (graph dump).
- Rollback/replay gates pass with Box2D state, including structural body add/remove rollback and post-restore stacking stability.
- **VLM self-verification gate**: HD-2D sprite lighting/shadows and flipbook captures.

**Dependencies to approve**: Box2D (≥ v3.2).

## NVIDIA Low Latency & Frame Generation (Deferred)

Moved out of Phase 10a on 2026-12-25 by the owner. Neither is implemented. Both work on a swapchain, and the only NVIDIA GPU used so far, a cloud L4, cannot present. The work starts when an NVIDIA GPU with a display is in the development machine, and blocks no phase.

- `VK_NV_low_latency2` on Linux and Windows, next to `VK_AMD_anti_lag` ([rendering.md](./rendering.md) §7.6).
- DLSS-FG through Streamline on Windows. The owner approved Streamline on 2026-12-24; its redistribution terms are checked before it is integrated.

**Exit criteria**: zero validation messages; input-to-image time measured with and without `VK_NV_low_latency2`; for DLSS-FG, the FLIP test of the UI regions and the VLM review that FSR-FG passed. Windows-only parts that Proton cannot run are listed as unverified with the exact reason.

## Orthographic Camera (After 10c)

Owner decision 2026-12-25: worth adding to the engine, although the showcase game does not require it (RFC 0004 §11). It does not block Phase 11.

**Scope**: a projection choice on the camera (`CameraDesc`, the `Camera` component, MCP and the diorama camera), and everything that derives rays, depth or pixel sizes from a perspective view: primary rays and position reconstruction, culling and cluster LOD, motion and reprojection, the denoiser's footprints, fog and aerial perspective, depth of field, picking and the vendor upscalers' camera inputs. Charter §4 prescribes infinite reverse-Z for 3D; an orthographic view needs a finite range, so the design decides this first and proposes any Charter change to the owner.

**Exit criteria**
- An orthographic view passes the same reference comparison as a perspective one, still and moving, with zero validation messages.
- Perspective views do not change and cost no more GPU time.

**Status** (2026-12-25): implemented ([orthographic.md](./orthographic.md)): projection, all passes, components, MCP and camera blends. The owner approved the finite reverse-Z range, and Charter §4 states it.

---

## Research Tracks (Continuous)

Charter §23 items proceed only as isolated experiments with baseline fallbacks and never block a phase.

- **Learned denoiser** ([RFC 0005](rfc/0005-neural-denoising.md)). It was moved out of Phase 7a at its close. The hand-written split-signal denoiser stays as the baseline and fallback. A learned model ships only if its real-time inference costs at most 1 ms more than the hand-written denoiser at native 4K on the RX 7900 XT.
- **Neural texture compression** (Intel TSNC, MIT, [intel/tsnc](https://github.com/intel/tsnc); Belcour & Benyoub 2025). Evaluate it with the 7b VRAM budget: it claims 2–4× over BCn. Blockers today: the SDK is D3D12/HLSL only (the decode would be re-implemented in Slang), the encoder builds on Windows only, and an MLP decode at every ray hit multiplies its cost under path tracing. The experiment re-implements the decode in Slang and measures the per-hit cost; a hybrid would decode neurally only for primary VisBuffer shading and keep BCn or low-mip proxies for secondary rays.

---

## Cross-Cutting Risks

| Risk | Impact | Mitigation |
| :--- | :--- | :--- |
| Only one GPU (RDNA 3, 20 GB) available | Baseline claims for RDNA 2 / Turing / Arc unverified; large VRAM hides 8 GB overruns | Enforce 8 GB memory gates via VMA budget caps; acquire or rent RDNA 2, NVIDIA and Intel GPUs before Phase 7b budgets are frozen; label numbers "RDNA 3 only" until then |
| No Windows test machine | Windows GPU drivers, WASAPI on real hardware and installed input methods unverified | MSVC build in hosted CI from Phase 0; Windows builds run under Proton and gamescope (accepted for Phase 10a on 2026-12-25); Windows users report the rest |
| HDR verified on one display/compositor (Hyprland + RADV) | Other compositors and Windows HDR may behave differently | Test other compositors when installed; Windows HDR (`IDXGIOutput6`) checked only under Proton in gamescope |
| RADV has no default transfer-only queue | Transfer-queue ownership paths less exercised | Logical-queue fallbacks; optional `RADV_PERFTEST=transfer_queue` runs; NVIDIA/Intel tests when hardware exists |
| Solo developer + agents | Scope creep | Strict phase gates, YAGNI, split phases, Phase 4 go/no-go review |
| GPU hangs on the only desktop GPU | Driver reset can kill the session | No live hang tests in automation (AGENTS.md §4.3) |
| Hosted CI runners have no RT-capable GPU | GPU tests cannot run there | Self-hosted runner (trusted branches only) from Phase 2 |
| Self-hosted runner on a desktop | Untrusted code execution; noisy timings | No fork PRs; concurrency 1; timing gates only on an idle GPU |
