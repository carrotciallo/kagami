# Kagami Engine — Architecture Charter

> **Mission**: Build a cross-platform, high-performance, experimental 3D and HD-2D game engine in modern C++—architected from the ground up around hardware ray tracing as the sole lighting truth, end-to-end GPU-driven execution, and LLM/agent-native scene orchestration.

---

## 1. Technical Baseline

| Dimension | Specification | Architectural Requirements & Notes |
| :--- | :--- | :--- |
| **Core Languages** | **C++23** (Engine Runtime)<br>**Slang** (Unified Shaders) | Single-source modular shaders compiled to **SPIR-V 1.6**; eliminates preprocessor macro permutation sprawl and multi-language shader drift. |
| **Graphics Backend** | **Vulkan 1.4** + KHR Ray Tracing | Sole initial backend isolated behind a narrow RHI boundary. Requires `VK_KHR_acceleration_structure`, `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, and `VK_KHR_ray_tracing_maintenance1`. |
| **Target Platforms** | **Windows** & **Linux** | Win32 on Windows; **Wayland-first** on Linux for native HDR swapchain presentation (`wp-color-management-v1`), with X11 SDR fallback. |
| **Hardware Baseline** | **Hardware-RT GPUs (8 GB+ GPU Memory)** | Capability-gated rather than bus-gated: NVIDIA RTX (Turing+), AMD RDNA 2+, Intel Arc (Alchemist+), and modern hardware-RT APUs/SoCs (e.g., RDNA 3.5+ / Xe2+) meeting the Vulkan RT profile and **>= 8 GB** dedicated or unified high-bandwidth GPU memory budget. |

---

## 2. Core Design Goals

### 2.1 Rendering & Display Pipeline

- **Ray Tracing as the Sole Lighting Truth**  
  Completely eliminate Cascaded Shadow Maps (CSM), offline baked lightmaps, reflection probes, and screen-space approximations (SSAO, SSR). Drive all direct lighting, global illumination, reflections, and specular occlusion through a unified hardware ray-tracing pipeline.

- **End-to-End GPU-Driven & Asynchronous Execution**  
  Orchestrate primary-view geometry culling, acceleration structure (`BLAS`/`TLAS`) builds and updates, ray tracing, and denoising through a declarative multi-queue Render Graph to minimize CPU submission overhead and GPU pipeline bubbles.

- **Native HDR & Wide-Gamut Color Pipeline**  
  Operate end-to-end in a linear **Rec.2020** working color space paired with **ACES 2.0 / AgX** Display Rendering Transforms (DRTs). Natively support Vulkan HDR swapchains (`HDR10 ST.2084 PQ` and `scRGB`) alongside graceful SDR fallback, display peak-luminance negotiation, and independent paper-white luminance scaling for 2D/UI layers.

- **Decoupled Upscaling, Frame Generation & UI Composition**  
  Architecturally separate `HUDless` 3D scene color, per-pixel motion vectors, depth/denoiser guide buffers, and native-resolution 2D/UI composition targets (`UIColorAndAlpha`). Guarantee zero UI ghosting and low input-to-photon latency when integrating **DLSS**, **FSR**, and **XeSS** super-resolution, frame generation, and vendor low-latency pacing (**Reflex / `VK_NV_low_latency2`**, **Anti-Lag 2**, **XeLL**).

### 2.2 RHI, 2D/HD-2D & Input Runtime

- **Narrow, Single-Backend RHI Isolation**  
  Implement only the Vulkan backend upfront without speculative cross-API boilerplate. Strictly encapsulate all graphics API primitives behind strongly typed generational handles and POD descriptor structs, preserving a clean architectural seam for future DirectX 12 or Metal backends if needed.

- **First-Class 2D & HD-2D Specification**  
  Render pure 2D content and UI at pixel-aligned native output resolution *after* 3D denoising and upscaling via a dedicated Quad Batcher, bindless texture atlases, and MSDF text rendering. Integrate HD-2D sprites directly into ray-traced lighting with accurate motion vectors, shadow proxies, and temporal reactive masks, while providing a dedicated 2D physics and coordinate model for 2D-centric gameplay.

- **Native Gamepad & Low-Latency Unified Input**  
  Build an action-mapped, frame-stamped input abstraction with out-of-the-box hot-plugging for major controllers (Xbox, DualSense, etc.), seamless glyph switching between keyboard/mouse and gamepads, configurable deadzones and response curves, and extensible interfaces for haptics, adaptive triggers, and gyroscopes.

### 2.3 Verification & Agent-Native Architecture

- **High Verifiability & AI-Assisted Engineering Ergonomics**  
  Combine a data-driven architecture, generational handle lifetimes, static analysis (`clang-tidy`, `-Werror`), compiler runtime sanitizers (`ASan` / `UBSan` / `TSan`), and headless Vulkan Validation Layer testing loops (including GPU-Assisted and Synchronization Validation) to curb systemic complexity and catch memory, lifetime, and barrier defects early.

- **LLM-Native Control Plane & Multimodal Spatial Perception**  
  Expose a transactional, rollback-capable control plane over the **Model Context Protocol (MCP)** alongside semantic spatial layout primitives, deterministic fixed-step simulation, and a closed-loop *"visual + geometric"* perception interface backed by the underlying `BVH` and `Visibility Buffer`—enabling LLMs to construct 3D scenes, author real-time lighting, and orchestrate interactions accurately without GUI automation.

---

## 3. Explicit Non-Goals

- **No Support for Pre-RT Legacy GPUs or Low-End Mobile TBDR Architectures**  
  Hardware lacking ray-tracing acceleration is out of scope. Should broader hardware compatibility ever be required in the future, it will be implemented strictly via simplified SDF or software-BVH fallbacks under unified ray-tracing semantics—never by reintroducing legacy rasterized lighting approximations.

- **No Upfront Multi-Backend Co-Development**  
  DirectX 12 and Metal backends will not be hand-written in early milestones, and OpenGL is permanently excluded.

- **No Legacy Resource Binding, RenderPasses, or Fragmented Shaders**  
  Frequent legacy `VkDescriptorSet` switching (superseded by bindless descriptor indexing and `BufferDeviceAddress`), legacy `VkRenderPass`/`VkFramebuffer` objects (superseded by `VK_KHR_dynamic_rendering`), and parallel multi-language GLSL/HLSL shader maintenance are strictly unsupported.

- **No Monolithic WYSIWYG Editor Suite in Early Milestones**  
  Scene authoring, inspection, and manipulation prioritize data-driven schemas, lightweight in-engine debug overlays, and the MCP control plane rather than maintaining a heavy standalone desktop GUI editor framework upfront.

---

## 4. Spatial, Mathematical & Photometric Conventions

Standardizing spatial and physical conventions upfront prevents coordinate-axis hallucinations during LLM scene authoring and eliminates ad-hoc conversion bugs across 3D assets, 2D layers, and shaders.

| Domain | Mandate | Rationale |
| :--- | :--- | :--- |
| **3D World Space** | **Right-Handed, `+Y` Up, `-Z` Forward, `+X` Right** | Matches **glTF 2.0** natively and aligns with standard mathematical and LLM spatial priors—zero axis-flip ambiguity on asset import. |
| **Clip Space & Depth** | **Infinite Reverse-Z (`1.0` Near -> `0.0` Far)**, `D32_SFLOAT` | Projection matrix incorporates Vulkan NDC `+Y`-down flip internally; IEEE-754 mantissa distribution eliminates far-plane Z-fighting and improves ray/reprojection precision. |
| **2D World Space** | **Right-Handed Cartesian (`+X` Right, `+Y` Up)** | Used for dedicated 2D physics and pure-2D gameplay with configurable `PixelsPerUnit (PPU)` / meter scaling, orthogonal to 3D perspective. |
| **Screen / UI Space** | **Top-Left Origin `(0, 0)`, `+X` Right, `+Y` Down** | Pixel-aligned physical/logical DPI coordinates for crisp Quad Batcher and MSDF glyph placement. |
| **Spatial & Angular Units** | **SI Meters (`1.0 = 1 m`)**, **Radians** (internal) | Degrees are accepted in human/MCP authoring schemas and normalized to radians at ingestion; rotations are stored internally as unit **Quaternions (`x, y, z, w`)**. |
| **Photometric Units** | **`lm`** (Punctual), **`lx`** (Directional), **`cd/m²` / nits** (Emissive & Display) | Grounds ray-traced energy conservation, camera exposure (`EV100`), and HDR display calibration in physical photometry. |

---

## 5. Canonical Frame Pipeline

```mermaid
flowchart TD
    Sim["1. Frame Boundary: Fixed-Step Simulation & Transactional MCP Commit"]
    Upload["2. GPU Scene Update: DMA Streaming + Async BLAS Refit & TLAS Build"]
    Vis["3. Primary Visibility (Internal Res): GPU-Driven Culling -> Visibility Buffer + Reverse-Z Depth + Motion Vectors + Reactive Mask"]
    RT["4. Unified Ray-Traced Lighting (Linear Rec.2020): Direct (ReSTIR) + Diffuse/Specular GI + Reflections"]
    Denoise["5. Spatiotemporal Denoising & Super-Resolution (DLSS / FSR / XeSS -> Native Res Linear Rec.2020)"]
    DRT["6. Display Rendering Transform (ACES 2.0 / AgX) -> HUDlessColor (PQ / scRGB / SDR)"]
    UI["7. Decoupled Native-Res 2D & UI Pass -> UIColorAndAlpha (Quad Batcher + MSDF, Paper-White Scaled)"]
    FG["8. Frame Generation & Low-Latency Pacing (Reflex / Anti-Lag 2 / XeLL) -> Swapchain Present"]

    Sim --> Upload
    Upload --> Vis
    Upload --> RT
    Vis --> RT
    RT --> Denoise
    Vis --> Denoise
    Denoise --> DRT
    DRT --> FG
    UI --> FG
    Vis --> FG
```

### Pipeline Invariants
1. **Resolution Split**: Stages `3` and `4` execute at dynamic/internal render resolution; Stage `5` upscales to native presentation resolution; Stages `6`, `7`, and `8` operate strictly at native presentation resolution.
2. **`HUDless` vs. `UI` Separation**: Stage `6` outputs `HUDlessColor` without any 2D overlays. Stage `7` renders into an independent alpha-premultiplied `UIColorAndAlpha` target scaled by user-configurable `PaperWhiteNits` (default `203 cd/m²` per ITU-R BT.2408) so Stage `8` can interpolate frames without warping HUD/text elements.
3. **Pure-2D Dead-Pass Culling**: When running pure-2D gameplay with no active 3D viewport, the Render Graph automatically culls Stages `2`–`6` and `8` (3D Frame Generation), routing Stage `7` directly to swapchain presentation at native refresh rate.

---

## 6. Module Layering & Dependency Rules

Dependencies flow strictly **top-to-bottom** (acyclic). Upper layers may depend on lower layers; reverse dependencies, circular includes, and raw Vulkan symbol leakage above Layer 1 are enforced build failures.

```mermaid
flowchart TD
    L5["Layer 5: kagami::agent_mcp (MCP Server, Frame-Boundary Transactions, Semantic Layout, Perception & CI Harness)"]
    L4["Layer 4: kagami::runtime (Data-Oriented Scene/ECS, Deterministic 3D/2D Simulation, Action Input, Asset Streaming)"]
    L3["Layer 3: kagami::renderer & kagami::render_2d (VisBuffer, RT Lighting, Denoise/Upscale/FG, HDR DRT, HD-2D, Quad Batcher)"]
    L2["Layer 2: kagami::render_graph & kagami::shader_lib (Multi-Queue Pass Graph, Barrier Derivation, Transient Aliasing, Slang ABI)"]
    L1["Layer 1: kagami::rhi (Narrow Vulkan 1.4 Backend, BDA/Bindless, BLAS/TLAS, Swapchain HDR, Low-Latency Hooks)"]
    L0["Layer 0: kagami::core & kagami::platform (Arenas, Generational Handles, Job System, Math/Color, Win32/Wayland/HID)"]

    L5 --> L4
    L5 --> L3
    L4 --> L3
    L3 --> L2
    L2 --> L1
    L1 --> L0
```

- **Hard RHI Encapsulation Boundary**: `<vulkan/vulkan.h>` and vendor SDK headers (Streamline, FidelityFX, XeSS) are strictly confined to private implementation units inside `kagami::rhi` and dedicated backend adapters. Public headers expose only strongly typed `Handle<T>` values and plain-old-data (`POD`) descriptors.
- **Shared C++/Slang Memory Layout**: GPU-visible structs live in `kagami::shader_lib` with `static_assert` size/alignment verification (`scalar` / `std430` layout via `VK_EXT_scalar_block_layout`, Core 1.2) to guarantee binary compatibility across C++23 and Slang `BufferDeviceAddress` pointers.

---

## 7. Architectural Guardrails & Technical Pitfalls

The following six engineering guardrails address known hardware, color-science, temporal, and agent-interaction pitfalls inherent to Kagami's design choices. Every subsystem design must uphold these invariants:

### 7.1 RDNA 2 Traversal Baseline: Favor `Visibility Buffer` + Inline `RayQuery`
- **Pitfall**: AMD RDNA 2 accelerates bounding-box/triangle intersections inside texture processors without dedicated BVH traversal state machines or Shader Execution Reordering (SER). Deeply recursive `VK_KHR_ray_tracing_pipeline` calls, heavy Shader Binding Table (SBT) indirection, and divergent Any-Hit shaders suffer severe occupancy cliffs on RDNA 2.
- **Mandate**: Resolve primary camera rays via GPU-driven `Visibility Buffer` rasterization, and implement core direct/indirect ray-traced lighting primarily via compute-dispatched **inline `RayQuery` (`VK_KHR_ray_query`)** and wavefront shading/ReSTIR passes. Reserve `VK_KHR_ray_tracing_pipeline` only where benchmarked superior across all three baseline vendors.

### 7.2 HD-2D Ray-Tracing & Temporal Stability Guardrails
- **Flipbook Discontinuity vs. Temporal History**: Smoothly moving 3D sprite quads generate continuous geometric motion vectors, whereas discrete 8–12 FPS pixel-art flipbook animations mutate texels instantaneously. Without intervention, temporal denoisers and DLSS/FSR/XeSS smear pixel art across frame swaps. **Mandate**: Emit per-pixel **Temporal Reactive / History-Reset Masks** whenever a sprite switches flipbook frames.
- **Grazing-Angle Billboard Shadow Degeneracy**: Camera-facing sprite billboards illuminated from ~90° side angles cast 1-pixel-thin line shadows under true ray tracing. **Mandate**: Decouple visual camera billboarding from ray-traced shadow casting using light-oriented shadow proxy cards or dual-card/custom intersection geometry.
- **Alpha-Cutout BVH Overhead**: Large transparent quad margins trigger excessive Any-Hit evaluations during BLAS traversal. **Mandate**: Automatically generate tight polygonal sprite hulls during offline asset cooking so opaque/cutout bounds hug non-transparent texels.

### 7.3 Wide-Gamut Color Science, DRT Selection & Occlusion Hygiene
- **Explicit Gamut Conversion (`Rec.709 -> Rec.2020`)**: Standard glTF textures, 2D sprites, and UI assets are authored with **sRGB / Rec.709 primaries**. Hardware `VK_FORMAT_*_SRGB` samplers only linearize the transfer curve (EOTF) without converting color primaries. **Mandate**: Apply an explicit `Rec.709 -> Rec.2020` 3×3 primary conversion matrix during offline asset cooking (preferred) or shader ingest to prevent oversaturated gamut distortion.
- **ACES 2.0 vs. AgX in HDR**: Standard AgX is an SDR `[0, 1]` transform that clips HDR highlights unless extended with a custom open-domain parametric shoulder, whereas **ACES 2.0** provides calibrated `1000` / `2000` / `4000 cd/m²` PQ Output Transforms natively. **Mandate**: Use ACES 2.0 as the reference HDR/SDR Display Rendering Transform, offering AgX (and parameterized AgX-HDR) as selectable artistic looks.
- **No Double-Darkened Ambient Occlusion**: Physically based diffuse global illumination already accounts for hemispherical ambient occlusion. **Mandate**: Never multiply standalone RT-AO on top of diffuse GI; restrict short-range ray-traced occlusion strictly to specular occlusion (bent normals / cone aperture) and denoiser guiding.

### 7.4 View-Space Culling vs. World-Space `TLAS` Residency
- **Pitfall**: Applying camera frustum or occlusion culling to `TLAS` instances deletes off-screen and behind-camera emitters, walls, and shadow casters—causing lights to leak through missing ceilings and reflections/shadows to pop wildly as the camera rotates.
- **Mandate**: Restrict frustum and Hi-Z occlusion culling strictly to the primary **Visibility Buffer** rasterization draw stream. Manage `TLAS` residency in world space around the camera using concentric distance tiers, solid-angle importance thresholds, and simplified `BLAS` LODs.

### 7.5 Contention-Aware Multi-Queue Async Compute
- **Pitfall**: Running heavy ray-tracing compute passes concurrently alongside heavy compute denoisers on `Async Compute` frequently increases total frame time due to VALU register file, L2 cache, and memory-bandwidth thrashing.
- **Mandate**: Use the Render Graph's `Async Compute` and `Transfer (DMA)` queues primarily to overlap complementary workloads—specifically pairing **`BLAS` vertex skinning/refits, `TLAS` builds, and asynchronous asset uploads** against rasterized primary visibility, post-processing, or 2D/UI passes—validated via GPU hardware timestamps.

### 7.6 HDR-Aware Multimodal Perception & Frame-Boundary Transactionality
- **HDR Blindness in Vision-Language Models**: LLMs inspect 8-bit SDR PNG/WebP captures and cannot distinguish `200 cd/m²` diffuse bounce from clipped `20,000 cd/m²` emissive blowouts in a tone-mapped image alone. **Mandate**: Pair standard MCP viewport captures with **false-color luminance/exposure AOVs**, physical nit percentile telemetry, and `(u, v) -> EntityID / MaterialID / WorldPos` `Visibility Buffer` pick queries.
- **Frame-Boundary Transactional Rollback**: Mid-frame GPU command buffers and acceleration structures cannot be rolled back cheaply. **Mandate**: Commit or roll back all MCP scene transactions strictly at **deterministic frame boundaries** over pure CPU data snapshots/command logs, driving incremental `TLAS` and bindless buffer diffs at the start of the subsequent frame.
