# Kagami Engine — Delivery Roadmap

Status: active · Last updated: 2027-01-01 · Phases 0–10c are complete

This roadmap orders the work defined in [ARCHITECTURE_CHARTER.md](../ARCHITECTURE_CHARTER.md) into phases with measurable exit criteria. It is risk-driven: the earliest phases prove the assumptions the rest of the Charter depends on.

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

## Completed Phases

What each finished phase delivered, and what is still not verified. The designs in the linked documents are kept up to
date; the exit criteria, measurements and audit records of these phases are in the Git history of this file
(up to `816f9cd8`).

### Phase 0 — Repository & Toolchain Foundation

2026-12-07. Presets, warnings as errors, the pinned Slang compiler, layering and SPDX checks, the shader ABI test, hosted CI.

### Phase 1 — Core & Platform

2026-12-07. `core` (arenas, handles, math, color, PRNG, clock, job system) and `platform` (Wayland, Win32, files).

**Unverified**: Wayland compositors other than Hyprland and headless Weston; DPI changes and several monitors on Windows.

### Phase 2 — RHI Bring-Up

2026-12-07. Vulkan 1.4 devices, queues, bindless resources, memory budgets, swapchains, acceleration structures, asynchronous
pipelines, device-lost reports.

**Open**: the self-hosted GPU runner is not registered, so GPU suites run locally. Real `VK_EXT_device_fault` data has
not been seen; only the injected path runs.

### Phase 3 — Render Graph

2026-12-07. Barriers, queue ownership, aliasing and timings from declared passes ([render_graph.md](./render_graph.md)).

### Phase 4 — Prototype "Mirror-0" (Architecture Gate)

Go on 2026-12-08: [prototype.md](./prototype.md), reviewed in [RFC 0001](./rfc/0001-mirror-0-review.md), which also set the
frame budget of Phase 7b.

### Phase 5a — Schema, ECS & Cooker

2026-12-08. One schema for C++, Slang and JSON; archetype ECS; the offline cooker and its manifest
([data_model.md](./data_model.md)).

### Phase 5b — Tier 1 Physics & Deterministic Replay

2026-12-09. Jolt under the determinism contract, rollback of bodies and constraints, replay files
([data_model.md §6](./data_model.md#6-physics-and-replay)).

### Phase 6 — MCP Control Plane v1 & Scripting

2026-12-09. MCP tools from the schema ([mcp.md](./mcp.md)), Luau scripts ([data_model.md §7](./data_model.md#7-scripting-luau)),
actions and gamepads ([input.md](./input.md)).

**Open**: Windows GameInput. Its header ships only with the GDK, and its redistribution terms are unreviewed; XInput is used.

### Phase 7a — Lighting Quality, Denoising, TAAU & Full HDR

2026-12-16. Lights, sky, fog, glass, layered materials, decals, subsurface scattering, lens effects and HDR output
([rendering.md](./rendering.md)). Its denoiser and TAAU are replaced, see *Neural Reconstruction* below.

**Unverified**: HDR on KDE and GNOME, and the lens effects on ANV.

### Phase 7b — Culling, Cluster LOD, TLAS Residency & Streaming

2026-12-22. Two-phase Hi-Z, cluster LOD, TLAS residency and streaming within the 8 GB budget ([geometry.md](./geometry.md)).

**Unverified**: streaming with the `io_uring` backend in gate G-io, which passed with `pread` only.

### Phase 8 — Text & UI

2026-12-22. Quads, MSDF text for CJK and right-to-left scripts, input methods, the retained UI ([ui.md](./ui.md)).

**Unverified**: installed input methods on Hyprland and Windows.

### Phase 8b — Tier 1 Physics Completion

2026-12-23. Cooked colliders, layers, materials, contact events, joints, characters and queries ([physics.md](./physics.md)).

**Stays out of engine v1**: vehicles (unless the Phase 11 design needs them), runtime fracture, automatic convex
decomposition (V-HACD/CoACD), Tier 2 for gameplay truth.

### Phase 9a — Animation & GPU Skinning

2026-12-23. ozz-animation poses, skinning once per frame, refits of acceleration structures ([animation.md](./animation.md)).

**Unverified**: the cost of skinning a character of production size.

### Phase 9b — Audio & RT Acoustics

2026-12-24. Mixer, HRTF, music and sound assets, acoustics by ray tracing ([audio.md](./audio.md)).

**Unverified**: WASAPI on physical Windows, sound cards that only ALSA drives, and the acoustic pass in a large scene.

### Phase 9c — Gameplay Foundations

2026-12-24. Levels, prefabs, animation graphs, IK, cameras, sequences, navigation and UI documents, shown by
`kagami_diorama` ([gameplay.md](./gameplay.md)).

### Phase 10a — Vendor Adapters & Windows Parity

2026-12-25. Of its adapters, DLSS Ray Reconstruction, FSR frame generation and `VK_AMD_anti_lag` are still in the engine
([rendering.md §7](./rendering.md)). The owner accepted runs under Proton and gamescope in place of a physical Windows machine.

**Unverified**: GPU work, sound, gamepads and HDR on physical Windows beyond what testers report
([#231](https://github.com/carrotciallo/kagami/issues/231)), and the DLSS libraries from a package on an NVIDIA GPU.

### Phase 10b — Shipping Export, Save/Settings & Release Compliance

2026-12-25. Packages for Linux and Windows, notices, saves, settings, pipeline cache ([shipping.md](./shipping.md)).

**Unverified**: the packages on physical Windows.

### Phase 10c — Lighting & Denoising in Motion

2026-12-25. Separate samples for sun, sky and lamps, and gate D-d for scenes in motion ([rendering.md](./rendering.md) §4.2, §6.3).
Orthographic cameras followed on the same day ([orthographic.md](./orthographic.md)).

---

## Stylized Lighting — RFC 0003

[RFC 0003](rfc/0003-stylized-lighting.md): toon key light, face and hair models, specular response, outlines, depth rim, and brows
through hair are done ([rendering.md §4.6](rendering.md#46-key-light-of-toon-surfaces)). **Open**: the CDL and 3D LUT of S0, and
S3, S4 and S6 (light groups, ambient probe, caster exclusion).

---

## Neural Reconstruction (After 10c)

Decided by the owner on 2026-12-31 and 2027-01-01, after the denoiser written by hand still left blotches and grain in
dense scenes in motion. One published network, Open Image Denoise 3, denoises and upscales every frame on every GPU
([rendering.md §6–§7](./rendering.md#6-from-noisy-light-to-the-network-charter-104)).

- **Removed**: the denoiser with its passes, sample reuse (ReSTIR DI), TAAU as an upscaler, FSR 3.1, FSR 4, DLSS and
  XeSS super-resolution, the lighting grid (`lighting_rows`) and the tools to train a network of our own. DLSS Ray Reconstruction and FSR frame generation stay.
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
- HD-2D sprites in RT lighting: `HistoryResetMask` on flipbook changes (resetting all history per Charter §13 Invariant 6), light-oriented shadow proxies, cooked tight hulls.
- Box2D v3 (**pinned ≥ v3.2**, where `b2World_GetSnapshot` / `RestoreFromSnapshot` exist as experimental APIs; `userData` is zeroed on snapshot and remapped from ECS).

**Exit criteria** (carried over from the former Phase 8):
- Flipbook test: no temporal smearing through the reconstruction (FLIP vs. reference).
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

## Research Tracks (Continuous)

Charter §23 items proceed only as isolated experiments with baseline fallbacks and never block a phase.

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
