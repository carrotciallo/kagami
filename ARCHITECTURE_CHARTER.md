# Kagami Engine — Architecture Charter

> **Mission**: Build a cross-platform, high-performance, experimental 3D game engine, with HD-2D as engine v2 scope (§14), in modern C++—architected from the ground up around hardware ray tracing as the sole lighting truth, end-to-end GPU-driven execution, and LLM/agent-native scene orchestration.

This Charter is the authoritative architecture specification. [AGENTS.md](./AGENTS.md) defines the engineering workflow; [docs/roadmap.md](./docs/roadmap.md) defines delivery phases and [docs/prototype.md](./docs/prototype.md) the first vertical-slice prototype.

Third-party libraries named in this Charter are **selected candidates**; each one still passes the AGENTS.md dependency gate (explicit approval + license check) at the moment it is integrated.

**Contents**

- Part I — Foundations: §1 Baseline · §2 Design Pillars · §3 Non-Goals · §4 Conventions · §5 Module Layering · §6 Frame, Threading & Time
- Part II — Rendering: §7 RHI · §8 Render Graph & Queues · §9 Geometry & Visibility · §10 Ray-Traced Lighting & Materials · §11 Color, HDR & Display · §12 Upscaling, Frame Generation & Latency · §13 Canonical Frame Pipeline · §14 2D, HD-2D, Text & UI
- Part III — Simulation & Runtime: §15 Physics · §16 Animation · §17 Audio · §18 Input · §19 Scene Data, Schema & Scripting · §20 Assets & Streaming
- Part IV — Agent & Verification: §21 MCP Control Plane · §22 Observability & Verification · §23 Experimental Research Tracks

---

# Part I — Foundations

## 1. Technical Baseline

| Dimension | Specification | Architectural Requirements & Notes |
| :--- | :--- | :--- |
| **Core Languages** | **C++23** (Engine Runtime)<br>**Slang** (Unified Shaders) | Single-source modular shaders compiled to **SPIR-V 1.6**; eliminates preprocessor macro permutation sprawl and multi-language shader drift. |
| **Graphics Backend** | **Vulkan 1.4** + KHR Ray Tracing | Sole initial backend isolated behind a narrow RHI boundary. **Required**: `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, `VK_KHR_ray_tracing_maintenance1`, `VK_EXT_mesh_shader`, plus the core 1.2–1.4 features the architecture relies on (`bufferDeviceAddress`, descriptor indexing / bindless, `scalarBlockLayout`, `drawIndirectCount`, `timelineSemaphore`, `synchronization2`, `dynamicRendering`, `hostQueryReset`, and `geometryShader` as a capability-only requirement because Slang emits the `Geometry` SPIR-V capability when a fragment shader reads `SV_PrimitiveID` — no geometry shader stage is used). **Optional, capability-gated**: `VK_KHR_ray_tracing_pipeline` (§9.4), `VK_EXT_memory_budget`, `VK_KHR_device_fault` / `VK_EXT_device_fault`, `VK_KHR_calibrated_timestamps`. The device check is `apiVersion >= 1.4.0` plus explicit feature/extension queries; the `1.4.3xx` minimums in AGENTS.md apply to headers, loader and validation layers, not to the driver's reported patch version. |
| **Target Platforms** | **Windows** & **Linux** | Win32 on Windows; **Wayland only** on Linux, for native HDR swapchain presentation (`wp-color-management-v1`). X11 sessions are not supported (decided 2026-12-07: X11 offers no HDR path and would double the input/windowing surface). |
| **Hardware Baseline** | **Hardware-RT GPUs (8 GB+ GPU Memory)** | Capability-gated rather than bus-gated: NVIDIA RTX (Turing+), AMD RDNA 2+, Intel Arc (Alchemist+), and modern hardware-RT APUs/SoCs (e.g., RDNA 3.5+ / Xe2+) meeting the Vulkan RT profile and **>= 8 GB** dedicated or unified high-bandwidth GPU memory budget. |
| **License** | **Apache-2.0** | See [LICENSE](./LICENSE). Every source file carries `SPDX-License-Identifier: Apache-2.0`. |

---

## 2. Design Pillars

1. **Ray tracing is the sole lighting truth** (§10).
2. **End-to-end GPU-driven, asynchronous execution** through a declarative multi-queue Render Graph (§8, §9).
3. **Native HDR & wide-gamut color** in a linear Rec.2020 working space (§11).
4. **Decoupled upscaling, frame generation and UI composition** with zero UI ghosting and low input-to-photon latency (§12, §13).
5. **First-class text & UI** in engine v1; **pure 2D & HD-2D** as engine v2 scope whose guardrails already bind v1 design (§14).
6. **Deterministic, data-oriented simulation** that can be snapshotted, rolled back and replayed (§4, §6, §15, §19).
7. **Agent-native control plane**: a transactional MCP interface with HDR-aware, geometric perception so LLMs can build and inspect scenes without GUI automation (§21).
8. **High verifiability**: static analysis, sanitizers, headless validation-layer testing, deterministic replay and perceptual image regression from day one (§22).

---

## 3. Explicit Non-Goals

- **No Support for Pre-RT Legacy GPUs or Low-End Mobile TBDR Architectures**  
  Hardware lacking ray-tracing acceleration is out of scope. Should broader hardware compatibility ever be required in the future, it will be implemented strictly via simplified SDF or software-BVH fallbacks under unified ray-tracing semantics—never by reintroducing legacy rasterized lighting approximations.

- **No Upfront Multi-Backend Co-Development**  
  DirectX 12 and Metal backends will not be hand-written in early milestones, and OpenGL is permanently excluded.

- **No Legacy Resource Binding, RenderPasses, or Fragmented Shaders**  
  Frequent legacy `VkDescriptorSet` switching (superseded by bindless descriptor indexing and `BufferDeviceAddress`), legacy `VkRenderPass`/`VkFramebuffer` objects (superseded by `VK_KHR_dynamic_rendering`), and parallel multi-language GLSL/HLSL shader maintenance are strictly unsupported.

- **No Networked Multiplayer in Early Milestones**  
  Determinism (§4) and snapshot/rollback (§21) keep a rollback-netcode path open, but no network transport, replication or lobby code is written until a milestone requires it.

- **No Second Way to Change Content in the Editor**  
  The editor (Phase 12, docs/rfc/0006-editor.md) is a program in `apps/` over the same schema, text sources, cooker and transactions that agents use. It adds no private scene format, no edits that bypass them, and nothing to shipping builds. Everything it makes stays readable, diffable text that can be written without it.

---

## 4. Spatial, Mathematical, Photometric & Determinism Conventions

Standardizing spatial and physical conventions upfront prevents coordinate-axis hallucinations during LLM scene authoring and eliminates ad-hoc conversion bugs across 3D assets, 2D layers, and shaders.

| Domain | Mandate | Rationale |
| :--- | :--- | :--- |
| **3D World Space** | **Right-Handed, `+Y` Up, `-Z` Forward, `+X` Right** | Matches **glTF 2.0** natively and aligns with standard mathematical and LLM spatial priors—zero axis-flip ambiguity on asset import. |
| **Clip Space & Depth** | **Infinite Reverse-Z (`1.0` Near -> `0.0` Far)**, `D32_SFLOAT` | Projection matrix incorporates Vulkan NDC `+Y`-down flip internally; IEEE-754 mantissa distribution eliminates far-plane Z-fighting and improves ray/reprojection precision. Orthographic views use a finite reverse-Z range, because their depth is linear in the distance. |
| **2D World Space** | **Right-Handed Cartesian (`+X` Right, `+Y` Up)** | Used for dedicated 2D physics and pure-2D gameplay with configurable `PixelsPerUnit (PPU)` / meter scaling, orthogonal to 3D perspective. |
| **Screen / UI Space** | **Top-Left Origin `(0, 0)`, `+X` Right, `+Y` Down** | Pixel-aligned physical/logical DPI coordinates for crisp Quad Batcher and MSDF glyph placement. |
| **Spatial & Angular Units** | **SI Meters (`1.0 = 1 m`)**, **Radians** (internal) | Degrees are accepted in human/MCP authoring schemas and normalized to radians at ingestion; rotations are stored internally as unit **Quaternions (`x, y, z, w`)**. |
| **Large-World Precision** | **CPU `double`, GPU camera-relative `float32`** | See §6.3. |
| **Photometric Units** | **`cd`** (Point/Spot intensity, stored), **`lx`** (Directional), **`cd/m²` / nits** (Emissive & Display) | Matches glTF `KHR_lights_punctual` storage natively. Luminous power (`lm`) is accepted in human/MCP authoring schemas and converted at ingestion: point `cd = lm / 4π`; spot `cd = lm / (2π · (1 − cos θ_outer))` (full power assigned to the outer cone; the inner cone only shapes falloff). glTF emissive maps to luminance as `nits = emissiveFactor × emissiveStrength × 1 cd/m²` per unit (i.e., glTF values are interpreted as nits), so an emissive strength of `203` matches paper white. Grounds ray-traced energy conservation, camera exposure (`EV100`), and HDR display calibration in physical photometry. |
| **Simulation Determinism** | **Fixed-step; bit-exact replay within the same binary, OS, and ISA** | Cross-compiler / cross-platform bit-exactness is *not* promised. Simulation code forbids `-ffast-math` / `/fp:fast`, compiles with FP contraction disabled (`-ffp-contract=off`, `/fp:precise`), and draws randomness only from the seeded deterministic PRNG. MCP command logs and rollback rely on this contract. GPU work is never part of the deterministic state (§15). |

---

## 5. Module Layering & Dependency Rules

Dependencies flow strictly **top-to-bottom** (acyclic). Upper layers may depend on lower layers; reverse dependencies, circular includes, and raw Vulkan symbol leakage outside `rhi` are enforced build failures.

```mermaid
flowchart TD
    L5["Layer 5: kagami::agent_mcp (MCP Server, Frame-Boundary Transactions, Semantic Layout, Perception & CI Harness)"]
    L4["Layer 4: kagami::runtime (Data-Oriented Scene/ECS, Deterministic 3D/2D Simulation, Scripting, Action Input, Asset Streaming)"]
    L3["Layer 3: kagami::renderer & kagami::render_2d (VisBuffer, RT Lighting, Denoise/Upscale/FG, HDR DRT, HD-2D, GPU Simulation Passes, Quad Batcher)"]
    L2["Layer 2: kagami::render_graph (Multi-Queue Pass Graph, Barrier Derivation, Transient Aliasing)"]
    L1["Layer 1: kagami::rhi (Vulkan 1.4 Backend) | kagami::physics (Tier 1 Jolt/Box2D) | kagami::animation (ozz Pose Evaluation) | kagami::audio (Audio Thread, Steam Audio DSP) | kagami::navigation (Recast/Detour Navmeshes)"]
    L0["Layer 0: kagami::core, kagami::platform & kagami::shader_lib (Arenas, Handles, Job System, Math/Color, Win32/Wayland/HID, Header-Only Slang ABI Structs)"]

    L5 --> L4
    L5 --> L3
    L4 --> L3
    L3 --> L2
    L2 --> L1
    L1 --> L0
```

- **Hard RHI Encapsulation Boundary**: `<vulkan/vulkan.h>` and vendor SDK headers (Streamline, FidelityFX, XeSS) are strictly confined to private implementation units inside `kagami::rhi` and dedicated backend adapters. Public headers expose only strongly typed `Handle<T>` values and plain-old-data (`POD`) descriptors.
- **Same-Layer Dependencies**: Forbidden by default. The only permitted same-layer edges are `platform -> core` and `shader_lib -> core`.
  - Layer 1 siblings (`rhi`, `physics`, `animation`, `audio`, `navigation`) never depend on each other; `runtime` (L4) wires them together.
  - `renderer` depends on `rhi` but not on `physics` / `animation` / `audio` / `navigation`. GPU-side work of those domains (Tier 2 simulation, skinning, acoustic rays) is implemented as Render Graph passes in `renderer`; data crosses between them only as POD types defined in `shader_lib`, moved by `runtime`.
  - `shader_lib` sits in Layer 0 (header-only, no Vulkan, no platform) so that `rhi` can `static_assert` GPU-written layouts (e.g., TLAS instance records, indirect commands) against the Vulkan structs inside its private translation units.
  - `renderer` and `render_2d` are siblings and must not include each other; types they share move down to `shader_lib` or `render_graph`. Frame assembly that wires both into one graph lives in `runtime` or `apps/`.
- **Enforcement**: Each module is a separate CMake target whose `target_link_libraries` lists only permitted lower-layer targets; include-boundary violations are caught by a CI check, not by review alone.
- **Shared C++/Slang Memory Layout**: GPU-visible structs live in `kagami::shader_lib` and use **`scalar` layout only** (`scalarBlockLayout`, Core 1.2). `std430` is *not* equivalent (e.g., `float3` aligns to 16 bytes under `std430` and 4 under `scalar`) and is never used for shared structs. Slang is always invoked with `-fvk-use-scalar-layout` and an explicit `-matrix-layout-row-major` / `-matrix-layout-column-major` flag; C++ `static_assert`s on `sizeof`, `alignof` and `offsetof` are cross-checked against Slang reflection in tests, covering `float3` after `float`, `float3` array stride, nested structs and matrices.

---

## 6. Frame, Threading & Time Model

### 6.1 Pipelined Frames
- Simulation of frame `N+1` overlaps GPU submission of frame `N`; at most one frame of CPU lead, bounded by low-latency pacing markers (§12). Two frames in flight is the baseline from the first RHI milestone; resource destruction is deferred until the timeline semaphore proves the GPU no longer uses it (never `vkDeviceWaitIdle` in the frame loop).
- Frame boundaries are the only points where simulation state is published to the renderer and where MCP transactions commit (§21).

### 6.2 Fixed-Step Simulation & Render Interpolation
- Gameplay ticks at a fixed rate (default `60 Hz`, configurable to `120 Hz`). The renderer interpolates published transforms by the sub-step fraction, so display refresh, VRR and frame generation never alter simulation results.

### 6.3 Large-World Coordinates
- CPU-side world positions are `double` (physics built with Jolt `JPH_DOUBLE_PRECISION`). The GPU never sees absolute positions: per-frame **camera-relative** `float32` positions are produced at upload, and TLAS instance transforms are rebased to the same origin.
- Previous-frame transforms used for motion vectors are rebased with the *current* origin to avoid motion-vector spikes on origin shifts.
- 2D worlds (Box2D, `float32`) use explicit origin shifting for large maps.

### 6.4 Single Job System
- All CPU parallelism (simulation, physics, animation, asset decode, command recording) runs on the `core` job system. Third-party job interfaces (e.g., Jolt's `JobSystem`) are adapted onto it; no library may spawn its own worker pool.
- Exceptions: the real-time audio thread (§17), OS I/O completion threads (§20), GPU driver threads, and presentation/pacing threads created internally by optional vendor frame-generation adapters (§12). None of them block on jobs.

---

# Part II — Rendering

## 7. RHI (Rendering Hardware Interface)

### 7.1 Scope
- Implement only the Vulkan backend upfront without speculative cross-API boilerplate. Encapsulate all graphics API primitives behind strongly typed generational handles and POD descriptor structs, preserving a clean seam for future DirectX 12 or Metal backends if needed.
- Device selection validates the full §1 capability profile at startup and refuses to run (with a precise missing-feature report) rather than silently degrading.

### 7.2 Queues
- Logical queues `graphics`, `async_compute` and `transfer` map onto physical queue families with fallbacks: `async_compute` → a dedicated compute family, else the graphics family; `transfer` → a dedicated transfer-only family, else a compute family, else graphics. Mesa RADV exposes no transfer-only family by default (graphics+compute+transfer ×1, compute+transfer ×4), so on the development machine `transfer` runs on a compute-family queue.
- GPU timestamp pools are reset on the host (`hostQueryReset`), never with `vkCmdResetQueryPool` on a transfer queue; queues with `timestampValidBits == 0` are not timed. Cross-queue timelines use `VK_KHR_calibrated_timestamps` when available.

### 7.3 Bindless Resource Model
- One global bindless descriptor set built on core descriptor indexing (update-after-bind, partially bound), bound once per command buffer. Buffers are accessed through `BufferDeviceAddress`; textures and samplers through bindless indices carried in `shader_lib` structs.
- `VK_EXT_descriptor_buffer` / `VK_EXT_descriptor_heap` are evaluated later behind the same handle API; no second binding model is maintained in parallel.

### 7.4 Memory & Residency
- GPU memory is suballocated (Vulkan Memory Allocator) with per-category budgets (geometry, textures, acceleration structures, transient render targets, streaming staging) sized for the 8 GB baseline and reported through `VK_EXT_memory_budget` when available.
- Transient render targets are aliased by the Render Graph (§8); streaming eviction is driven by budget pressure (§20).

### 7.5 Pipelines & Shader Compilation
- Slang compiles offline at build time to SPIR-V; runtime never invokes the compiler except for developer hot-reload.
- Pipelines are created asynchronously on the job system and persisted via `VkPipelineCache`; a missing pipeline delays that pass's work, never the frame (no draw-time compilation hitches).

### 7.6 GPU Crash Diagnosis
- `VK_KHR_device_fault` / `VK_EXT_device_fault` plus per-pass breadcrumb markers; on `VK_ERROR_DEVICE_LOST`, dump the last completed pass, in-flight passes and fault info before exit.

---

## 8. Render Graph & Multi-Queue Scheduling

### 8.1 Declarative Graph
- Passes declare resource reads/writes and queue affinity; the graph derives `synchronization2` barriers, image layouts, queue-family ownership transfers and timeline-semaphore waits. Hand-written barriers outside the graph are forbidden.
- Transient resources are aliased by lifetime; dead passes (no consumer reaching presentation or a readback) are culled automatically.

### 8.2 Contention-Aware Async Compute
- **Pitfall**: Running heavy ray-tracing compute passes concurrently alongside heavy compute denoisers on `Async Compute` frequently increases total frame time due to VALU register file, L2 cache, and memory-bandwidth thrashing.
- **Mandate**: Use the `Async Compute` and `Transfer (DMA)` queues primarily to overlap complementary workloads—specifically pairing **`BLAS` vertex skinning/refits, `TLAS` builds, Tier 2 simulation and asynchronous asset uploads** against rasterized primary visibility, post-processing, or 2D/UI passes—validated via GPU hardware timestamps. Queue assignment is a per-pass tunable, never hard-coded.

---

## 9. Geometry & Visibility

### 9.1 Mesh-Shaded Visibility Buffer
- **Mesh shading is baseline** (`VK_EXT_mesh_shader`, available on all baseline vendors): the Visibility Buffer rasterizes meshlets through task/mesh shaders with per-cluster frustum, backface-cone and two-phase Hi-Z occlusion culling, writing `(InstanceID, ClusterID, TriangleID)`, Reverse-Z depth, motion vectors and the reactive mask.
- Material shading is deferred to a compute resolve over the Visibility Buffer.

### 9.2 View-Space Culling vs. World-Space `TLAS` Residency
- **Pitfall**: Applying camera frustum or occlusion culling to `TLAS` instances deletes off-screen and behind-camera emitters, walls, and shadow casters—causing lights to leak through missing ceilings and reflections/shadows to pop wildly as the camera rotates.
- **Mandate**: Restrict frustum and Hi-Z occlusion culling strictly to the primary **Visibility Buffer** rasterization draw stream. Manage `TLAS` residency in world space around the camera using concentric distance tiers, solid-angle importance thresholds, and simplified `BLAS` LODs.

### 9.3 Raster / RT Geometry Mismatch
- Rasterized cluster LOD and ray-traced BLAS LOD differ; RT passes must use robust ray-origin offsetting and must not rely on bit-identical surfaces.

### 9.4 RDNA 2 Traversal Baseline: Favor Inline `RayQuery`
- **Pitfall**: AMD RDNA 2 accelerates bounding-box/triangle intersections inside texture processors without dedicated BVH traversal state machines or Shader Execution Reordering (SER). Deeply recursive `VK_KHR_ray_tracing_pipeline` calls, heavy Shader Binding Table (SBT) indirection, and divergent Any-Hit shaders suffer severe occupancy cliffs on RDNA 2.
- **Mandate**: Resolve primary camera rays via the Visibility Buffer, and implement direct/indirect lighting primarily via compute-dispatched **inline `RayQuery`** and wavefront shading/ReSTIR passes. Reserve `VK_KHR_ray_tracing_pipeline` only where benchmarked superior across all three baseline vendors.

---

## 10. Ray-Traced Lighting & Materials

### 10.1 Ray Tracing as the Sole Lighting Truth
- Completely eliminate Cascaded Shadow Maps (CSM), offline baked lightmaps, reflection probes, and screen-space approximations (SSAO, SSR). Drive all direct lighting, global illumination, reflections, and specular occlusion through hardware ray tracing.
- *Scope*: the ban targets **lighting and visibility approximations** that are offline-baked or raster-captured. It does **not** forbid (a) world-space radiance/irradiance caches that are populated and updated by ray tracing at runtime (e.g., hash-grid radiance caches, RT-updated probe volumes), nor (b) image-space post-processing that is not a lighting estimate (temporal accumulation, bloom, depth of field / tilt-shift, motion blur, exposure).
- *Stylized shading* (RFC 0003): non-photorealistic shading of ray-traced lighting (toon ramps, rims, outlines) is allowed, provided it does not replace ray-traced visibility, does not enter the physical reference path, and keeps the unbiased verification exit of §10.4.
- *Editor solid view* (RFC 0006 §3.8): the editor may show surfaces with a fixed light at the camera and without tracing rays, as a tool for placing things. It is no estimate of lighting: it has no shadows, occlusion or bounce light, only the user selects it, and nothing falls back to it. Games, captures, the reference path and shipping builds never use it. Ray-tracing hardware stays required (§3).

### 10.2 Lighting Techniques
- **Direct**: ReSTIR DI over punctual, directional, emissive-mesh, and sky/environment lights, with **IES photometric profiles** and texture projection (gobos).
- **Atmosphere & Participating Media**: physical Rayleigh + Mie sky and aerial perspective; quality-gated Froxel volumetric fog / god rays integrated with ray-traced visibility.
- **Indirect**: RT diffuse/specular GI (ReSTIR GI or path-traced bounces) accelerated by a world-space radiance cache, plus RT specular reflections.
- **Refraction, Total Internal Reflection (TIR) & Volume Absorption**: transmissive dielectric surfaces (`KHR_materials_transmission`, `KHR_materials_ior`, `KHR_materials_volume`, optional `KHR_materials_dispersion`) are evaluated via bounded multi-bounce inline `RayQuery` with explicit TIR branches when `sin(θ) > n2/n1` and Beer-Lambert volume attenuation.
- **No Double-Darkened Ambient Occlusion**: diffuse GI already accounts for hemispherical occlusion. Never multiply standalone RT-AO on top of diffuse GI; restrict short-range ray-traced occlusion strictly to specular occlusion (bent normals / cone aperture) and denoiser guiding.

### 10.3 Materials
- Baseline BRDF follows glTF 2.0 metallic-roughness plus `KHR_materials_specular`, `KHR_materials_clearcoat`, `KHR_materials_sheen`, `KHR_materials_anisotropy`, `KHR_materials_iridescence`, thin-walled translucency (foliage/fabric backlighting), and the transmission/IOR/volume extensions above; quality-gated Subsurface Scattering (SSS) and ray-visible decals are supported where enabled. Acoustic properties (§17) live next to visual properties in the same material record.
- Material evaluation is Slang modules selected by material ID in the Visibility Buffer resolve—no per-material pipeline permutation explosion.

### 10.4 Denoising
- **Upstream signal contract**: Stage 4 outputs demodulated opaque diffuse and specular signals alongside hit distances and standard guide buffers (diffuse albedo, specular albedo, normals, roughness, Reverse-Z depth, motion vectors, `HistoryResetMask`, `ReactiveMask`), followed by remodulation after opaque denoising. Demodulation divides diffuse by `max((1 − metallic) · baseColor, ε)` and specular by `max(preintegrated_BRDF_DFG, ε)` (reusing the exact same clamped factors on remodulation to avoid NaN/Inf on metals); emissive, sky/miss, and near-mirror (`roughness ≈ 0`) pixels bypass spatial blur. This contract feeds both the engine baseline denoiser and optional vendor adapters (e.g., DLSS Ray Reconstruction, §12) without upstream rework, while keeping an unbiased `1/N` convergence bypass for verification and MCP `accumulate_frames` captures (§21.2).
- The always-available baseline denoiser is engine-owned Slang (split-signal spatiotemporal: firefly suppression, fast-history/antilag temporal accumulation using roughness-blended surface vs. virtual motion vectors with hit-distance/normal consistency fallback for specular, `HistoryResetMask` resets, and hit-distance/roughness-guided multi-scale spatial filtering). Third-party HLSL denoisers may be compiled through Slang only as approved vendored code, never forked into engine shaders.

---

## 11. Color, HDR & Display

### 11.1 Working Space & Gamut Conversion
- Linear **Rec.2020** working space end to end.
- **Explicit Gamut Conversion (`Rec.709 -> Rec.2020`)**: Standard glTF textures, 2D sprites, and UI assets are authored with **sRGB / Rec.709 primaries**. Hardware `VK_FORMAT_*_SRGB` samplers only linearize the transfer curve (EOTF) without converting color primaries. **Mandate**: Apply an explicit `Rec.709 -> Rec.2020` 3×3 primary conversion matrix. For 8-bit / block-compressed (`BCn`) color textures, convert at **shader ingest** after sampling (Rec.709 content occupies a smaller region of Rec.2020, so baking the conversion into 8-bit texels wastes code values and amplifies banding/compression error); cook-time conversion is acceptable only for ≥16-bit float sources. Never apply the matrix to non-color data (normals, roughness/metalness, masks, motion vectors).

### 11.2 Display Rendering Transform
- **ACES 2.0 vs. AgX in HDR**: Standard AgX is an SDR `[0, 1]` transform that clips HDR highlights unless extended with a custom open-domain parametric shoulder, whereas **ACES 2.0** provides calibrated PQ Output Transforms parameterized by peak luminance. **Mandate**: Use ACES 2.0 as the reference HDR/SDR DRT, offering AgX (and parameterized AgX-HDR) as selectable artistic looks. The ACES 2.0 Output Transform takes ACES2065-1 (AP0, ACES white ≈ D60) as input: the working-space `Rec.2020 (D65) -> AP0` conversion uses the Bradford-adapted matrix published with ACES, paired with the Output Transform's D65 display white. ACES 2.0 code is derived only from the ASWF `aces-core` repository under Apache-2.0 (relicensed 2025-09); older Academy-licensed snapshots and community ports of them are not used.

### 11.3 HDR Swapchain & Calibration
- Vulkan HDR swapchains (`HDR10 ST.2084 PQ` and `scRGB`) with graceful SDR fallback and independent `PaperWhiteNits` scaling for 2D/UI (default `203 cd/m²` per ITU-R BT.2408).
- **Display peak-luminance query vs. outbound metadata**: `VK_EXT_hdr_metadata` is outbound only (signaling mastered content luminance to the display; Vulkan exposes no display-capability or EDID readback). Display peak luminance is queried in `platform` — via `wp-color-management-v1` preferred image descriptions on Linux/Wayland and `IDXGIOutput6::GetDesc1` on Windows — and fed into the DRT and `VK_EXT_hdr_metadata`.
- On Linux, HDR presentation depends on the compositor implementing `wp-color-management-v1` and the driver WSI exposing HDR color spaces; absence of either falls back to SDR.

---

## 12. Upscaling, Frame Generation & Latency

- Architecturally separate `HUDless` 3D scene color, per-pixel motion vectors, depth/denoiser guide buffers, and native-resolution 2D/UI composition targets (`UIColorAndAlpha`), guaranteeing zero UI ghosting when integrating **DLSS**, **FSR**, and **XeSS** super-resolution and frame generation, plus vendor low-latency pacing (**Reflex / `VK_NV_low_latency2`**, **Anti-Lag 2 / `VK_AMD_anti_lag`**).
- **Engine-owned baseline**: a Slang temporal upscaler (TAAU) is always available, so internal-resolution rendering works with no vendor SDK present.
- Vendor adapters live in private translation units inside `engine/rhi/src/` (the only place Vulkan handles exist) behind narrow POD interfaces on `kagami::rhi`; `renderer` drives them through those interfaces.
- Every vendor integration is an **optional, runtime capability-gated adapter**: availability differs per OS, driver, and SDK release on Vulkan (some features ship DX12-only or Windows-only), so the engine must build, run, and pass all tests with none of them present, and per-platform support must be verified against the SDK version actually pinned.
- Verified status (2026-12, re-check on every SDK bump): XeSS SDK 3.0.2 ships Vulkan headers for **XeSS-SR only**; **XeSS-FG and XeLL are D3D12-only** and therefore out of scope for this Vulkan-only engine until Intel ships a Vulkan API. `VK_AMD_anti_lag` is exposed by AMD's Windows driver and, on Linux, by RADV since Mesa 26.3 (its earlier implicit layer was removed); the engine codes against the extension only, never against a specific implementation.
- Per-OS availability on Vulkan (re-verify at each pin): **Linux and Windows** — FSR-SR (FidelityFX SDK), `VK_AMD_anti_lag`, `VK_NV_low_latency2`, DLSS-SR / Ray Reconstruction via the NVIDIA NGX SDK. **Windows** — FSR-FG (FidelityFX Vulkan swapchain proxy; Linux/Wayland support unverified until tested), XeSS-SR (SDK 3.0.2 ships Windows DLLs only), DLSS-FG via Streamline (Linux availability unverified).

---

## 13. Canonical Frame Pipeline

```mermaid
flowchart TD
    Sim["1. Frame Boundary: Fixed-Step Simulation & Transactional MCP Commit"]
    Upload["2a. GPU Scene Update: DMA Streaming of Instance / Geometry / Material Buffers"]
    Deform["2b. Async Compute: GPU Skinning & Tier 2 Vertex Simulation"]
    AS["2c. Async Compute: BLAS Refit & TLAS Build"]
    Vis["3. Primary Visibility (Internal Res): Mesh-Shaded Culling -> Visibility Buffer (Opaque + Alpha-Cutout) + Reverse-Z Depth + Motion Vectors + HistoryResetMask"]
    RT["4. Opaque RT Lighting (Linear Rec.2020): Direct (ReSTIR + Sky) + Diffuse/Specular GI + Reflections -> Demodulated Signals + Guide Buffers"]
    Denoise["5a. Opaque Spatiotemporal Denoise & Remodulate + Forward Translucent & 3D Particles Composite -> Internal Linear Rec.2020 + ReactiveMask"]
    Upscale["5b. Super-Resolution (TAAU / DLSS / FSR / XeSS-SR; DLSS-RR fuses 5a+5b -> Native Res Linear Rec.2020)"]
    DRT["6. Linear Post-Processing (Auto-Exposure, Bloom, DoF, Motion Blur) + DRT (ACES 2.0 / AgX) -> HUDlessColor (Display-Referred Linear, Target: PQ / scRGB / SDR)"]
    UI["7. Decoupled Native-Res 2D & UI Pass -> UIColorAndAlpha (Quad Batcher + MSDF, Paper-White Scaled)"]
    FG["8. Linear-Light UI Composite + Output Encode, Frame Generation & Low-Latency Pacing (VK_NV_low_latency2 / VK_AMD_anti_lag) -> Swapchain Present"]

    Sim --> Upload
    Sim --> UI
    Upload --> Deform
    Upload --> AS
    Upload --> Vis
    Deform --> Vis
    Deform --> AS
    AS --> RT
    Vis --> RT
    RT --> Denoise
    Vis --> Denoise
    Denoise --> Upscale
    Vis --> Upscale
    Upscale --> DRT
    DRT --> FG
    UI --> FG
    Vis --> FG
```

### Pipeline Invariants
1. **Resolution Split**: Stages `3`, `4`, and `5a` execute at dynamic/internal render resolution; Stage `5b` upscales to native presentation resolution; Stages `6`, `7`, and `8` operate strictly at native presentation resolution.
2. **`HUDless` vs. `UI` Separation**: Stage `6` outputs `HUDlessColor` without any 2D overlays. Stage `7` renders into an independent alpha-premultiplied `UIColorAndAlpha` target scaled by `PaperWhiteNits` so Stage `8` can interpolate frames without warping HUD/text elements.
3. **Pure-2D Dead-Pass Culling**: When running pure-2D gameplay with no active 3D viewport, the Render Graph automatically culls Stages `2`–`6` and the frame-generation part of Stage `8`, routing Stage `7` through output encode, low-latency pacing, and swapchain presentation at native refresh rate.
4. **Linear-Light Composition**: `HUDlessColor` is display-referred **linear** light; `PaperWhiteNits` scaling and premultiplied-alpha blending of `UIColorAndAlpha` happen in linear light, followed by exactly one output encoding (`PQ` / `scRGB` / `sRGB`) in Stage `8`. Blending UI directly onto PQ- or sRGB-encoded values is forbidden. Where a vendor FG contract requires `HUDless` input in the swapchain encoding, the adapter receives an encoded copy.
5. **Async Overlap**: Stage `2b` (skinning & Tier 2 vertex generation) completes before Stage `3` (`VisBuffer`) and feeds Stage `2c`; Stage `2c` (`BLAS` refit & `TLAS` build) feeds only Stage `4` and overlaps Stage `3` on the async compute queue (§8.2).
6. **Translucent 3D, Refractive Media, Particles & Mask Split**: Alpha-blended 3D surfaces, refractive/transmissive dielectric surfaces (bounded multi-bounce inline `RayQuery` reflection, refraction, TIR, and Beer-Lambert absorption), and 3D particles render into a dedicated translucent buffer (depth-tested against Stage `3` Reverse-Z depth, lit via the RT radiance cache / inline `RayQuery`) and composite **after** opaque denoising & remodulation and **before** Stage `5b` super-resolution — never into Stage `4`'s demodulated opaque buffers. Mask semantics are strictly separated: **`HistoryResetMask`** (e.g., HD-2D flipbook frame swaps) resets both denoiser and upscaler temporal history; **`ReactiveMask`** (translucency/particle coverage) guides Stage `5b` temporal upscaling only and never resets opaque denoiser history. On DLSS Ray Reconstruction (where `5a` and `5b` are fused), translucents follow the RR transparency/reactive contract. Optional non-lighting linear post-processing (§10.1: auto-exposure, bloom, physical lens glare/flare, vignette, DoF/tilt-shift, motion blur) runs at native resolution in linear `Rec.2020` at the start of Stage `6`, strictly before DRT and Stage `7`/`8` UI.

---

## 14. 2D, HD-2D, Text & UI

> **Scope (2026-12-15)**: engine v1 delivers §14.3–14.4 (text and UI) in Phase 8. §14.1 pure 2D, §14.2 HD-2D and Box2D (§15) are deferred to engine v2 (docs/roadmap.md). Their guardrails stay binding: v1 rendering, data and replay design must not preclude them.

### 14.1 Pure 2D
- Pure 2D content and UI render at pixel-aligned native output resolution *after* 3D denoising and upscaling via a dedicated Quad Batcher and bindless texture atlases, with a dedicated 2D physics and coordinate model (§4, §15).

### 14.2 HD-2D Ray-Tracing & Temporal Stability Guardrails
- HD-2D sprites are first-class participants in ray-traced lighting with accurate motion vectors.
- **Flipbook Discontinuity vs. Temporal History**: Smoothly moving 3D sprite quads generate continuous geometric motion vectors, whereas discrete 8–12 FPS pixel-art flipbook animations mutate texels instantaneously. Without intervention, temporal denoisers and DLSS/FSR/XeSS smear pixel art across frame swaps. **Mandate**: Emit per-pixel **Temporal Reactive / History-Reset Masks** whenever a sprite switches flipbook frames.
- **Grazing-Angle Billboard Shadow Degeneracy**: Camera-facing sprite billboards illuminated from ~90° side angles cast 1-pixel-thin line shadows under true ray tracing. **Mandate**: Decouple visual camera billboarding from ray-traced shadow casting using light-oriented shadow proxy cards or dual-card/custom intersection geometry.
- **Alpha-Cutout BVH Overhead**: Large transparent quad margins trigger excessive Any-Hit evaluations during BLAS traversal. **Mandate**: Automatically generate tight polygonal sprite hulls during offline asset cooking so opaque/cutout bounds hug non-transparent texels.

### 14.3 Text & Localization
- HarfBuzz shaping (HarfBuzz does not implement the Unicode BiDi algorithm, so BiDi comes from SheenBidi), font fallback chains; glyph outlines from HarfBuzz `hb-draw` feed msdfgen core, with no FreeType dependency; MSDF glyphs generated **on demand** into a dynamic atlas (static atlases do not scale to CJK).
- IME composition via `text-input-v3` (Wayland) and IMM/TSF (Windows), surfaced through `platform`.

### 14.4 UI
- Game UI, developer debug overlays and the editor share one retained, data-driven layer over `render_2d`. No second GUI library is added. Debug overlays and the editor are stripped from shipping Release builds.
- Dear ImGui remains only for the existing debug overlay, under the same stripping rule, until Phase 12 (ED0b) replaces that overlay and removes it.

---

# Part III — Simulation & Runtime

## 15. Physics (Dual-Track)

| Tier | Domain & Library | Scope | Contract |
| :--- | :--- | :--- | :--- |
| **Tier 1 — Gameplay Truth** | CPU, `core` job system. 3D: **Jolt Physics** (`JPH_DOUBLE_PRECISION`, `JPH_CROSS_PLATFORM_DETERMINISTIC`). 2D: **Box2D v3**. | Character controllers, gameplay rigid bodies, vehicles, triggers, ray/shape queries, MCP spatial-constraint validation. | Fixed step, deterministic under §4. Part of MCP snapshots/rollback. The **only** physics that may influence gameplay state. |
| **Tier 2 — Cosmetic Mass Simulation** | GPU async compute, pure Slang compute passes in the Render Graph (cross-vendor; no CUDA/HIP). | Debris, cloth, ropes, soft bodies, granular/fluid (MLS-MPM). | **Never influences gameplay.** Not bit-reproducible across vendors, so excluded from rollback: after a rollback, Tier 2 state is reset/reseeded. Writes vertex/instance buffers in place, feeding VisBuffer, motion vectors and BLAS refit without CPU round-trips. |

- **No synchronous readback**: Tier 2 results never stall a frame. Non-gameplay CPU consumers (audio, MCP perception, telemetry) may read small summaries via **asynchronous readback** with 1–3 frames of latency.
- **Tier 2 collision sources**: (1) a GPU mirror of Tier 1 collider shapes, so debris and cloth react to exactly what characters stand on; (2) a sparse world-space SDF built from cooked collision meshes for contact depth/normals. Inline `RayQuery` against the render TLAS is permitted only as a supplementary near-camera query: TLAS geometry is residency-tiered and LOD-simplified (§9.2), rays give no penetration depth, and the TLAS of the current frame is concurrently rebuilt on async compute.
- **Solver**: Tier 2 starts with **AVBD** (Augmented Vertex Block Descent, SIGGRAPH 2025) for rigid/soft/cloth constraints and **MLS-MPM** for continua. Both are research-grade; each lands behind a benchmark (GPU timestamps on all three baseline vendors) before becoming default.

---

## 16. Animation & Skinning

- CPU pose evaluation with **ozz-animation** (sampling, blending, IK) on the job system; poses are part of snapshots.
- GPU skinning runs **once per frame** on async compute and writes current + previous positions consumed by the VisBuffer, motion vectors and BLAS refit alike — no separate skinning paths per consumer.
- Physics-driven characters (active ragdoll / PD control) and motion matching are gameplay features layered on Tier 1, added when a milestone needs them.

---

## 17. Audio

- **Output & mixing**: dedicated real-time audio thread (no allocation, no locks, no job-system waits) via `platform` backends (PipeWire runtime-loaded via `dlopen` with ALSA fallback on Linux so graphics-only targets need not link PipeWire; WASAPI on Windows; plus a headless null/capture backend for CI). HRTF spatialization and convolution reverb via **Steam Audio** DSP (DSP only, built without FFTW, Intel IPP, or Steam Audio's built-in ray tracers).
- **Ray-traced acoustics**: a low-budget Slang `RayQuery` pass against the TLAS computes per-source occlusion, transmission and early-reflection parameters using **acoustic material** properties stored next to visual materials (§10.3); results reach the audio thread through asynchronous readback (1–3 frames latency, smoothed). Opening doors or destroyed walls therefore change the sound field without a separate acoustic geometry pipeline.

---

## 18. Input

- Action-mapped, frame-stamped input: raw device events are timestamped in `platform`, mapped to actions in `runtime`, and consumed by the fixed-step simulation tick they belong to; recorded input streams drive deterministic replay (§22).
- Out-of-the-box hot-plugging for major controllers (Xbox, DualSense, etc.), automatic glyph switching between keyboard/mouse and gamepads, configurable deadzones and response curves, and interfaces for haptics, adaptive triggers and gyroscopes added when a milestone needs them.

---

## 19. Scene Data, Schema & Scripting

### 19.1 ECS Storage
- Archetype-chunked SoA components, generational entity IDs, explicit system scheduling with declared read/write sets so the job system can run systems in parallel deterministically.

### 19.2 Single Schema Source
- Component and resource types are declared once in a schema consumed by a generator in `tools/`, which emits C++ structs, reflection tables, the binary serializer, the **JSON Schema used by MCP tools**, and — for GPU-visible types — the `shader_lib` C++/Slang mirrors. Hand-written duplicates of generated types are forbidden.

### 19.3 Formats
- Source scenes/prefabs are text JSON validated against the generated schema (diffable, LLM-authorable, explicit schema version + migrations); runtime loads cooked binary only.

### 19.4 Gameplay Logic & Scripting
- Engine systems are C++. Game and agent-authored logic runs in sandboxed **Luau** (typed, no filesystem/network access, per-script instruction budget), hosted inside `runtime`.
- Luau has no VM-state snapshot facility, so scripts are **stateless per-tick handlers**: all persistent script state lives in schema-declared ECS components and is therefore covered by snapshots/rollback. Randomness comes only from the `core` PRNG; wall-clock APIs are removed; iteration over unordered tables must not affect state. Budget overruns and Luau errors unwind only inside the Luau host adapter and surface as `kagami::Error`.
- Script hot-reload occurs only at frame boundaries.

---

## 20. Assets & Streaming

- **Ingest**: glTF 2.0 (+ KHR material/light extensions) and sprite sheets into the offline cooker in `tools/`. The cooker performs meshlet generation (**meshoptimizer**), cluster LOD, BLAS-friendly LODs, sprite hulls (§14.2), BC7/BC6H compression into KTX2, and color handling per §11.1.
- **Identity**: assets are addressed by stable GUIDs; cooked artifacts by content hash, enabling incremental cooks and cache reuse.
- **Streaming**: async file I/O (`io_uring` on Linux, `IoRing`/overlapped I/O on Windows) feeding the Transfer queue; decompression in Slang compute where the cooked format allows. GPU texture residency is driven by feedback written during VisBuffer shading, within the budgets of §7.4.
- **Hot reload**: source edits re-cook incrementally and swap at frame boundaries.

---

# Part IV — Agent & Verification

## 21. MCP Control Plane

### 21.1 Transactions
- **Frame-Boundary Transactional Rollback**: Mid-frame GPU command buffers and acceleration structures cannot be rolled back cheaply. **Mandate**: Commit or roll back all MCP scene transactions strictly at **deterministic frame boundaries** over pure CPU data snapshots/command logs, driving incremental `TLAS` and bindless buffer diffs at the start of the subsequent frame.
- Snapshots cover ECS state (including script state components), Tier 1 physics — Jolt state and Box2D v3 via `b2World_GetSnapshot` / `b2World_RestoreFromSnapshot`, so contact/warm-start data survives — and animation poses. Tier 2 and other GPU-only state is reset on rollback (§15).
- Every journaled transaction records the simulation tick index at which it committed, so replays are tick-exact.

### 21.2 Semantic Layout & Perception
- Semantic spatial layout primitives (placement relative to surfaces/objects, alignment, spacing) are validated against Tier 1 physics queries before commit.
- **HDR Blindness in Vision-Language Models**: LLMs inspect 8-bit SDR PNG/WebP captures and cannot distinguish `200 cd/m²` diffuse bounce from clipped `20,000 cd/m²` emissive blowouts in a tone-mapped image alone. **Mandate**: Pair standard MCP viewport captures with **false-color luminance/exposure AOVs**, physical nit percentile telemetry, and `(u, v) -> EntityID / MaterialID / WorldPos` `Visibility Buffer` pick queries. `WorldPos` is returned in absolute `double` meters (camera-relative GPU values are re-based on the CPU).
- **Converged perception**: before final-quality denoising exists, a capture after a commit is either stale (temporal history) or noisy (history reset). Captures therefore reset temporal history on scene/camera/light commits and accept an `accumulate_frames` parameter that pauses simulation ticks while accumulating; automated exposure checks use high percentiles (p99), never the raw maximum.
- **Tool naming**: MCP tools use underscore-separated names (`scene_describe`, `view_capture`, `view_pick`, `txn_begin`, `txn_commit`, `txn_rollback`, etc.) for MCP client compatibility; dotted aliases may be accepted on input.
- Captures are returned inline in the MCP response or written under `/tmp/kagami-*`, never into the source tree.

### 21.3 Security
- Transport defaults to `stdio` or a loopback-only socket; remote binding requires explicit configuration and authentication.
- Tools are capability-scoped (read-only perception vs. scene mutation vs. asset writes); no tool exposes a shell, arbitrary filesystem paths, or network egress.
- Every mutation is journaled with its transaction ID and is subject to per-transaction size and time budgets.

---

## 22. Observability & Verification

- **Static & dynamic analysis**: `clang-tidy`, `-Werror`, `ASan` / `UBSan` / `TSan`, and headless Vulkan Validation Layer loops — Synchronization Validation and GPU-Assisted Validation run as separate passes; the exact gates live in AGENTS.md §4.
- **Profiling**: Tracy CPU zones + GPU timestamp zones on every Render Graph pass and timed queue (§7.2). Overlap and budget claims are asserted automatically from timestamps; a Tracy capture is supporting evidence, not a gate.
- **Deterministic repro capture**: input streams + MCP command logs + initial snapshot are recordable and replayable headlessly, giving bit-exact bug reproduction of simulation state under §4.
- **Image regression & multimodal self-verification**: golden-image tests compare with a perceptual metric (FLIP) and per-test thresholds, never exact bytes. Intermediate visual phases (7a, 8, 9a, 10a) also run an automated multimodal-model (VLM) self-inspection gate on high-sample SDR + false-color/diagnostic captures to catch visual artifacts that golden-image diffs miss; human visual sign-off is consolidated at Phase 11.
- **Performance budgets**: every milestone states frame-time budgets per pass on named hardware; regressions are caught from GPU timestamps, not by eye.

---

## 23. Experimental Research Tracks (Vendor-Gated)

These features are **not** part of the baseline architecture. Each must remain optional, live behind a capability check, have a baseline fallback that is always tested, and must not introduce RHI abstractions until a concrete implementation lands (YAGNI).

| Track | Status (verified 2026-12) | Rule |
| :--- | :--- | :--- |
| **Cluster AS / Partitioned TLAS** (cluster-level fracture with incremental TLAS updates) | Vulkan: `VK_NV_cluster_acceleration_structure` / `VK_NV_partitioned_acceleration_structure` (NVIDIA only); AMD ships a different `VK_AMDX_multi_level_acceleration_structure` (RDNA 4, provisional). No KHR/EXT. | Baseline fracture rebuilds fragment BLAS through standard `VK_KHR_acceleration_structure`. Revisit when a KHR/EXT extension ships. |
| **Neural shading / neural physics proxies** (MLP cloth wrinkles, muscle, RL balance policies) | `VK_EXT_cooperative_vector` standardized in Vulkan 1.4.370; driver support is early. `VK_KHR_cooperative_matrix` is broadly available. RDNA 2 has no matrix units. | Every neural path ships with a non-neural fallback of equal correctness; inference never decides gameplay. |
| **Differentiable inverse problems for agents** | Slang auto-diff is available, but contact dynamics give discontinuous gradients and Tier 1 (Jolt) is not differentiable. | For gameplay questions ("which launch velocity hits the target"), agents use black-box optimization over forked deterministic Tier 1 snapshots. Slang auto-diff is limited to Tier 2 and material/lighting parameter fitting. |
