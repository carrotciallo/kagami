# RFC 0002 — Native-Resolution Performance

Status: Draft · Date: 2026-12-12 · Phase 7a ([rendering.md](../rendering.md))

The owner's priority is the highest frame rate at **native** resolution: a pure ray-traced engine
should render correct, stable lighting without leaning on upscaling. "Native" refers to the output
resolution only (owner decision, 2026-12-12). Rays per pixel, bounce counts and per-signal
sampling rates are ordinary ray-tracing trade-offs, set per quality tier. TAAU, vendor super-resolution
(FSR 4.1's INT8 path runs on RDNA 3) and frame generation stay as supplements. This RFC records
the measured baseline, the gap to the target, the candidate directions with their evidence, and
the plan for a native-performance milestone. Nothing here changes a gate yet.

> The measurements are of 2026-12. Since 2027-01-01 the default renders at most half of the native width and height and a
> network reconstructs the image ([rendering.md §7](../rendering.md)); `NoUpscale` still renders every pixel.

## 1. Target

| Target | Frame | Per internal megapixel |
| :--- | ---: | ---: |
| Native 4K, 60 fps (minimum) | 16.6 ms | ≤ 2.00 ms |
| Native 4K, 90 fps (goal) | 11.1 ms | ≤ 1.34 ms |

The reference GPU is the RX 7900 XT (RDNA 3, 20 GB). 4K must also fit 12 GB cards, so a 12 GB
memory tier is needed (§3.3).

## 2. Baseline (2026-12-12)

A4 room at `25f1a61`, 1,577,344 submitted triangles, High, RX 7900 XT, Linux, RADV Mesa
26.3.1-arch3.5, release, validation off. Local `kagami_mirror0 --perf --frames 400` runs set
TAAU to 1.0 with no lighting budget and raised only the transient cap to 6144 MiB. Logged
internal and output extents matched. No window, capture, shader counters or replay in timing runs.
Each run held the shared GPU lock separately. Drop 60 frames per run, pool 3 × 340 per size;
median / p95 in ms use rank floor(p × (N − 1)), as in PerfRecorder. Span is earliest GPU begin
through latest end, excluding game work and presentation. These are not passes of the 8 ms / 2 GiB
dynamic A4 gate: the unchanged report returned exit 1 (`A4 budget exceeded`) after recording.

| Native | GPU span | Median fps | ms/MP | Driver device-local MiB |
| :--- | ---: | ---: | ---: | ---: |
| 1920×1080 | 14.963 / 17.386 | 66.8 | 7.22 | 1764.1 |
| 2560×1440 | 25.861 / 27.621 | 38.7 | 7.02 | 2698.7 |
| 3840×2160 | 57.649 / 59.222 | 17.3 | 6.95 | 5301.5 |

4K needs 3.47× for 16.6 ms and 5.19× for 11.1 ms. Do not compare native 1440p to the A4
controller as equal work: its 6.5 ms lighting budget can take it down to 0.5 scale (§7.3 of
the LLD). Earlier measurements from the draft:

| Output | Internal | Median / p95 ms |
| :--- | :--- | ---: |
| 1080p | native | 12.39 / 12.48 |
| 1080p | 1440×808 | 7.18 / 7.25 |
| 1440p | 1368×768 dynamic | 6.80 / 6.86 |
| 4K | 1920×1080 | 13.29 / 13.41 |
| 4K | 2880×1624 | 27.86 / 28.16 |
| 4K | native | 48.16 / 57.28 |

**Revision control.** One 340-sample native 4K run with the six tracing modules rebuilt from
`bcae57e` (unused glass entry stub for the new loader) gave 49.866 / 50.213 ms on the same
host binary. Opaque `gi_trace` alone went from 14.020 to 21.480 ms, accounting for 7.46 of
the 7.78 ms median difference. This isolates a shader-set regression after the draft, not the
cost of a specific lobe. Preserve the indirect-transport fixes when testing specialization.

## 3. Measured cost centres

### 3.1 Per-pass GPU time and shader resources

Median / p95 ms. The three filter dispatches are in issue order. Gap = span minus the sum of
that frame's pass durations; no negative adjacent gaps were observed in these runs. Percentiles
are not additive. Last column: **VGPRs : code bytes : subgroups/SIMD** from RADV ACO
(`RADV_DEBUG=shaderstats`, disk cache disabled, serialized pipeline creation in a separate run).
All listed shaders report **108 SGPRs**. These are compiler limits, not measured active waves.
VisBuffer lists opaque task, mesh, pixel stages; the masked pixel variant reports 48:1012:32.
Transfer and driver TLAS build have no application shader.

| Pass | 1080p | 1440p | 4K | V:B:W |
| :--- | ---: | ---: | ---: | :--- |
| upload_instances | 0.003 / 0.021 | 0.003 / 0.021 | 0.003 / 0.011 | n/a |
| build_tlas | 0.057 / 0.231 | 0.060 / 0.180 | 0.061 / 0.149 | n/a |
| visbuffer | 0.189 / 0.209 | 0.217 / 0.243 | 0.275 / 0.315 | 24:1584:16, 24:1472:32, 48:316:32 |
| resolve | 0.227 / 0.370 | 0.597 / 0.732 | 1.648 / 1.761 | 96:21156:16 |
| di_presample | 0.007 / 0.012 | 0.007 / 0.011 | 0.007 / 0.008 | 48:4508:32 |
| di_candidates | 1.980 / 2.093 | 3.415 / 3.562 | 7.598 / 7.700 | 240:127008:6 |
| di_reuse | 1.800 / 1.890 | 3.065 / 3.177 | 7.067 / 7.167 | 240:105276:6 |
| cache_update | 0.427 / 0.450 | 0.631 / 0.675 | 1.264 / 1.317 | 256:132628:4 |
| cache_resolve | 0.103 / 0.104 | 0.098 / 0.099 | 0.100 / 0.100 | 36:452:32 |
| gi_trace | 5.433 / 5.495 | 9.359 / 9.662 | 21.480 / 21.607 | 256:138972:3 |
| gi_reuse | 1.924 / 1.944 | 3.369 / 3.403 | 7.787 / 7.880 | 192:57340:8 |
| spec_trace | 0.236 / 0.256 | 0.368 / 0.388 | 0.821 / 0.856 | 216:127132:5 |
| dn_temporal | 0.786 / 0.789 | 1.409 / 1.423 | 3.193 / 3.224 | 60:13368:24 |
| dn_atrous 1 | 0.265 / 0.268 | 0.457 / 0.467 | 0.980 / 0.987 | 60:9652:24 |
| dn_atrous 2 | 0.224 / 0.227 | 0.394 / 0.397 | 0.877 / 0.882 | 60:9652:24 |
| dn_atrous 3 | 0.221 / 0.222 | 0.392 / 0.394 | 0.874 / 0.877 | 60:9652:24 |
| dn_stabilize | 0.366 / 0.369 | 0.659 / 0.663 | 1.500 / 1.503 | 48:2900:32 |
| taau | 0.222 / 0.223 | 0.407 / 0.409 | 0.918 / 0.922 | 60:4240:24 |
| drt | 0.110 / 0.113 | 0.217 / 0.236 | 0.492 / 0.535 | 48:5104:32 |
| encode | 0.011 / 0.011 | 0.020 / 0.021 | 0.146 / 0.147 | 12:796:32 |
| gap | 0.308 / 2.874 | 0.362 / 2.719 | 0.546 / 2.730 | n/a |
| span | 14.963 / 17.386 | 25.861 / 27.621 | 57.649 / 59.222 | n/a |

Compared to the M6 snapshot (`9cd456e`, same V:bytes:W notation, rounded old sizes):
DI candidates 168:118K:9 and cache update 240:74K:6 both lost occupancy. Cache update now
reports **76 spilled VGPRs** and 6656 scratch bytes; the other listed compute passes report
no spills. GI trace went from 256:137K:5 to 3 subgroups with 20 KiB LDS; VGPR count alone
does not explain it. DI reuse 240:105K:6 and GI reuse 192:57K:8 are similar. Specular improved
from 240:170K:3 but costs only 0.82 ms at 4K in this room.

After direction 1 (`edb9311`, 2026-12-13), the table above describes the **extended** material
variants. The A4 room runs the base variants, which report: DI candidates 144:84K:10, DI reuse
144:53K:10, GI trace 168:70K:8, specular 168:65K:8, cache update 168:36K:9 and GI reuse
192:59K:8, none spilling. The extended GI trace is now 256:140K:5 without spills. Spills remain
only in the glass and translucent variants: GI trace through glass 256:196K:3 (12 spilled
VGPRs), cache update through glass 256:133K:4 (76), translucent 256:177K:5 (106) and translucent
resolve 256:180K:4 (142). Pipelines compiled asynchronously in this run, so each stats block was
matched to its shader by code size (disassembly bytes plus at most 1.8 KB of constants, with no
ambiguous match). A DI reuse VGPR cut for A4 therefore has no occupancy to win; the remaining
pressure is in the glass and translucent paths.

### 3.2 Queries and traversal sensitivity

Queries per **output pixel**, closest + first-hit visibility. Separate counter build: at both
`TraceRayInline` sites in `common/trace.slang`, count active lanes by wave and add once to
per-module counters; read and reset the retired frame slot. Average 38 post-warmup frames per
size. No primary RT queries (VisBuffer), no translucent dispatch in A4, no queries in the other
listed passes. Closest includes DI BSDF probes; visibility includes NEE and reconnections.

| Pass | 1080p | 1440p | 4K | 1080p 1× / 2× / 3× ms | Traversal / rest |
| :--- | ---: | ---: | ---: | ---: | ---: |
| di_candidates | 0.0110 + 0.7348 | 0.0109 + 0.7347 | 0.0117 + 0.7342 | 1.978 / 2.528 / 2.994 | 26 / 74 % |
| di_reuse | 0.0000 + 0.5775 | 0.0000 + 0.5956 | 0.0000 + 0.6106 | 1.815 / 2.451 / 3.111 | 36 / 64 % |
| gi_trace | 0.9987 + 0.5001 | 0.9986 + 0.5002 | 0.9988 + 0.5004 | 5.490 / 8.644 / 11.611 | 56 / 44 % |
| gi_reuse | 0.0000 + 1.8673 | 0.0000 + 1.8977 | 0.0000 + 1.9259 | 1.939 / 3.154 / 4.323 | 61 / 39 % |
| spec_trace | 0.0080 + 0.0045 | 0.0083 + 0.0050 | 0.0100 + 0.0068 | 0.239 / 0.317 / 0.385 | 31 / 69 % |
| cache_update | 0.0601 + 0.0322 | 0.0601 + 0.0322 | 0.0601 + 0.0322 | 0.431 / 0.640 / 0.844 | 48 / 52 % |

Totals: **4.794 / 4.843 / 4.891** queries per pixel. At 4K GI reuse alone issues 39 % of
all queries; the DI passes together issue 1.36, not the draft's 3–4. Visibility already uses
`RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH`.

The last columns use a separate **same-ray replay** variant, not hardware instruction timing.
Repeat each query N times (runtime loop, same ray, consume every hit predicate, keep last hit),
shade once. Two 200-frame runs per N, order 1/2/3/3/2/1, 60 warmup each. Estimate traversal
as (T3 − T1)/(2 × T1). Adjacent slopes for GI trace give 54–57 % and GI reuse 60–63 %;
across passes the two slopes differ by less than 5 percentage points. This is sensitivity, not an
error bound: hot BVH data may understate cold cost, loops can change occupancy and divergence,
and the remainder includes shading, memory and control. Do not extrapolate to glass.

### 3.3 Memory

Last-frame native 4K allocation charges (MiB): geometry 3.5, textures 80.8, acceleration
structures 12.4, transient targets **4930.6**, staging 0.7. Total 5028.0, versus driver
5301.5 device-local; different accounting, not additive. Transients exceed the 1536 MiB default
even at native 1440p. The temporary 6144 MiB cap is not a tier recommendation. A proposed
5.5 GiB pool leaves ~701 MiB above A4. It is now the 12 GB tier (§6 step 4), checked with
native 4K A4 only; heavier content is untested.

### 3.4 4K tail and captures

The largest variable interval is **end of async-compute TLAS build to start of graphics
VisBuffer**, not GI shader time. Subtracting just that interval per frame narrows the tail:

| Run | Span ms | TLAS → VisBuffer gap ms | Span minus gap ms | Completion interval ms |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 57.66 / 59.90 | 0.33 / 3.21 | 57.25 / 57.62 | 57.92 / 60.02 |
| 2 | 57.60 / 59.22 | 0.18 / 2.57 | 57.33 / 57.58 | 57.73 / 59.29 |
| 3 | 57.69 / 58.06 | 0.27 / 0.50 | 57.41 / 57.68 | 57.95 / 58.34 |

No overlap with the preceding timed frame in these 4K runs. Timestamps locate the delay, not
its cause: submission, synchronization and unrelated scheduling are not distinguished. The old
9.12 ms spread did not recur even with the old shaders; without its trace we cannot attribute it.

Separate headless Sway presentation runs captured 1080p and 4K RGP traces with
`MESA_VK_TRACE=rgp MESA_VK_TRACE_FRAME=66` and instruction timing enabled. No RGP viewer or
AMD RGA installed (the local `rga` is ripgrep-all); no dynamic occupancy or ISA timing decoded.

### 3.5 Denoiser floor (direction 7, 2026-12-13)

Native 4K A4 at `43db6d2`, release, RADV, 12 GB tier, TAAU 1.0, two runs of 400 frames per
variant (medians agreed within 0.02 ms). Each variant was a local shader edit, reverted after the
run; the camera is static.

| Variant | `dn_temporal` | `dn_atrous` (each) | `dn_stabilize` |
| :--- | ---: | ---: | ---: |
| Baseline | 3.18 | 0.88 | 1.50 |
| Temporal: center sample only (no 3×3 firefly and moment window) | 3.21 | — | — |
| Temporal: no history reprojection (as with `reset`) | 2.13 | — | — |
| À-trous: taps reuse the center geometry (no G-buffer reads per tap) | — | 0.86 | — |
| À-trous: copy only (no filtering) | — | 0.62 | — |
| Stabilize: no aerial perspective or froxel fog | — | — | 1.26 |
| Stabilize: no 3×3 YCoCg clamp | — | — | 1.25 |

The passes are bound by full-screen reads and writes, not by their filters. Neighborhood reads
hit the cache (the 3×3 windows and per-tap geometry cost ≤ 0.03 ms). A copy-only à-trous
iteration costs 70 % of a real one, and temporal without reprojection still costs 2.13 ms for
its nine output targets. Consequences:

- **Confidence early outs** cannot go below the copy floor: a skipped pixel still moves its
  value to the next ping-pong target. They would save at most the 0.26 ms filter share per
  iteration, and only where whole waves skip. On this static camera every pixel converges, so
  the benchmark would overstate the gain.
- **Fusing iterations** through groupshared tiles removes round trips but recomputes halos:
  fusing all three iterations with 16×16 tiles reads a 30×30 input and filters 784 + 576 + 256
  pixels per 256 outputs (about 40 KiB of LDS). The estimated net gain is 0.4–1.0 ms at 4K, at the
  cost of occupancy.
- **Byte trimming** (the filtered pair duplicates the slow history's RGB; the stable history's
  w duplicates the hit distance in `dn_fast`) saves about 0.1–0.2 ms.

The whole denoiser is 7.3 ms of a 38–41 ms native 4K frame, and its realistic ceiling is about
1–1.5 ms. GI trace and reuse (15.1 ms) and DI candidates and reuse (10.6 ms) dominate. Direction 7
is therefore deferred behind the lighting passes; fusion stays an option if the denoiser grows
(for example with RFC 0003's key-visibility signal).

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

Priority for experiments, retaining the original IDs. Figures are measured 4K **costs in scope**,
not predicted savings. The scopes overlap. Re-measure each change against the same revision.

| # | Direction | Evidence and decision | Risk / gates |
| ---: | :--- | :--- | :--- |
| 1 | Material-class split and lean opaque paths | Six tracing passes cost 46.02 ms. Start with the 7.46 ms GI trace regression, 3 subgroups/SIMD and cache spills. Test specialization against the current layered path, not a rollback. | Low if equivalent; furnace, BRDF, R-GI |
| 8 | Decouple diffuse GI sampling from native output | GI trace + reuse cost 29.25 ms (51 %). Halving both at ideal linear scaling would save 14.63 ms before reconstruction, insufficient alone. Prototype as a tier: `GiRate` Checkerboard and Quarter ([rendering.md §5.2.1](../rendering.md#52-diffuse-and-rough-indirect-light)). Measured at native 4K: frame 38.64 → 32.79 ms (Checkerboard) and 29.19 ms (Quarter), every gate passing with the Full bounds. | Medium; R-GI, D-a to D-c, T |
| 2 | Audit visibility and ray budgets | [8×4 GI groups](../rendering.md#52-diffuse-and-rough-indirect-light) vs `d0d21a0`, native TAAU 1.0: Full frame 10.059 → 9.932 ms at 1080p, 38.756 → 38.211 ms at 4K (trace 9.761 → 9.236, reuse 5.565 → 5.487). GI reuse still needs ~1.93 queries/pixel at 4K: MIS and final visibility differ. Keep first-hit termination, current-frame tests and 8×8 DI candidates/reuse. | Low; R-DI, R-GI |
| 3 | Reciprocal spatial reuse | **Rejected (2026-12-13).** Both reuses use the reconnection shift, so a shift costs no ray; pairing can only share visibility rays. Ablations at native 4K, `cbd04e3`, release, 3 runs each (2 for the bound): `gi_reuse` 5.42 ms; without its MIS visibility ray 3.57 ms, without the final ray 4.01 ms. In a pair A↔B, A's MIS ray (B → A's sample) is the final ray of B only when B selects A's sample. Skipping every such final ray (biased, as a bound) gives 5.30 ms: −0.12 ms, because a wave saves time only when all its lanes skip. `di_reuse` 5.08 ms, 4.19 ms without both MIS rays; its final ray is the shading shadow ray. Neither bound pays for a thread-per-pair restructure. | — |
| 7 | Denoiser restructure | **Deferred (2026-12-13).** Bandwidth-bound (§3.5): copy-only à-trous costs 0.62 of 0.88 ms, temporal without reprojection 2.13 of 3.18 ms. Ceiling about 1–1.5 ms of 7.3 ms at native 4K; early outs cannot pass the copy floor. | Medium; D-a to D-c, T |
| 6 | BVH quality and ray ordering | GI replay is traversal-sensitive, but repeats do not measure incoherence. Inspect SQTT and BVHs before building a proxy hierarchy; no inline SER. | High; R-GI, T |
| 4 | Cache prefiltering and short-ray key | Quality first. Training + resolve cost ~1.36 ms; no measurement yet of savings from fewer misses. Do not restore the leaky L + 2 fallback. | Medium; thin-wall R-GI |
| 5 | Async cache overlap | VisBuffer is only 0.28 ms and training needs current surfaces. Check dependencies and the queue gap first; it is not free overlap. | Medium; sync validation, p95 |
| 9 | WMMA neural cache | No local inference or quality measurement. Time-box a feasibility test, not a 90 fps forecast. | High; R-GI, D-c |

Even deleting both GI passes outright would leave about 28 ms at 4K. There is no measured
stack that meets 60 or 90 fps yet.

### 5.1 Quality tiers

Sampling rates belong to the quality tiers, not to fixed engine constants. Each tier fixes, per
signal, the rate (full, checkerboard or half), the ray and bounce budget, and the denoiser
configuration. Output resolution stays native in every tier. Every tier keeps its own quality
gates against the Converge reference, so a tier's trade-off is measured, not assumed. The tier
table is [rendering.md §12.1](../rendering.md#121-quality-tiers).

## 6. Plan

1. **Native profile**: timing, counters, replay, memory and trace collection at §2–3. RGP
   instruction analysis, RRA and a causal diagnosis of the older tail remain open.
2. **Low-risk items first**: directions 1 and 2, each gated by every existing quality gate. Speed
   never trades a gate silently.
3. **Prototypes**: start the tier experiment (8) alongside step 2 (both done); 3 was measured and
   rejected, 7 measured and deferred (§3.5). Investigate 6 before implementation. Keep 4 as quality work, 5 conditional, 9
   time-boxed.
4. **Gate it**: once step 1 lands, add native-resolution frame targets for 1080p and 4K to the
   LLD (§12) next to the A4 gate. The 12 GB memory tier (`rhi::k12GbMemoryBudgets`,
   `kagami_mirror0 --memory 12gb`) is in: native 4K A4 charges 4930.6 of its 5632 MiB of
   transient targets (2026-12-13).

Placement relative to the milestones of Phase 7a: steps 1 and 2 start now
and run alongside M7 (fog) and M8 (output and post-processing), which touch different passes.
Step 3 (directions 4 and 8; 7 is deferred) lands before M9, because M9 freezes the §12 budgets and runs the
external audit; budgets and an audit taken before the lighting passes are restructured would
have to be redone. Direction 9 is a time-boxed spike after M9.
