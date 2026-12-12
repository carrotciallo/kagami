# RFC 0002 — Native-Resolution Performance

Status: Draft · Date: 2026-12-12 · Phase 7a ([rendering.md](../rendering.md))

The owner's priority is the highest frame rate at **native** resolution: a pure ray-traced engine
should render correct, stable lighting without leaning on upscaling. "Native" refers to the output
resolution only (owner decision, 2026-12-12). Rays per pixel, bounce counts and per-signal
sampling rates are ordinary ray-tracing trade-offs, set per quality tier. TAAU, vendor super-resolution
(FSR 4.1's INT8 path runs on RDNA 3) and frame generation stay as supplements. This RFC records
the measured baseline, the gap to the target, the candidate directions with their evidence, and
the plan for a native-performance milestone. Nothing here changes a gate yet.

## 1. Target

| Target | Frame | Per internal megapixel |
| :--- | ---: | ---: |
| Native 4K, 60 fps (minimum) | 16.6 ms | ≤ 2.00 ms |
| Native 4K, 90 fps (goal) | 11.1 ms | ≤ 1.34 ms |

The reference GPU is the RX 7900 XT (RDNA 3, 20 GB). 4K must also fit 12 GB cards, so a 12 GB
memory tier is needed (§3.3).

## 2. Baseline (2026-12-12)

A4 room from `kagami_mirror0 --perf` (1.58 M triangles, High tier, full RT lighting), release
build, validation off, RADV (Mesa 26.3.1), offscreen, 400 frames with 340 timed. GPU frame span
medians; the completion interval matches within 0.2 ms, so the GPU is saturated. CPU-side game work
and presentation are not included.

| Output | Internal | Frame (median / p95) | fps | Device-local |
| :--- | :--- | ---: | ---: | ---: |
| 1920×1080 | 1920×1080 (native) | 12.39 / 12.48 ms | ~80 | — |
| 1920×1080 | 1440×808 (TAAU 0.75) | 7.18 / 7.25 ms | ~139 | 1.2 GiB |
| 2560×1440 | 1368×768 (dynamic, A4 default) | 6.80 / 6.86 ms | ~147 | 1.7 GiB |
| 3840×2160 | 1920×1080 (TAAU 0.5) | 13.29 / 13.41 ms | ~75 | 1.8 GiB |
| 3840×2160 | 2880×1624 (TAAU 0.75) | 27.86 / 28.16 ms | ~36 | 3.4 GiB |
| 3840×2160 | 3840×2160 (native) | 48.16 / 57.28 ms | ~21 | 5.3 GiB |

Observations:

- **Cost is almost purely per pixel**: 6.0, 5.96 and 5.81 ms per internal megapixel at native
  1080p, 4K 0.75 and native 4K. Native 4K needs a 2.9× (60 fps) to 4.3× (90 fps) reduction.
- The A4 frame gate (8 ms at 1440p) currently passes because dynamic resolution settles near the
  0.5 floor (1368×768), not at the nominal 1080p internal.
- Native 4K has a visible tail (p95 57 ms against a 48 ms median), not yet explained.
- The 4K 0.75 and native runs needed `TransientTargets` raised above its 1536 MiB default
  (`kDefaultMemoryBudgets`). Transient targets cost about 390 bytes per internal pixel plus the
  64 MiB radiance cache.

## 3. Known cost centres

### 3.1 Shader size after M6 (measured, RADV ACO, M5 `bc4265a` → `9cd456e`)

| Pipeline | VGPRs | Code bytes | Waves/SIMD |
| :--- | ---: | ---: | ---: |
| `diCandidatesMain` | 120 → 168 | 78 K → 118 K | 12 → 9 |
| `diReuseMain` | 144 → 240 | 50 K → 105 K | 10 → 6 |
| `giTraceMain` | 168 → 256 | 66 K → 137 K | 8 → 5 |
| `giReuseMain` | 96 → 192 | 14 K → 57 K | 16 → 8 |
| `cacheUpdateMain` | 144 → 240 | 34 K → 74 K | 10 → 6 |
| `specTraceMain` | 168 → 240 | 86 K → 170 K | 5 → 3 |

No spills. Lighting rose about 25 % at fixed scale (#39). The layered lobes (§3.1 of the LLD) are
compiled into every lighting shader, although most pixels use only Lambert + GGX.

### 3.2 Rays per pixel

Per pixel and frame: DI candidate visibility plus temporal and spatial visibility (3–4 rays), GI
trace plus NEE and spatial visibility (2–3), the specular trace plus NEE (1–2), and the cache
training paths (one per 8×8 tile, up to 4 bounces). No per-pass ray count is instrumented yet.

### 3.3 Memory

`kDefaultMemoryBudgets` is one fixed set sized for 8 GB (7.5 GiB over all categories). Native 4K
needs about 4.9 GiB of transient targets. A 12 GB tier with about 5.5 GiB of transient targets
and the 3 GiB texture budget leaves headroom for real content.

## 4. Literature (2026-12-12 survey, primary sources read)

A survey of 2020–2026 real-time ray-tracing work was collected from search indexes, then the
primary sources of the load-bearing items were read in full. "Read" means the figure below was
taken from the paper, talk or manual itself; "index only" items are leads, not evidence. Source
files are kept outside the repository.

| Work | What the primary source says | Status |
| :--- | :--- | :--- |
| ReSTIR PT Enhanced (Lin, Kettunen, Wyman; I3D 2026, CC BY 4.0) | 2.74× average from cost reductions, 2.30× with all quality fixes (37.1 → 12.6 ms in Fig. 1). Paired spatial reuse: a per-pixel pairing texture makes A↔B reuse reciprocal, so each shift is paid once; spatial reuse 1.63× faster at equal or lower FLIP (Opera House, about 6.2 → 3.8 ms). Divergence work (branches to selects, 88 → 64 B reservoirs, stream compaction of replay) raised warp occupancy 22.4 % → 31.1 %. One reservoir for DI and GI cut storage 431 → 265 MB at 1080p | Read |
| GRIS / ReSTIR PT (2022); ReSTIR GI (2021); Area ReSTIR (2024); Conditional RIS (2023); Reservoir Splatting (2025) | Reuse theory and its extensions | Index only |
| AMD GI-1.0 / GI-1.1 (Capsaicin, MIT) | Screen probes (one 8×8 probe per tile, upscaled) over a hash-grid world cache. Diffuse + specular GI 4.1–5.1 ms at 1080p on an RX 7900 XTX, of which GI-1.0 is 3.1–3.7 ms. Cache: two hashes (bucket + fingerprint, linear probing), decay-based eviction, 2D tiles with mips for prefiltering, and a light-leak bit (ray shorter than the cell) in the key. GI-1.1 places cells along BRDF samples from visible pixels so glossy hits do not miss | Read |
| NVIDIA SHaRC (production use in DOOM) | 4 bounces when updating, 2 when a cell is valid; 2^22 entries × 40 B = 160 MB | Read (DOOM talk) |
| Neural Radiance Cache (Müller et al., 2021); WMMA on RDNA 3 | No measured NRC or small-MLP inference on RDNA 3 WMMA or cooperative matrix found anywhere | Read; the RDNA 3 result does not exist yet |
| NRD (ReBLUR / ReLAX) | ReBLUR diffuse+specular 2.55 ms at native 1440p on an RTX 4080. NVIDIA RTX SDK License | Read. Reimplement from the papers, do not copy code |
| DOOM: The Dark Ages path tracing (GPC 2025) | 60 fps target on every hardware tier; SER 20–40 % (NVIDIA-only, hit-object pipelines); OMMs 2–3 ms (alpha-tested geometry) | Read. Neither applies to us today |
| AMD RDNA performance guide, ray-tracing section | Trace few rays; 8×4 thread groups; traversal uses LDS, so keep group-shared memory low; terminate-on-first-hit and skip non-opaque via ray flags; RGP and RRA for profiling | Read |
| Mesa `MESA_VK_TRACE=rgp` | RADV writes RGP captures (`MESA_VK_TRACE_FRAME`, `_TRIGGER`, `_PER_SUBMIT`) | Read |
| FSR Redstone ray regeneration / radiance caching | Manual pages saved, RDNA 4 targeted | Saved, not yet evaluated |
| H-PLOC (HPG 2024), Fused Collapsing (HPG 2025), CWBVH / tinybvh (MIT) | BVH build and wide-BVH layouts; the driver builds our BVHs, so these only matter for a shader-side proxy | Index only |
| Hierarchy Cut Code (CGF 2023) | Ray reordering by BVH cut, up to 1.81× on secondary rays; needs BVH node bounds, which Vulkan acceleration structures do not expose | Read |
| Enlisted ray tracing update (2025, developer post) | Checkerboard path-traced GI halves its cost; traced pixels ×2; reconstruction left to DLSS-RR | Read. Production evidence, not a method |

No published work found addresses layered-BSDF register pressure, rough-transmission denoising, or
GI continuation through glass directly. These are engineering or research items for us.

## 5. Candidate directions

Estimates are engineering guesses for this engine and are to be replaced by the step-1 profile
(§6). Each item names the gates that bound it.

| # | Direction | Expected | Risk | Notes |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Material-class shader split: a lean Lambert + GGX path, layered lobes only where a material uses them; branches to selects in reservoir code | Recover most of the M6 25 % | Low | Quality-neutral by construction; all furnace and BRDF gates apply. ReSTIR PT Enhanced reports occupancy 22 → 31 % from the select rewrite alone |
| 2 | Ray budget audit: reuse visibility already proven last frame, terminate-on-first-hit shadow rays, tighter `tMax`, 8×4 groups for tracing passes (all are 8×8 today) | 10–25 % of lighting | Low–medium | R-DI, R-GI |
| 3 | Paired (reciprocal) spatial reuse and footprint-based reconnection in DI/GI (ReSTIR PT Enhanced) | Spatial reuse up to 1.63× | Medium | DI pays one visibility ray per neighbour for the canonical MIS weight (`visibleTargetPdf`); pairing pays it once per pair, but the pair's results must be shared (two passes or one thread per pair). R-DI, R-GI, D-c |
| 4 | Cache misses never return black: prefiltered values, light-leak key bit | Quality first; fewer wasted GI rays | Medium | Training already starts from visible pixels along BRDF samples (GI-1.1 placement). Open from GI-1.0: tile mips for prefiltering, the short-ray key bit. Thin-wall R-GI; `L + 2` is already rejected (#58) |
| 5 | Async-compute overlap of cache update/resolve with raster | Unknown | Medium | Needs the profile |
| 6 | BVH quality and wide-BVH traversal, ray reordering | 0–large, depending on traversal vs shading share | High | No SER on RDNA 3 and none for inline ray queries; cut-code reordering needs a shader-side proxy hierarchy. Only after RGP shows traversal-bound passes |
| 7 | Denoiser restructure (fewer À-Trous passes, recurrent blur, early-out by confidence) | Part of ~20 % of lighting | Medium | D-a, D-b, D-c, T |
| 8 | Signal-rate decoupling: diffuse GI at checkerboard or lower rate, DI and specular at full rate, native output | Largest single item | Medium, plus a quality trade-off | GI-1.0 traces diffuse GI at 1/64 rate into screen probes; Enlisted ships checkerboard GI. Our denoiser must do the reconstruction. Accepted as a tier setting (§5.1) |
| 9 | Neural radiance cache on WMMA (time-boxed feasibility test first) | Only class large enough for 90 fps | High | Kill-or-unlock spike; no published RDNA 3 measurement exists |

The survey's own stack estimate is that directions 1–5 and 7–8 together reach roughly 28–32 ms at
native 4K. 60 fps would then need direction 8 and strong results from 6. 90 fps would need a
structural step such as direction 9. Treat these figures as hypotheses until step 1.

### 5.1 Quality tiers

Sampling rates belong to the quality tiers, not to fixed engine constants. Each tier fixes, per
signal, the rate (full, checkerboard or half), the ray and bounce budget, and the denoiser
configuration. Output resolution stays native in every tier. Every tier keeps its own quality
gates against the Converge reference, so a tier's trade-off is measured, not assumed. The tier
table is written into the LLD (§12) once step 1 of the plan has measured the costs.

## 6. Plan

1. **Profile at native 1080p and 4K**: per-pass GPU time, rays per pixel per pass (counters),
   RGP captures via `MESA_VK_TRACE=rgp` (occupancy, instruction timing, traversal share), RRA for
   the BVHs, and the 4K tail. Output: a measured cost split that replaces the estimates in §5.
2. **Low-risk items first**: directions 1 and 2, each gated by every existing quality gate. Speed
   never trades a gate silently.
3. **Prototypes in order of measured payoff**: 3, 4, 7 and 8 (as a tier setting), then 5 and 6
   if the profile supports them. 9 is a time-boxed spike.
4. **Gate it**: once step 1 lands, add native-resolution frame targets for 1080p and 4K to the
   LLD (§12) next to the A4 gate. Add a 12 GB memory tier so that native 4K fits.

Placement relative to [rendering.md §13](../rendering.md#13-milestones): steps 1 and 2 start now
and run alongside M7 (fog) and M8 (output and post-processing), which touch different passes.
Step 3 (directions 3, 4, 7, 8) lands before M9, because M9 freezes the §12 budgets and runs the
external audit; budgets and an audit taken before the lighting passes are restructured would
have to be redone. Direction 9 is a time-boxed spike after M9. Direction 7 waits for the M6 v2
denoiser to be accepted.
