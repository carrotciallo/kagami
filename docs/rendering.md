# Rendering — Low-Level Design (Phase 7a)

Status: **final (owner sign-off 2026-12-09)**, revision 2 after external review · 2026-12-09 · Charter §6.3, §9–§13, §21.2, §22 ·
Roadmap Phase 7a

This document fixes how Phase 7a replaces the Mirror-0 lighting stand-ins (prototype §6) with the
production lighting path, denoiser, temporal upscaler and full HDR output. It also fixes the
quantitative thresholds that the roadmap defers to "the Phase 7a LLD".

Numbers marked *(calibrate)* are first estimates. Each may move once, at the milestone that first
measures it, and the change is recorded here in the same commit. §18 records the review
disposition.

## 1. Scope and Starting Point

**In scope**: everything listed under roadmap Phase 7a.

**Out of scope**:
- Phase 7b: Hi-Z culling, cluster LOD, TLAS residency and refit, streaming.
- Phase 8: UI and the 2D compositor.
- Phase 10a: vendor upscalers. FSR 3.1 (§7.4), DLSS (§7.5), DLSS Ray Reconstruction (§7.6), FSR 4 (§7.7),
  XeSS (§7.8) and FSR frame generation (§7.10) have landed since.
- GPU particle simulation (§17 Q3).
- Caustics (§9.5).

**Starting point**: Mirror-0, measured in RFC 0001 §3 on the A4 scene at native 1080p, at 3.96 ms
per frame.

| Today | Replaced by |
| :--- | :--- |
| `direct`: one shadow ray per light; directional, spot/point and rect lights only | ReSTIR DI over all emitters, including emissive meshes, sun and sky (§4) |
| `indirect`: one cosine-sampled diffuse bounce; a miss returns a uniform environment | One GI ray per pixel and specular rays, terminated in a world-space radiance cache (§5) |
| `accumulate` + `spatial`: fixed 16-sample history and a 5×5 bilateral filter | Split-signal spatiotemporal denoiser (§6) |
| Native-resolution rendering, no jitter | Jittered internal resolution, TAAU and dynamic resolution (§7) |
| HDR10 only, fixed 1000-nit preset | scRGB, platform peak luminance, the full ACES 2.0 preset set, AgX looks (§10) |
| Metallic-roughness + `KHR_materials_specular`; alpha mode and double-sidedness ignored | Extended BRDFs, alpha cutout, translucency and refraction (§3, §8, §9) |

`Accumulation::Converge` stays the unbiased `1/N` mode and becomes a reference path tracer (§3.3),
which is the ground truth for every quality gate.

## 2. Frame Graph (Internal → Native)

All passes are render-graph passes on the graphics queue unless marked otherwise. Stage numbers
follow Charter §13.

| # | Pass | Resolution | Main outputs |
| :--- | :--- | :--- | :--- |
| 2a | `upload`, `upload_instances` | — | Instance, material, light and emissive-triangle buffers |
| 2c | `build_tlas` (async compute) | — | TLAS and the transmissive-only TLAS (§8.3): full rebuild until Phase 7b; instance masks per §8.3 |
| 2c | `acoustics` (async compute, with sound sources) | — | Occlusion and reflections of sound, read back ([audio.md §7](audio.md#7-ray-traced-acoustics-p3)) |
| 2c | `sky_luts` (async compute) | LUT | Sky LUTs and the sky importance map, per their dirty triggers (§4.4) |
| 3 | `visbuffer` | internal | `visibility`, `depth`, `motion`, `history_reset`. Opaque and masked materials only (§8) |
| 3 | `resolve` | internal | Guide buffers and `emission` (§2.1) |
| 4 | `restir_di_initial`, `restir_di_temporal`, `restir_di_spatial`, `restir_di_shade` | internal | Direct diffuse and specular, demodulated |
| 4 | `gi_trace`, with `gi_upsample` at a sparse rate (§5.2.1) | internal | Indirect diffuse, and rough indirect specular (§5.3) |
| 4 | `spec_trace` | internal | Glossy and mirror indirect specular |
| 4 | `toon_visibility`, `toon_temporal`, `toon_shade` (with a toon surface in view, §4.6) | internal | Key light of toon surfaces, added to `emission` |
| 4 | `cache_update` | sparse | Accumulates training paths into the cache's staging buffer (§5.1) |
| 4 | `cache_resolve` | table | EMA, eviction and probe-window maintenance (§5.1) |
| 4 | `fog_inject`, `fog_integrate` (when `Fog` is active) | froxel | In-scattering and transmittance volume, after `cache_resolve` and before GI; before `cache_update` in the first frame after a reset (§4.5) |
| 5a | `shaft_maps` (with local fog alone, §4.5) | 1024², 256² per mirror image | Where directional lights reach the fog, read by `spec_trace` and `dn_compose` |
| 5a | `dn_dynamic`, `dn_temporal`, `dn_atrous` ×3, `dn_atrous_wide` ×2 (×4 for 64 frames after a reset), `dn_compose` | internal | Opaque linear Rec.2020 radiance |
| 3, 5a | `lighting_inputs`, `lighting_inputs_glass`, `resolve_lit`, `dn_spread`, `specular_gather`, `glass_gather`, `translucent_upsample` (with a lighting grid, §6.4) | grid, internal | The grid's visibility and guide buffers; its signals without outliers; the samples of single pixels; its refraction over every pixel. Stages 4 and 5a up to `dn_compose` run on the grid |
| 5a | `translucent` (§9) | internal | Alpha-blended, refractive and particle surfaces, composited over the opaque radiance. Writes `reactive` |
| 5b | `taau` (§7) | internal → native | Native linear Rec.2020, plus native `motion_native` and `depth_native` for stage 6 |
| 6 | `exposure`, `bloom` (incl. glare and flare), `dof`, `motion_blur`, `drt` (incl. vignette) | native | `hudless` (§10, §11) |
| 8 | `encode` | native | Swapchain image (sRGB, PQ or scRGB) |

**Converge mode** replaces stages 3–5 with `reference_pt` (§3.3). That pass traces its own jittered
primary rays against the TLAS, so it sees glass, alpha-blended panels and fog. Converge still runs
the unjittered `visbuffer` only when a pick or visibility readback is requested.

### 2.1 Targets and memory

Internal targets are allocated at the quality tier's maximum internal resolution, which is the
nominal scale (High: 0.75 of native). Dynamic resolution only lowers the scale from there (§7.2).

| Target | Format | Notes |
| :--- | :--- | :--- |
| `visibility`, `depth`, `motion` | Rg32Uint, D32F, Rg16F | Unchanged from Mirror-0, except that `motion` is stored unjittered (§7.1) |
| `history_reset` | R8Uint | `HistoryResetMask`. Written only by `visbuffer`. Resets denoiser and TAAU history |
| `reactive` | R8Unorm | `ReactiveMask`. `resolve` writes how fast waves turn a reflection (§9.7), 0 elsewhere; `translucent` raises it (MAX blend). Read by `dn_temporal` before that, and by the upscaler |
| `position` | Rgba32F | Camera-relative. Kept (Charter §6.3); depth reconstruction is a 7b memory item |
| `normal_roughness` | Rgba16F | World-space shading normal in RGB, roughness in A. The roughness is the specular guide of the denoiser and of ray reconstruction. For a coated material it is the smoother of base and coat, kept at or above `kMirrorRoughness` unless the base is a mirror. The guide follows the coat's sharp reflection in the specular signal: with the base roughness, the À-Trous blurred those reflections into crosses and darkened the coated spheres of gallery_clearcoat by 12–19 %. Lighting evaluates coated (extended) materials again from the VisBuffer, so it keeps the base roughness. The stored normal is up to 5e-4 too long or short, and lighting normalizes it (`loadGBuffer`): the peak of a GGX lobe depends on `1 − (n·h)²` at the scale of `α²`, so at roughness 0.2 single pixels of a highlight were off by up to 57 % of its peak. |
| `surface_flags` | R16Uint | Mirror, emissive, sky, SSS and decal flags. Never packed into a float channel |
| `emission` | Rgba16F | Added after remodulation |
| `diff_albedo`, `spec_albedo` | Rgba16F each | The exact clamped 3-channel demodulation factors (§6.1). Reused verbatim by `remodulate` |
| `diff_radiance`, `spec_radiance` | Rgba16F | Demodulated RGB. Alpha holds the hit distance, clamped to [1e-3, 1e4] m (§6.1) |
| `marks`, `direction` | Buffer with bits per pixel, Rgba16F | What follows changing light in a pixel; the mean direction of the direct light, with a lighting grid alone (§6.4) |
| Previous-frame guides | `position`, `normal_roughness`, `visibility` copies | For ReSTIR and denoiser reprojection |
| DI reservoirs | 16 B/px ×2 | Light id (24 bits), sample uv (2×12 bits unorm), `W` f32, confidence `c` f32 |
| Denoiser | Ping-pong: three slow histories (rgb, length) Rgba16F, fast history, moments and direct-light statistics Rgba16F, instance id R32Uint, dynamic-lighting age R8. Transient: two À-Trous scratch sets of three Rgba16F | With ray reconstruction (§7.6) only the instance id and the age |
| Toon key visibility (§4.6) | Rg16F history ping-pong (mean, length); transient R16F sample and Rg16F filtered value (mean, error) | Allocated by the first frame with a toon surface in view; 14 B/px internal |
| TAAU | Native Rgba16F history ping-pong, R8 length | — |
| FSR 3.1 (§7.4) | Shares the native history of TAAU. Internal ping-pong: luma R16F, accumulation R8, luma history Rgba16F | Allocated by the first frame that uses it |
| Radiance cache | 48 MiB table + 32 MiB accumulation staging (§5.1) | — |

**Memory estimate** at High (1440p native, 1080p internal) *(calibrate)*:
- about 350 B/px internal, which is about 725 MiB;
- about 30 B/px native, which is about 105 MiB;
- 80 MiB for the cache.

That totals ≤ 1.0 GiB of targets, inside the existing `TransientTargets` category (1536 MiB).
Native 4K internal resolution needs about 4.9 GiB of targets. The 12 GB memory tier
(`rhi::k12GbMemoryBudgets`, `kagami_mirror0 --memory 12gb`; RFC 0002 §3.3) raises
`TransientTargets` to 5632 MiB and leaves the other categories at the baseline.
Phase 7b enforces the 8 GB total under VMA caps. The Mirror-0 Rgba32F `direct`, `incident` and
`history` targets are removed.

Persistent sets (reservoirs and accumulation history, denoiser, TAAU, refraction histories, fog
volumes, sky LUTs, radiance cache) are allocated all or nothing (#96 A13). When the native or the
allocated internal extent changes, the renderer first retires everything of the old extents, the
graph's transient blocks included, and drains the device once (`releaseExtentTargets`, #278). A
resize then needs one extent's targets inside the category budget, not the new histories next to
the old blocks. A failed allocation retires the partial set, so the next frame allocates again at
any extent, including the previous one.

An accumulation mode switch needs one mode's targets, like a resize (#119). A Temporal frame
releases the Mean/Converge history, and a Mean or Converge frame releases the denoiser set;
neither carries over a switch. When a new graph plan needs a larger transient block, the graph
releases every frame slot's block that cannot hold it and drains before allocating, so the old
blocks are not charged next to the new one. Blocks that still fit are kept.

## 3. Materials, ABI and the Reference Path Tracer

### 3.1 Material model

One evaluation module, `shaders/common/bsdf.slang`, serves:
- every stage-4 pass, which reconstructs `Surface` and the material sample from `visibility`
  through `geometry.slang`, as `pick` and the ray hits already do;
- every ray-hit shader;
- the reference path tracer.

The G-buffer holds only guides; the shading inputs come from `bsdf.slang`. One code path is what
lets the furnace tests cover production shading.

**Lighting variants** (RFC 0002 §5, direction 1). At instance gather, OR the material flags
across the whole frame, including off-screen ray hits. If no instance sets `kMaterialExtension`,
DI candidates and reuse, GI trace and reuse, cache update and specular trace use the same Slang
sources linked with `common/base.slang`. Its link-time constant removes extension loads, layered
lobes and transmissive shadows before pipeline creation. Base textures, normal mapping, alpha
cutout and double-sided geometry still work. Otherwise all six passes use the full model; GI
trace and cache update keep separate glass entries for transmissive instances; GI trace runs
its glass entry only on the pixels whose ray hits a dielectric (§5.2). The base variants
cost six extra pipelines, not one per feature combination. Reference shading is always full.

The glass choice must be a compile-time value (a generic `bool`), not a runtime argument.
RADV reserves an LDS traversal stack for every ray query object in a module, also in branches
that are later removed as dead code. With a runtime `bool`, the opaque `gi_trace` kept the 4
ray queries of the interface loop: 10 instead of 6, 20 KiB LDS and 3 subgroups per SIMD
instead of 5. On an RX 7900 XT (RADV, Mesa 26.3.1) at native resolution, the compile-time split
took opaque `gi_trace` from 15.63 to 9.64 ms at 4K and from 3.95 to 2.41 ms at 1080p, and the
20 KiB LDS block left the shader stats (PR #73). The `renderer.shader_ray_queries` test bounds
the ray queries of the opaque `gi_trace` and `cache_update` entries in the compiled SPIR-V.

**Lobes**

- **Base**:
  - Lambert diffuse.
  - GGX specular with height-correlated Smith G2, and VNDF sampling with spherical caps
    (Dupuy & Benyoub 2023).
  - Schlick Fresnel with `F0` from `ior` and `KHR_materials_specular`, and
    `F90 = lerp(specularFactor, 1, metallic)`.
- **Energy compensation** (Turquin 2019): specular is scaled by `1 + F0 · (1 / E_ss − 1)`, using
  `E_ss` from the DFG LUT. For dielectrics, diffuse is scaled by `1 − E_spec(μ_o)`, the directional
  albedo of the compensated specular lobe. There is no separate `E_avg` LUT.
- **Clearcoat** (`KHR_materials_clearcoat`):
  - An isotropic GGX layer using `clearcoatNormalTexture`. Its Fresnel uses `N_c · V`.
  - The base is attenuated by `1 − Fc · clearcoat`, as the extension defines.
- **Sheen** (`KHR_materials_sheen`):
  - The Charlie distribution, with Estevez–Kulla albedo scaling.
  - The base is attenuated by `min(1 − max3(sheenColor) · E(N·V), 1 − max3(sheenColor) · E(N·L))`.
- **Anisotropy** (`KHR_materials_anisotropy`): anisotropic GGX, with direction from the tangent
  frame and the anisotropy texture.
- **Iridescence** (`KHR_materials_iridescence`): the analytic Belcour–Barla `evalSensitivity` in CIE
  XYZ, converted with an XYZ→Rec.2020 matrix derived in `core/color`, then clamped.
- **Thin-walled translucency** (`KHR_materials_diffuse_transmission`, optional at ingest, §17 Q4):
  a back-facing Lambert lobe.
- **Transmission** (`KHR_materials_transmission`, `_ior`, `_volume`, optional `_dispersion`):
  - Rough transmission (Walter 2007) uses the same Turquin-style compensation, with a
    directional-albedo LUT `E_t(μ, α, η)` covering reflection plus transmission for entering (`η`)
    and exiting (`1/η`) interfaces.
  - Below the mirror threshold (perceptual roughness 0.035, §4.3) the interface is an exact delta:
    `sampleBsdf` reflects or refracts about the shading normal, picked by the exact Fresnel term
    (`E_t = 1`), and evaluation and pdf leave it out, so NEE never targets it and its BSDF hits
    take MIS weight 1. The reference, the real-time refraction chain and its mirror reflection
    share this branch.
  - The BTDF omits the `1/η²` radiance scaling: for a closed volume the entering and exiting
    factors cancel. Camera paths that end inside a medium are therefore off by `η²`, which no
    supported content hits (the camera is never inside glass).
  - Transmissive materials never reach stages 3–4 (Charter §13 Invariant 6). They are drawn only by
    `translucent` (§9.2) and traced by `reference_pt`.
  - `_dispersion` stores `20 / V_d`; 0 means no dispersion.
  - `attenuationDistance = +∞` and `attenuationColor = 0` are handled as their limits, without
    dividing by zero.

All LUTs are computed by compute passes on the first frame, with no committed binaries. They
share `bsdf.slang` with the shading passes and live in one storage buffer (`FrameConstants.bsdfLuts`),
read with manual bilinear/trilinear filtering, so no 3D texture support is needed:
- DFG `(A, B)` (32 × 32 over μ and α);
- sheen `E` (M6, with sheen);
- `E_t` (2 × 16 × 32 × 32 over entering/exiting, η ∈ [1, 3], α and μ).

Each entry uses 1024 Hammersley samples.

**As built (M6, part 2)**:
- `MaterialExtension` carries every layered lobe, and the cooked `Material` is v3 (17 more floats
  and 10 more texture GUIDs). Materials without an extension keep the core path.
- The G-buffer still holds only the core guides. `GBufferSlots` gained the VisBuffer slot, and
  `loadGBuffer` re-evaluates materials flagged `kMaterialExtension` through it, so every real-time
  receiver sees the layered lobes. Real-time receivers stay opaque: that re-evaluation zeroes
  transmission, thickness and emission until the translucent pass (§9) takes them.
- Clearcoat attenuates what lies under it by `1 − clearcoat · E_c(N_c · V)`, the compensated
  directional albedo of the coat on the view side, rather than per-direction Fresnel. This keeps a
  white coat over a white base at furnace energy, but it is not reciprocal.
- Sheen scales the layers under it by `1 − max(sheenColor) · E_s(N · V)`, the view side only, like
  the coat: the `min(…)` over both directions above lost 3–7 % in the white furnace. The sheen `E`
  LUT is the 32 × 32 slice after `E_t` (`kBsdfLutSheenOffset`); it is integrated by uniform
  hemisphere sampling.
- Anisotropic GGX looks up DFG compensation at the alpha `((α_t^1.75 + α_b^1.75) / 2)^(1/1.75)`,
  fitted to the white-conductor furnace at anisotropy 0.8. The geometric mean `(α_t α_b)^½` lost
  23 % at roughness 0.1, and the RMS gained 2.3 %. Routing keeps the geometric mean. A glTF mesh
  without tangents gets them from its texture coordinates at cook time, and an arbitrary basis if it
  has none of those either.
- Iridescence modulates only the opaque (metal and dielectric-reflection) Fresnel, not the
  dielectric transmission lobe.
- Diffuse transmission is thin-walled: it changes no medium in `reference_pt`. Primary receivers
  accept light from behind (DI candidates and shadow rays, GI rays with a back-hemisphere share
  equal to the transmitted albedo). Secondary path vertices take it in their NEE sample, and cache
  training paths leave through the back with the same share, so the cache holds diffuse
  reflection plus transmission. Uncached indirect bounces (`uncachedIndirect`) still sample only
  the front.
- Lobe picks draw a random number only when more than one lobe can be picked, so materials without
  layers keep the M5 random sequences.
- Routing: DI shades every lobe but mirror ones (perceptual roughness below 0.035). `spec_trace`
  traces one ray for the base or the coat lobe below 0.3, picked by albedo; GI shades the lobes at
  0.3 and above plus the sheen.
- Previous-frame receivers (`unpackSurface`) keep the core material, so temporal reuse on layered
  materials compares against the core lobes.
- `KHR_texture_transform` on the new textures is not read yet.
- Gates (`tests/renderer/renderer_brdf_test.cpp`), measured on the RX 7900 XT: the furnace holds
  every case within 0.02, and the clearcoat, sheen, anisotropy and iridescence views stay under
  FLIP 0.05. The backlit-foliage view allows 0.055. Its card's shadow is lit only indirectly, and
  there the real-time path runs 10–15 % dark whether or not the card transmits (FLIP 0.045 for an
  opaque card). That is a GI bias in indirectly lit regions, carried as debt, not an error of the
  transmission lobe.

### 3.2 ABI and cooker

`MaterialRecord` (`engine/shader_lib/schema/scene.json`, generated by schemac) grows from 64 to
68 B and keeps `alignof == 4`. It gains one field, `uint32_t flags`:
- `kMaterialAlphaModeMask` (bits 0–1): the alpha mode;
- `kMaterialDoubleSided`;
- `kMaterialExtension`: the extension record holds non-default values;
- `kMaterialTransmission`;
- `kMaterialSubsurface` (§14) and `kMaterialToon` (§4.6);
- bits 16–31: `alphaCutoff` as unorm16.

`MaterialExtension` (64 B) is a **parallel array** with the same index as the materials, addressed
by `FrameConstants.materialExtensions`. Shaders read it only when `kMaterialExtension` is set. There
is no per-material index to maintain, and no 8-byte alignment, 16-bit Vulkan feature or new
schemac primitive is needed.

The extension record starts with the transmission, IOR, volume, dispersion and specular-color
fields that M0's furnace needs. M6 appends the clearcoat, sheen, anisotropy and iridescence fields,
the four `KHR_texture_transform` transforms and the SSS mean free path (§14).

The cooker (`tools/cooker/ingest_gltf.cpp`, cgltf, which already parses every extension listed)
reads `alphaMode`, `alphaCutoff`, `doubleSided`, and each extension in the milestone that consumes
it.

A file whose `extensionsRequired` names an extension the cooker does not support is an ingest
error. Optional unknown extensions are ignored. The cooked format version is bumped with every
record change, and the cooker then re-cooks everything.

### 3.3 Reference path tracer (Converge mode)

`reference_pt` is an inline-`RayQuery` megakernel compute pass.

- **Paths**: one path per pixel per frame, starting from a jittered primary ray through the TLAS.
  Russian roulette from vertex 3 on, with a 64-vertex safety cap (`kMaxBounces`); the roulette
  ends paths well before the cap, so the reference includes the higher-order bounces that an
  8-vertex cap dropped (~15% of the p50 in the high-albedo Mirror-0 room, #58).
- **NEE**: through the §4.1 light sampling, with no reservoir reuse. Finite-solid-angle emitters
  (rect, sphere, triangle, sky, sun cone) are MIS-weighted against BSDF hits with the power
  heuristic. Delta lights take NEE weight 1.
- **Uniform environment**: without the atmosphere, each opaque vertex also casts one shadow ray
  cosine-distributed about its shading normal, MIS-weighted against BSDF misses with the power
  heuristic. Directions below the facet are mirrored as BSDF reflections are, and glass blocks the
  ray, so light through glass stays the BSDF path's. It counts as indirect light, as the misses
  did. In dense geometry most 2-spp vertices otherwise got no sky sample: on a packed Stress-7b
  courtyard it cut the 2-frame error by 30 % and the black pixels from 6.5 % to 2.9 % (#216).
  Lambertian surfaces stay exact per sample, as the white furnace checks.
- **Alpha-blended surfaces**: stochastic transparency, which passes through with probability
  `1 − α`. This is the unbiased counterpart of blending.
- **Refractive surfaces**: full interfaces, with the same caustics rule as §9.5.
- **Fog**: when `Fog` is active (`density > 0`), free-flight distances are sampled analytically
  for the exponential-height medium, `σt(y) = density · exp(−heightFalloff · y)` at world height
  `y`. Extinction is grey, so a path that passes a segment keeps its throughput and one that
  scatters takes the albedo. The medium fills the world outside dielectric volumes and is
  unbounded, so the froxel gate measures froxel truncation too. Scattering events count as
  opaque bounces: the same NEE, Henyey–Greenstein phase sampling, and power-heuristic MIS between
  them. Shadow rays take the closed-form transmittance
  `exp(−σt(o) · t · (1 − e^{−a}) / a)`, with `a = heightFalloff · d.y · t`.
  Gates: Beer–Lambert transmittance per pixel (homogeneous, slanted and near-vertical rays in
  height fog) within 1 %, and single scattering of a directional light against quadrature within
  2 % (`renderer_reference_test.cpp`).
- **Local fog volumes** (§4.5): a ray meets each medium over one span, so a segment's optical depth
  is the sum of the global closed form and one closed form per volume. For the free flight, every
  medium draws its own distance and the nearest one scatters, with that medium's albedo and `g`.
  Independent media make this exact where volumes overlap, without tracking steps. Gates: the
  transmittance through a turned box and an ellipsoid with height falloff, and single scattering in
  two overlapping media, against quadrature (`renderer_fog_volumes_test.cpp`).
  The real-time path takes one quantile of the mixture's free flight instead (`fogFlightQuantile`):
  in closed form where a segment meets a single medium, by a 16-step bisection where several overlap.
- **Excluded**: the radiance cache, the denoiser, TAAU and particles. Particles are cosmetic and
  have no reference (§9.3).

It shares `bsdf.slang` and the samplers with the real-time path. Any difference a gate finds is
therefore a reuse, cache, denoise or upscale error, not a shading mismatch.

MCP `accumulate_frames` uses this mode.

### 3.4 Lights and photometry

`LightRecord` and the `Light` component gain the following:

| Field | Meaning |
| :--- | :--- |
| `radius` | Sphere radius for spot/point lights, in meters; 0 is a true point. Surface radiance is `L = I / (π R²)`, so `I` keeps its candela meaning as `R → 0`. Sampled by cone; BSDF hits use an analytic ray-sphere test |
| `angularRadius` | Directional lights; 0.267° default for the sun |
| `sun` | Marks the directional light that drives the atmosphere. At most one, validated at the schema/MCP boundary |
| `ies` | A cooked IES profile asset (§3.5). Spot and point only |
| `gobo` | A texture asset projected along the spot axis; multiplies intensity. Spot only |

**Sun disk**: limb-darkened radiance `L_0 · D(μ)`, with `L_0` normalized so that
`∫ L_0 D(μ) cos θ dω = E`, where `E` is the light's illuminance in lux.

**Emissive meshes**: every triangle of an instance whose material has non-zero emission is an
emitter, selected through the two-level table of §4.1. Rect-light proxy instances
(`kInstanceLightProxy`) are excluded, because the rect light samples them analytically. A rect light
with `camera = Hidden` gets no proxy instance at all: primary rays see through it, and every other
ray still finds the analytic rect.

### 3.5 IES profiles

The cooker parses IESNA LM-63-2002/2019, type C photometry, with all five horizontal-symmetry modes
(0°, 0–90°, 0–180°, 90–270°, 0–360°). It resamples the candela grid to 128 vertical × 64
horizontal entries, stored as R16F (16 KiB), plus the peak candela and the normalized solid-angle
integral `∫ profile/peak dω`.

A light's intensity is multiplied by `profile(θ, φ) / peak`. Its alias-table weight uses
`I · ∫ profile/peak dω`, not the file's lamp lumens.

Malformed files are rejected at the cooker boundary (`std::expected`). Tests cover truncated
files, negative values and non-monotonic angle tables.

## 4. Direct Lighting

### 4.1 Light selection

**Ownership rule**: ReSTIR DI owns every emitter for the diffuse lobe, and for the specular lobe
on non-mirror pixels. That means lights, emissive triangles, sun and sky; the finite ones go through
reservoirs, the sun and the sky through samples of their own (§4.2). Indirect paths (§5)
therefore add no emission and no sky on their first hit or miss. See §4.3 for mirrors.

**Selection** works on two levels.
1. Fixed probabilities pick the sun (0.25) or the sky (0.15) when present *(calibrate)*.
2. The remainder goes to a flux-proportional **alias table** (Vose) over the finite emitters:
   punctual (with IES weight), rect, and emissive instances. An emissive instance then picks one of
   its triangles through its mesh's alias table, weighted by object-space area.
   A quarter of the draws ignore the power and go to each shining emitter alike (`kEvenShare`, 2026-12-30):
   a small lamp is most of the light of what stands beside it, however little of the power of all lamps it
   has. One that opened between brighter ones was drawn once in a thousand samples there, and showed as
   dots.
   Cut-out emitters (§8.2) are in the table too (2026-12-30); a sample that lands in one of their holes
   carries no light. Before, only rays that hit them by chance found them: the lanterns of a bar lit nothing.
   Blended and transmissive emitters are still left to such rays.

This avoids mixing lumens and lux in one table. The mesh tables are shared by all instances of a
mesh and are rebuilt only when the set of emissive meshes changes; the CPU rebuilds the outer table
only when the emitter set changes. Positions are resolved on the GPU from instance transforms. The
table size thus follows unique meshes, not placed triangles: one flat entry per placed triangle
overran the staging budget on Stress-7b (#251). Under a non-uniform scale the
triangle weights are approximate. The pdf uses the same weights, so this costs variance, not bias.
Light ids number the lights first, then every instance's triangles (`EmissiveInstance`).

**Learned group selection (2026-12-22)**. NEE at secondary vertices (GI, specular and training
paths) took one selection sample. With the fixed probabilities a quarter of them went to a sun that
does not reach the room. Since 2026-12-30 the directional lights are outside the selection: each one, and
each that a mirror reflects to the vertex, takes a sample and a shadow ray of its own, as the image of a
sun in a mirror that turns was drawn rarely and lit whole rooms when it was. The one selection sample is for the sky
and the finite emitters. `common/light_mix.slang` keeps, per world cell, the mean light each group
(sky, finite) sent the cell's surfaces, shadows included:
- **Cells**: the radiance cache's key (§5.1) two levels coarser, 2²⁰ of them, hashed without a
  fingerprint. Each is one `uint`, a 10-bit log2 value per group (4 MiB, after the slots in the
  cache's buffer, cleared with it).
- **Selection**: 75 % in proportion to the means and 25 % by the frame-wide probabilities, so that a
  door that opens is noticed. Until every group present has a sample the frame-wide ones apply.
- **Bias**: none. The sample divides by the probability it was drawn with, and the MIS weight of an
  emitter found by a specular ray uses the same one. Races, hash collisions and stale cells cost
  noise only. As the table is updated without atomics, renders need not repeat bit for bit.
- **Results**, SDR RMSE of 16×16 block means (2 seeds): the slit-lit room 4.07 → 3.14 at frame 1,
  2.43 → 1.96 at frame 4, 1.81 → 1.52 at frame 16. A4 +0.2 ms, as more samples now need their shadow
  ray.
- **Rejected**: skipping the ReSTIR DI shadow rays of groups that bring a cell little light
  (`di_candidates` 1.59 → 1.65 ms: occluded rays are the cheap ones); four resampled candidates per
  finite sample, to favour near lamps (`gallery_night` −3 % error for +1.0 ms); the same table for
  the fog's NEE (no change in the fog gallery, which has one group).

**Within an emitter**:
- rect: spherical-rectangle solid-angle sampling (Ureña 2013);
- sphere: cone sampling;
- triangle: spherical-triangle sampling (Arvo). When `area / d² < 1e-2`, which is checked before
  any `acos`, it falls back to area sampling.
  - The threshold was `1e-4` until M2. GPU `acos`/`sin`/`cos` precision then biased the small
    solid angles, and the 1000-emissive-triangle scene rendered 8 % off.
  - ReSTIR DI area-samples every triangle (§4.2);
- sky: the importance map from §4.4;
- sun: cone sampling.

### 4.2 ReSTIR DI

Bitterli et al. 2020, in the GRIS formulation (Lin et al. 2022; Wyman et al. 2023 course notes).

Reservoirs hold samples of the finite emitters only: lamps and emissive triangles. The directional
lights and the sky are sampled apart from them (step 6).

1. **Initial candidates**:
   - Streaming RIS over `M_light = 4` light candidates plus `M_bsdf = 1` BSDF candidate, with
     balance-heuristic MIS weights. Each light candidate is itself resampled from 4 entries of the
     light tile, by their light at the receiver without its BSDF (2026-12-27): half of a closed
     emitter faces away, and few of 8 area samples of a lamp's mesh carried its light. All 16 entries
     count in the MIS weights. While a mirror turned beside a lamp, the noise of the lamp's light from
     one frame to the next was 0.33 SDR levels with 8 plain candidates, 0.16 with 16, 0.12 with 32,
     and is 0.15 now. On an L4 `di_candidates` takes 1.54 → 1.78 ms at 2304×1296. 8 candidates of 2
     entries each have the same noise and cost 0.1 ms more.
   - Pixels with roughness ≥ 0.5 take no BSDF candidate (§12 knob 3, applied in M2).
   - Where the denoiser holds fewer than 8 frames of direct light, a pixel takes 16 light candidates, each
     from a tile of its own (2026-12-27): a lamp that lit up was grainy for a second. In its first frame the
     noise of 8-pixel blocks fell from 2.35 to 0.74 SDR levels. One tile for the workgroup would give its
     pixels the same noise, which the filter cannot remove. They come in 4 groups (`kYoungShadowRays`,
     2026-12-30), whose winners each take a shadow ray before one is chosen: light through a gap was all or
     nothing in a frame. Four of five samples 2 px around must be that
     young (2026-12-28): with jitter the outlines of still objects always are, and cost every workgroup that
     they cross the 16 candidates.
   - `M_light` was 16 until M2 cut it to 8 for the A4 frame gate, at unchanged R-DI quality, and 8
     until 2026-12-27.
   - Light candidates come from **presampled light tiles** (Wyman and Panteleev 2021).
     - `di_presample` draws 128 tiles × 1024 candidates per frame from the §4.1 alias table.
     - Emissive triangles (area-sampled) are complete samples. `lights[]` keep only
       their index and selection pdf, and the receiver samples within them as in §4.1.
     - A candidate stands for 4 neighboring entries of its tile, which are as independent as any others, and
       is drawn by a proxy that leaves the BSDF out (`lightProxy`). The full incident light is evaluated for
       the chosen entry alone (2026-12-28: `di_candidates` 1.20 → 0.91 ms at 2304×1296, of which 0.73 ms
       remain without any light candidate; R-DI mean error 0.0103 → 0.0110).
     - Each 8×8 workgroup draws its 16 entries per pixel from one tile, so the emitter data it
       touches stays in cache.
     - Per-pixel candidates measured 3.8 ms at A4 1080p.
     - A stored sample of a triangle carries its emitter's double-sidedness in the lowest bit of its
       packed normal (`packEmitterNormal`), so evaluating it needs no search for its instance.
   - Target function `p̂`: the luminance of the unshadowed contribution.
   - The initial confidence weight is `c = 1`.
   - The light of one sample is bounded by `min(π, L / reflected)` over its solid angle, the geometry term times the
     area of its triangle or lamp (`boundedWeight`, 2026-12-31): no surface reflects more than the emitter's own
     radiance. Where an emitter touches the receiver, `1/d²` of an area sample has no bound, and single frames sparked
     by up to 189 SDR levels. For the same reason one NEE sample of an emissive triangle at a ray hit stands for at
     most 16π sr (`kMaxSampleSolidAngle`). Both lose a little light next to such contacts. Pixels that jumped by more
     than 25 levels within 950 frames beside a glowing frame, while a mirror turned (with the TAAU change of §7.2):
     795 → 8. From 2026-12-27 on the bound had held the whole weight, which also has the probability of the choice. Among
     many emitters a small lamp is seldom drawn and its weight large by right, so most of its light was cut off: in
     Bistro at night the wall under a sign's lamp had 106 of 194 nits, and has 156 now on a lighting grid with k = 4
     and 200 without one, whose filter carries the rest a few pixels further.
2. **Visibility reuse**: one shadow ray on the winner, skipped when the winner is the BSDF
   candidate, whose ray was already traced. If no winner is visible, `W = 0` and `c` is kept.
   - The ray is only needed when a reservoir is reused. Without steps 3 and 4, step 5 tests the
     winner (2026-12-25).
3. **Temporal reuse**. This step and the next run only with more than 128 effective emitters
   (2026-12-22):
   - The count is `(Σ power)² / Σ power²` over finite lights and emissive instances: how many equal
     ones would spread the power as evenly. The sun and the sky are not in the reservoirs and do not
     count, and neither do the triangles of one instance, so many separate lamps merged into one
     mesh count as one.
   - Below that, the candidates already find the lights that matter, and both steps are
     skipped: `di_reuse` only shades. SDR RMSE of 16×16 block means at 1080p, from before step 6,
     when the sun, the sky and the finite emitters had a winner each ("one winner": one for all):

     | View | Reuse | Frame 1 | Frame 4 | Frame 16 | Frame 64 |
     |---|---|---:|---:|---:|---:|
     | Room lit through a slit | one winner, reuse | 9.12 | 6.69 | 2.85 | 1.61 |
     | | on | 6.16 | 3.70 | 2.31 | 1.51 |
     | | off | 6.17 | 3.68 | 2.27 | 1.50 |
     | `gallery_night`, nearest 16 lamps | on | 2.56 | 1.44 | 0.89 | 0.77 |
     | | off | 2.60 | 1.47 | 0.89 | 0.76 |
     | nearest 64 | on | 4.68 | 3.10 | 1.93 | 1.41 |
     | | off | 5.09 | 3.18 | 1.92 | 1.40 |
     | nearest 256 | on | 8.51 | 5.89 | 3.93 | 2.78 |
     | | off | 10.24 | 6.07 | 3.91 | 3.02 |
     | all 1000 | on | 12.21 | 8.54 | 5.87 | 3.97 |
     | | off | 15.33 | 9.16 | 6.40 | 5.15 |

     With 1000 lamps and a strafing camera, reuse scores 6.6 and none 8.2. The A4 room of the R-DI
     gate reads p95 0.032 without reuse. With one winner it was 0.083 with reuse and 0.326 without.
   - A4 at a fixed 1080p internal size (`--perf --fixed-scale`): 9.2 ms without reuse and 12.2 ms
     with it; 11.8 ms with one winner and reuse. The rays of the other winners cost 0.3 ms.
   - Reusing only where the denoiser's previous record of the pixel is noisy (`σ > k · mean`,
     k 0.25–1) was rejected: as the choice depends on the samples, it biased the result (metals at
     frame 64: 2.5 → 10.3).
   - Reproject with surface motion; previous positions are rebased by `prevOriginDelta` (§7.1).
   - Valid if `|Δdepth| / depth < 0.1`, `n·n' > 0.9`, and `history_reset` is clear.
   - Confidence is capped at `c ≤ 20`, and at `c ≤ 2` where the previous frame's age of
     dynamic direct light (`dn_dynamic`, §6.2) is above 0: a history that found its light occluded by a moving instance
     otherwise diluted the light it uncovers for 20 frames, a dark trail behind the shadow. The cap
     follows the age of earlier frames, not this sample's own occlusion, which biased penumbrae
     bright.
   - Test the current winner's visibility at the reprojected receiver (binary, as in step 4).
     Jitter moves even a static camera's samples across shadow edges. Giving the previous
     reservoir weight for a sample it could not see darkened the lit side. In the M6 opaque
     control (#58), this ray raised the TAAU floor's direct-only ratio from 0.958 to 0.997.
   - Reservoirs are dropped when the list of emitters changes, which renumbers the light ids.
     A new orientation or scale of an emissive instance rebuilds the alias table but keeps them.
   - A sample on a moving instance keeps its barycentrics and moves with its triangle
     (`followEmitter`); the previous receiver still weighs it where it was. A sample left behind
     lit the room from the emitter's old position.
4. **Spatial reuse**: one pass with 2 neighbors in a 30 px disk (per-frame rotated), using the same
   similarity test and confidence-weighted **pairwise MIS** (`O(K)` target evaluations).
   - Each reservoir holds only samples visible from its own pixel, so the canonical sample's pairwise
     terms test its visibility from each neighbor: one shadow ray per valid neighbor (§17 Q1).
   - Without that ray, the MIS weights credit neighbors with samples they cannot hold. This measured
     a mean error of 17.8 % on the 1000-emissive-triangle scene.
   - Neighbor samples need no extra ray; the final ray tests them.
   - Mirror pixels skip DI specular (§4.3).
5. **Shade**: one final visibility ray.
   - An occluded result keeps its confidence and drops its sample before it is stored as history.
   - The result is split into demodulated diffuse and specular, and the hit distance is the
     distance to the light sample (directional and sky: `1e4`).
6. **Directional lights and sky** (`di_reuse`, 2026-12-25), with no reservoir and no reuse:
   - Every directional light takes one sample on its disk and one shadow ray. Outside its penumbra the
     result has no noise. Several such lights cost one ray each.
   - Directions on a disk follow its limb-darkened luminance (the green channel of §3.4), and each brings
     the illuminance of the whole disk (2026-12-26). Uniform directions, weighed by the darkening, left
     20 % of noise per sample on every sunlit surface, and the denoiser turned that into a slow, coarse
     pattern of 0.6–0.8 % between 4 and 16 pixels in the diorama's garden at 4K; now it is 0.03–0.12 %.
     Two approximations: penumbrae lose the difference of the darkening between the channels, and a disk
     of radius `R` is dimmed by `0.22 R²`, which is 5e-6 for the sun.
   - **What the first rays met** (2026-12-29, #538): the opaque instances that blocked the first ray to each
     of the first 3 directional lights are kept for the next frame (`DiBlockers`, 12 B per pixel, behind the
     `DiHistory` array of the same buffer), for the restart in §6.2. These rays draw from a stream of their
     own (`kRandomDiDirectional`), so that the next frame can repeat them from their seed.
   - **Penumbrae** (2026-12-26, #494): one ray per frame is noise of 0 or 1 there. Light thrown by mirrors
     (§4.7) has the penumbra of its whole way, several pixels wide, and its edge was ragged while a mirror
     turned and shimmered at rest. So the first rays of each 8×8 group vote. Where one of the first 8
     lights has both lit pixels and pixels in a penumbra of at least 2.25 px, every pixel of the group
     takes 7 more rays for it (3 until 2026-12-30), spread by the R2 sequence. If the light or what blocks
     it moves, any edge counts, however narrow, and those rays start from points all over the pixel: TAAU
     drops its history there and has no frames to smooth the edge with. The vote hangs on 64 pixels and so hardly on a
     pixel's own first ray. On a lighting grid (§6.4) only light or blockers that move bring the further rays: the
     histories average the rest. Glossy receivers and those with subsurface scattering keep one ray. In a
     penumbra of 12 px, frame 3 after a reset is off by 6.5 % of the lit side (RMS), and by 23.7 % with one
     ray. `di_reuse` stays at 0.65 ms in the showcase game (2304×1296 internal).
   - The sky takes one shadow ray towards the winner of 4 samples of its importance map (§4.4). Its light
     goes to the `diffuse` and `specular` signals (§6), as it is as noisy as indirect light.
   - The sky's ray does not mark its pixel dynamic (§6.2). Under an open sky some ray meets a mover
     nearly everywhere, and what the mover hides there is little.
   - Until then sun, sky and lamps were resampled into one sample per pixel. Outdoors that made direct
     light noisy: about a tenth of the pixels drew no sun candidate. The marks of the sky's rays cut the
     history of 70–78 % of the image to 3 frames. A running figure had a frayed shadow on a blotchy
     floor.
   - Diorama, 4K, High, scale 0.75, FSR 3, 165 fps, SDR levels against Converge. "After" includes the
     ground light of §5.2 and the shorter dynamic history of §6.2:

     | Block RMSE (8×8 / 16×16) | Before | After |
     |---|---:|---:|
     | Garden, running (5.6 s) | 3.01 / 2.85 | 1.04 / 0.72 |
     | Study (34 s) | 0.98 / 0.73 | 0.72 / 0.47 |
     | Study (45 s) | 0.89 / 0.68 | 0.69 / 0.46 |

   - `di_candidates` 2.76 → 1.36 ms, `di_reuse` 1.20 → 2.53 ms; the frame 19.7 → 19.4 ms (median).

**Gate R-DI**: runs with the denoiser and TAAU off, at 480×270.
- Average Temporal-mode frames 64–1087 of a static camera.
- Compare against Converge at 4096 frames, on the A4 scene and on a 1000-emissive-triangle scene.
- Pass *(calibrate)* if:
  - mean luminance error ≤ 3 %;
  - p95 per-pixel luminance error ≤ 15 % (this catches contact-shadow darkening);
  - mean LDR-FLIP ≤ 0.04;
  - no NaN or Inf pixels.
- The visibility-aware canonical terms (step 4) replace the earlier fallback of one extra ray on the selected neighbor.

### 4.3 Mirror and forward-shaded exceptions

**Mirror pixels** (`roughness < 0.035`): material evaluation floors roughness at 0.03, so every
surface at the floor (authored `r ≤ 0.03`) is a mirror. A GGX lobe that narrow (α ≈ 1e-3) cannot be
VNDF-sampled in f32: `1 − (n·h)²` is quantized about as coarsely as α², so a sample's `f / pdf` can
be off by several times on scattered pixels (M4 finding).
- DI shades only the diffuse lobe.
- `spec_trace` (§5.3) traces the exact reflection and includes emission and sky at the hit, with
  no MIS because no other estimator covers that lobe.

**Glossy sky** (`0.035 ≤ roughness < 0.3`, base or coat lobe): DI evaluates sky samples without
these lobes, and `spec_trace` adds the sky on a miss of its VNDF ray instead. A sky sample drawn
by the sky's own radiance rarely lands inside a narrow lobe, so DI's estimate of that reflection
was the main remaining variance on smooth metals after 256-frame means (gallery_metals). Suns and
emitters stay with DI: their small solid angle suits light sampling. No MIS is needed, as each
estimator covers a disjoint part of the integrand. The cutoff must not exceed the spec_trace
cutoff (§5.3).

An environment map can hold a sun of its own, which the VNDF ray meets by chance alone: its highlight on
smooth metal was a scatter of fireflies. With a map, DI keeps these lobes for its sky samples and both
estimators take their power-heuristic share, from the density of DI's four sky candidates
(`glossySkyPdf`) and of the lobe (2026-12-26, #233). The uniform and the physical sky stay with the split
above.

**Forward-shaded fragments** (§9) cannot read the screen reservoirs. They run RIS with `M = 4`
over §4.1, plus one shadow ray.

### 4.4 Physical sky and aerial perspective

**Model**: Hillaire 2020, with its Earth defaults (per meter).

| Component | Value |
| :--- | :--- |
| Rayleigh scattering | (5.802, 13.558, 33.1)·10⁻⁶; density scale height 8 km |
| Mie | Scattering 3.996·10⁻⁶, absorption 0.444·10⁻⁶ (extinction 4.440·10⁻⁶); scale height 1.2 km; phase `g = 0.8` |
| Ozone absorption | (0.650, 1.881, 0.085)·10⁻⁶; tent profile centred at 25 km with 15 km half-width |
| Geometry | Ground radius 6360 km, atmosphere 100 km, ground albedo 0.3 |

These coefficients are defined at Rec.709-like wavelengths. The LUTs are therefore computed in
Rec.709 primaries, and only the *output radiance* is converted to Rec.2020. The coefficients
themselves are never transformed, because a primary matrix applied to an extinction rate is
physically meaningless.

**LUTs and dirty triggers**:

| LUT | Size | Recomputed when |
| :--- | :--- | :--- |
| Transmittance | 256×64 | The atmosphere changes |
| Multiple scattering | 32×32 | The atmosphere changes |
| Sky view | 192×108 | The atmosphere, the sun, or the camera altitude changes (> 10 m) |
| Aerial perspective | 32×32×32 | Every frame in which the camera or sun moves |

**Sky importance map**: a power-of-two 128×64 map in uniform `(φ, θ)` over the upper hemisphere,
resampled from the sky-view LUT on every sky-view update. Its value is `luminance · sin θ`, and the
solid-angle pdf divides by the `sin θ` Jacobian. Samples are warped hierarchically through the mip
chain. The ground below the horizon is an opaque albedo plane and is not sampled;
rays that miss the scene bring its light (§5.2).

**Environment map**: `Environment.mode` is `Uniform`, `Atmosphere` or `Map`; Uniform mode stays for the
furnace tests. A map is an equirectangular image (`map`, linear Rec.709 in the file) times `strength`.
Its center is +X, +Z is a quarter of its width to the right, and `rotation` turns it about +Y; a
Blender world with the same image looks alike once its axes are converted (`+Z` up to `+Y` up). Light
selection treats it as the sky: an alias table over 512×256 cells of equal angle, weighted by mean
luminance times solid angle, picks a cell and a uniform direction in it, so its pdf is constant per
cell. The mean takes in one texel around the cell, which keeps the pdf above zero wherever the
filtered image is. Unlike the atmosphere, the samples cover the whole sphere. A map has no sun disk, no
aerial perspective, and no shadow of its own beyond what the sky's rays bring; the sun of a scene that
needs a sharp shadow is a light.

Aerial perspective is applied in `remodulate` and `translucent` to surfaces;
sky pixels already include it.

### 4.5 Froxel volumetric fog (quality-gated)

- **Grid**: default High at 160×90×64, Medium at 80×45×64, or Ultra at 320×180×64. Select the
  grid at renderer creation (`RendererDesc::fogGrid`, or `kagami_mirror0 --fog-grid
  ultra|high|medium`). All spread their slices alike between two distances, `n` and `f` of
  `FrameConstants::fogRange`: `distance(w) = (s + n) · ((s + f)/(s + n))^{w/N} − s` with `s = 1 m`. The
  global fog takes 0 to 100 m. With local volumes alone (`froxelRange` in `fog.cpp`) the slices cover the
  distances where these lie, at most 100 m, and the first slice covers the empty way there. Both ends are
  rounded outwards to a quarter of a doubling of `s + distance`, because every change resamples the history,
  which is read with the range it was made with (`prevFogRange`). Before (2026-12-26), a room seen from 12 m
  away had 13 of the 64 slices, each 1 m deep, as deep as its light shafts are wide. Each froxel stores
  its source towards the camera, `albedo · ∫ p L_in` (exposed; alpha: frames in its history),
  and the luminance bands 0 and 1 of `albedo · L_in` from its NEE samples (xyz: band-1 vector,
  w: band 0) and from its indirect ray (the indirect and multiple scattering), each in a
  ping-pong Rgba16F volume (the indirect bands: 14.7 MB for both at High).
  Ultra quarters the screen footprint of a froxel, which mainly sharpens shaft edges. In the
  gallery fog room (Temporal256 against the 4096-frame Converge reference) it scores RMSE 4.59
  (+1.87) against High's 4.71 (+2.01); the shaft's left edge drops from +9.8 to +6.9 SDR levels,
  with the wall blotches unchanged (0.47 / 0.56). Temporal64 is unchanged (6.03 against 6.01).
  It costs `fog_inject` 2.62 ms (High 0.78 ms), `fog_integrate` 0.14 ms (0.06 ms) and 157 MiB
  more texture memory (210 MiB in that scene) on the RX 7900 XT; the M7 gate scores 0.0543 and
  backlit 0.107. Doubling the slices to 128 changed the edge by 0.3 levels and was dropped;
  without the source filter the Ultra edge reaches +5.0, the rest of the gap being the froxel
  footprint itself.
- **Participating medium**: the `Fog` resource (density, height falloff, albedo, Henyey–Greenstein
  `g`). The extinction is the closed form of §3.3 everywhere; only the in-scattering is volumetric.
- **Local volumes**: up to 32 `FogVolume` components (`FrameDesc::fogVolumes`), each a medium with the
  fields of `Fog` inside the unit cube of its transform or the ellipsoid in it. The density is that at
  the height of the center. They work with the global fog off, and where media overlap they add up.
  Rays use the media one by one (§3.3), but a froxel holds one source. Towards the camera it takes each
  medium's albedo and phase function; its luminance bands, which serve the other directions, take the
  mean albedo by extinction and the mean `g` by scattering. A froxel near a volume but outside it takes the
  medium of that volume, up to two cells away, as trilinear lookups and spans that cut a cell's
  corner read it; farther out, froxels hold zero and cost no rays. Volumes have hard edges: a cell
  that an edge crosses has the exact extinction, while its source is as coarse as the grid.
  Beyond 100 m, where the in-scattering continues with the last slice's source, a last-slice froxel
  without a medium of its own takes its light at the middle of the scattering behind it.
- **In-scattering** (`fog_inject`, after `cache_resolve`): per froxel per frame, at a jittered
  point, one sample of each directional light and of each mirror light (§4.7) that reaches the point, one
  NEE sample of the other emitters (two in a scene without directional lights), all with shadow rays (which
  include the fog's transmittance), plus one indirect ray, drawn half from the phase function towards the
  camera and half uniformly (one-sample MIS: the camera source and the bands both keep weights
  of at most 2; the phase alone gave the bands weights up to 6.4 backwards at g = 0.6). That ray
  takes a free-flight distance in the medium. If it scatters before its hit, it reads the previous
  frame's source there (multiple scattering through feedback; outside the volume see the fog cells
  below). Otherwise it takes the hit's direct
  light plus its indirect light (`vertexIndirect`, §5.1, a full path where the cache does not know
  the cell), or the environment on a miss. A froxel with at most 16 updates in its history follows
  the ray through up to 7 scattering events instead, each with one NEE sample, because the source
  it would read does not hold that light yet. Without any previous volume the ray takes up to 24. A point behind its pixel's surface whose segment to
  the camera first meets the back face of a one-sided surface is inside a solid or under the
  ground, in its shadow: it moves just outside that surface, so lookups beside the surface
  (trilinear, or clamped to the frustum edge) read lit air. Without this, the shadowed cells
  darkened the GI lookups next to the ground. A point behind its pixel's surface but still in the
  surface's slice is redrawn between the slice start and the surface (its depth jitter, known to
  lie past the surface, renormalized): the camera only integrates that part of the slice, and
  behind a wall the rest is other air (outdoors, in sunlight, behind the gallery fog room's walls).
- **Temporal blend**: `max(4/(n+3), 0.05)`, with `n` the number of updates in the history, capped
  at 80. Early samples lack bounces that arrive through the fog and the radiance cache. Counting
  the previous `n−1` updates at a quarter of their weight gives the newest sample weight 1 on
  reset and reaches the same steady blend at update 77 (17 for hidden cells at 0.2). The source
  is reprojected through `prevViewProjection` from the center of the froxel; rejected outside
  the previous froxel volume and on history resets. Only the lighting sample is jittered. The
  volumes lie on the unjittered screen grid: inject and integrate cast `cameraRay(uv·extent −
  jitter)`, and lookups shift a pixel's `uv` by `+jitter/extent`, so the TAA jitter does not move
  the cells between frames against the unjittered `prevViewProjection`. Stores clamp to
  `kMaxSignal` (the luminance bands scale uniformly, keeping their direction). Where the light of a moving
  mirror shines, or did in the previous frame, the history counts as at most 17 updates.
  Reprojecting along the jittered ray mixed neighboring columns on every frame, even with a
  stationary camera, spreading the shaft into shadow. Read at
  the jittered depth, the trilinear history blended in the next slice. Behind a wall that slice is
  other air, and in the gallery fog room the sunlit air outside leaked into the wall cells' history
  at 95 % a frame. It was the "+10 left of the shaft" and the bright creases. Decomposed against
  `reference_pt` (camera-segment scattering only, sun NEE only), the camera column left of the
  shaft carried 14 to 18 SDR levels of sunlight that the reference does not have.
  A moving camera reads the history between the cell centers, and the same mixing came back, a little
  more on every frame (2026-12-26). So the sign of `w` in the camera source marks the cells behind every
  surface of their column, and a cell carries on only the taps on the side of the nearest one,
  and none without a medium (away from every local volume). Fog
  gallery, camera strafing at 1 m/s, SDR RMSE of 16×16 block means against Converge:

  | Frames in motion | 15 | 30 | 45 | 60 | 75 | 105 |
  |---|---:|---:|---:|---:|---:|---:|
  | density 0.02, trilinear | 1.79 | 2.24 | 2.30 | 2.54 | 2.64 | 2.81 |
  | density 0.02, one side | 1.80 | 2.29 | 2.02 | 1.92 | 1.81 | 1.71 |
  | density 0.12, trilinear | 3.17 | 4.25 | 3.61 | 4.25 | 4.78 | 5.77 |
  | density 0.12, one side | 3.26 | 4.52 | 2.96 | 2.60 | 2.57 | 2.67 |

  Cubic weights on top gained at most 0.2 more and are left out. A still camera is unchanged.
  For moving cameras (2026-12-26, #308), `previousCell` matches the current cell's side (`front` vs
  `behind`) instead of trusting the previous frame's nearest tap, `centerPoint` clamps its depth to
  `tileFar` for front slices so a surface crossing a slice does not reproject behind the wall, and
  the blend rate rises with froxel-space parallax (`clamp(0.05 + 0.15 · moveCells, 0.05, 0.35)`),
  leaving still cameras unchanged (`moveCells = 0`). `gallery_fog` 105-frame strafe 16×16 block
  RMSE fell from 2.86 to 1.90 SDR levels, and the wall-leak test fell from 7e-5 to 1.6e-5.
- **Hidden froxels** (`fog_tiles`, before `fog_inject`): per froxel column, the farthest surface
  over its pixels, unprojected from the depth buffer (sky: infinite). A froxel more than one slice
  behind the farthest surface of its 3×3 column neighborhood cannot reach the camera, but GI,
  specular and multiple-scattering lookups still read it, so it is not skipped: it updates on one
  frame in 4 (phase per slice, so whole waves skip) at a 0.2 blend, the same convergence time,
  and carries the reprojected history on the other frames.
- **Integration** (`fog_integrate`): front to back per froxel column, into in-scattering and
  transmittance at each slice's far end. `dn_compose` (Temporal) and `spatial` (Mean) apply it
  to surfaces and the sky. Beyond 100 m the transmittance is the closed form and the
  in-scattering continues with the last slice's source. This is the only path for god rays.
  A 5×5 binomial filter suppresses froxel-sized blotches on walls. Within each slice, discard
  taps whose camera-source luminance differs from the center by more than a factor of five,
  then renormalize. This keeps the filter from spreading bright shafts across shadow edges.
  A tighter 3:1 cutoff raised the back-wall blotch score to 0.60. No extra volume is needed.
  A young froxel's few samples are heavy-tailed, and the cutoff kept each outlier as a dot in front
  of the walls (2026-12-22). So the ratio doubles for every 8 updates a froxel has fewer than 64;
  ending an open cutoff at once at 16 updates brought the dots back at that frame. Below 16 updates
  the taps also lie twice as far apart, odd slices filling the gaps of the even ones. Fog gallery,
  RMSE of 16×16 block means: 6.7 → 5.5 at frame 4, 2.1 → 1.8 at frame 16. The rest at frame 4 was a
  dark bias (−5.0 levels), which the next item removes.
  An old froxel has outliers too (2026-12-26, #494): in a dark room, few indirect rays that hit a small
  sunlit patch also sample the sun there, and one that did left a froxel far above all others for dozens of
  frames, which the cutoff kept as a dot. So the center is first capped at twice the second brightest of
  10 neighbors: the 8 in its slice and the ones before and behind it. The froxels of a light shaft
  have neighbors on two sides, also where it runs along the view. The largest flash in such a room fell
  from 5.1 to 1.1 times the mean; the mean light of the showcase game's room moved by less than 0.1 %.
  `fog_integrate` moves from 0.106 to 0.136 ms there.
- **Steady shafts (2026-12-26)**: the fog of the showcase game shimmered slowly in its light shafts. Two NEE
  samples drew among the moon and its mirror images at random, and the points of a froxel as deep as a shaft
  is wide were in the light or not. The history turned both into slow noise. Standard deviation over time of
  32×32 pixel blocks, 8-bit levels, 4K at scale 0.6, one cabinet, on an NVIDIA L4:

  | | Shafts | Mirrors | `fog_inject` |
  |---|---:|---:|---:|
  | no fog | 0.24 | 0.25 | |
  | before | 0.71 | 0.42 | 0.70 ms |
  | each directional light | 0.50 | 0.39 | 0.69 ms |
  | and the slices where the fog is, and 8 fog taps in mirrors | 0.31 | 0.24 | 1.06 ms |

  A history three times as long, on top of the second step, reached 0.35 only, and changes of the light would
  take three times as long to show. Shorter slices cost rays: more froxels lie in the fog.
- **Half-rate indirect rays (2026-12-27)**: the indirect ray is three quarters of `fog_inject`. A froxel with 64
  updates traces it every second frame, at twice the weight, and only follows it through more scattering events
  in fog denser than 0.1/m. The slices take turns: a pattern within the slices saved less than half as much,
  because the rays of a group end together. Rays that find a sunlit patch by chance also count twice, so a ray
  added at most 300 times the froxel's indirect light so far (tightened below). RX 7900 XT:

  | | `fog_inject` (`gallery_fog`) | Shaft shimmer | Flashing blocks, dark room, 24 runs |
  |---|---:|---:|---:|
  | every frame | 1.78 ms | 0.0061 | 119 |
  | every second frame | 1.32 ms | 0.0076 | 322 |
  | and the limit | 1.32 ms | 0.0076 | 45 |

  The limit takes 0.4 % of the light of the dark room, whose fog is lit by one small patch.
- **Shaft maps (2026-12-27)**: a shaft narrower than a few froxels showed their grid and their noise. In
  Temporal frames whose fog is local volumes alone, the light that the fog scatters to the camera from up to 2
  directional lights and from all mirror images comes from maps instead (`light_shafts.slang`). Fog
  everywhere has no bounds that a map could cover, so it keeps the froxels.
  - `shaft_maps` traces a grid of rays along each light: 1024² across the volumes for the light itself, 256²
    across the last mirror for an image. A texel holds how much light passes the plane of the map, how far it
    goes, and the first glass on the way with its tint.
  - `dn_compose` integrates along the view ray of each pixel, in steps of 0.3 m and at most 64 per light. The
    steps are 0.15 m where TAAU may drop its history (`dn_dynamic` marks) and without an upscaler: their noise
    showed as grain on moving light. No
    ray and no random number of a froxel is left in a shaft.
  - `fog_inject` keeps a second source volume without that light (`fog_soft`), which `fog_integrate` reads.
    The first one still serves GI, glossy reflections and multiple scattering. The soft light takes the wide
    filter of young froxels at every age, and `applyFroxelFog` reads the result with a cubic B-spline, as
    linear filtering shows the grid.
  - Mirror pixels (2026-12-28) read the soft volume and add the shafts from the maps too, along the reflected
    ray in `spec_trace`. Read from the first volume, the shafts were blobs that crawled over the glass, and too
    dark. Showcase game, 1080p at scale 0.6, glass against 1500 Converge frames: night room 5.03 → 5.30 nits
    (reference 5.37), room with three mirrors 7.54 → 8.31 (8.32).
  - While nothing in the scene moves (`kFrameDynamicLighting` is clear), the soft light blends at 0.02 instead
    of 0.05.
  - A froxel draws 8 samples of the lamps and the sky and traces one, in proportion to their light at its
    point. With one draw a lamp that lit up left blobs around it for a second (block noise 5.4 → 1.2 levels).
  - Showcase game, 4K at scale 0.6, RX 7900 XT: noise in a shaft 0.263 → 0.070 levels, on the wall behind it
    0.188 → 0.060, both between seeds whose histories overlapped, so the true values are up to twice as
    large. The maps and their integration cost 1.4 ms, most of it in `dn_compose`.
- **Lamps that light up, and glowing dots (2026-12-30)**: the light without shafts has a history length of its
  own (`fog_soft`, w).
  - While the power of the lamps changes (`kFrameLampsChanged`) it is capped at 17 updates, and up to 34
    updates a froxel draws 32 samples of the lamps instead of 8. A beam that moves no longer shortens it: with a
    short history each ray that found the sunlit patch by chance left a ball of light behind the beam.
  - From 12 updates on, a ray to a lamp or an indirect one raises the light of a froxel by at most 3 times what
    it holds plus 0.1 in exposed luminance (`rayShare`). A limit of 1 and 0.02 took 1 % of the light of a room;
    this one takes none that could be measured. A lamp that lights up reaches the fog a few frames later.
  - Showcase game, 1080p, a mirror that turns. Blobs are spots whose mean over 15×15 pixels
    differs by more than 5 % between two seeds, dots single pixels that outshine their surroundings in one frame; per frame, for all changes of this date together:

    | | Blobs | Dots | Sum of passes |
    |---|---:|---:|---:|
    | room with a lamp | 10.3 → 3.1 | 22.3 → 4.6 | + 0.9 ms |
    | room with three mirrors | 8.5 → 3.2 | 18.3 → 2.0 | |

- **First frame after a reset (2026-12-23)**: `cache_update` takes the in-scattering of its training
  segments from the previous frame's volume. After a cut there was none, so the first cells were
  trained in dark fog: raw GI had 75 % of its settled energy at frame 1, and the histories carried
  that on. Without a previous volume the fog passes now run before `cache_update`, which reads this
  frame's volume. Fog rays follow whole paths where the cache is empty (§5.1), so the fog itself
  does not start dark. Raw GI has 91 % at frame 1, and 92 % with 24 scattering events instead of 7.
  The two frames after a cut take about 4 ms more in total, later ones nothing. Fog gallery,
  RMSE of 16×16 block means (bias in SDR levels):

  | | Frame 1 | Frame 4 | Frame 16 | Frame 64 |
  |---|---:|---:|---:|---:|
  | cache first | 15.35 (−13.8) | 5.73 (−5.0) | 1.83 (−1.1) | 1.06 (−0.2) |
  | fog first | 5.46 (−4.1) | 2.13 (−1.1) | 1.35 (+0.2) | 1.03 (+0.1) |

  Gallery view 10 at 1920×1080, Temporal256 minus Converge4096 in SDR levels. The edge is
  the 16×16 mean at (x=940, y=600); wall scores are the 3–24 px band-pass standard deviations.

  | history ray / filter | edge | RMSE | left / back wall |
  |---|---:|---:|---:|
  | jittered / binomial | +22.3 | 5.67 | 0.48 / 0.57 |
  | jittered / none | +19.8 | 5.61 | 0.49 / 0.65 |
  | centered / binomial | +16.1 | 5.49 | 0.47 / 0.55 |
  | centered / none | +8.6 | 5.45 | 0.52 / 0.88 |
  | centered / 5:1 binomial | +11.2 | 5.45 | 0.47 / 0.55 |

  At Temporal64 the edge improves from +15.5 to +2.4, but whole-frame RMSE rises from
  6.74 to 6.88. At Temporal256 the point at (x=700, y=600) moves from +5.1 to +4.5.
  M7 mean FLIP is 0.05509 / 0.05505 (High / Medium), 0.11534 backlit (High). On the
  RX 7900 XT, `fog_integrate` moves from 0.036 to 0.060 ms.
- **Lit by the fog**: GI hits and misses, and specular-trace segments, add the segment's
  in-scattering `(1 − T) · S`. `S` is the froxel source at a random free-flight distance on the
  segment, or the fog cell of a point outside the frustum (next item). Mirrors take the mean of 8 quantiles
  of the distance instead, as nothing filters their noise; the median alone showed the noise of single froxels. Multiple-scattering feedback and cache training read the source
  the same way. The bands give it its direction, in the color of the camera source:
  - The NEE part takes its phase along the segment: an isotropic part plus one light along the
    band-1 vector with the same band 1, exact for a single directional light.
  - The rest (indirect and multiple scattering) is a Henyey–Greenstein lobe around its band-1
    vector `b` with the mean cosine `c = |b| / (3 l0)`. The phase function convolves it to a lobe
    of asymmetry `g · c`.
- **Fog cells (2026-12-23)**: most of the air of a room is outside the camera's frustum, but GI
  rays, training segments and fog rays scatter there too. They used to read the volume's edge, so a
  room with its lamp in view settled too bright, and one with glowing walls too dark. These points
  now read fog cells of the radiance cache (§5.1). A fog ray that scatters outside the volume does
  not stop there: it takes an NEE sample and goes on, which estimates the light of that cell. A cell
  is 0.2 m wide up to 8 m from the camera and holds the scattered light and its luminance band 1, for
  the same lobe as above. A point without a cell still reads the edge. Closed 6 m room, Temporal768 mean luminance
  over Converge512 (density per meter / albedo; with albedo 1 and glowing walls the reference
  stays within 0.3 % of the same room without fog, as it must):

  | | 0.05 / 1.0 | 0.3 / 1.0 | 0.3 / 0.95 | 0.3 / 0.5 | 0.3 / 0 |
  |---|---:|---:|---:|---:|---:|
  | lamp, edge | 1.057 | 1.228 | 1.242 | 1.105 | 1.003 |
  | lamp, cells | 0.985 | 0.921 | 0.953 | 0.985 | 1.003 |
  | glowing walls, edge | 0.983 | 0.898 | 0.913 | 0.964 | 0.999 |
  | glowing walls, cells | 0.984 | 0.917 | 0.950 | 0.992 | 0.999 |

  Dense fog of high albedo is still too dark for long (0.95 at frame 3000 for 0.3 / 1.0): light
  scatters there dozens of times, each time through a history, and it starts at 0.55. On a cache miss
  the continued path takes the fog's extinction in its shadow rays but no in-scattering.
  With stochastic f16 rounding in `fog_inject` and `cache_resolve`, keeping `cache_resolve`'s
  sample cap at `kCacheMaxSamples` while `kFogNewWeight = 4`, and extra multi-scatter events in
  high-albedo fog (`maxAlbedo > 0.7`: 2 events for half the rays of `fog_inject` above 0.1/m, 7 for young fog
  cells / 4 for settled high-albedo fog cells in `fog_cells`), 0.3 / 1.0 reaches 0.969 by frame 768
  on NVIDIA L4 with no cost when fog is off (2026-12-26, #308).

  Fog gallery, SDR RMSE of 16×16 block means (bias) at frame 768:

  | edge | 0.4 m, no direction | 0.1 m, no direction | 0.4 m | 0.2 m | 0.1 m |
  |---:|---:|---:|---:|---:|---:|
  | 1.29 (+0.26) | 1.53 (+0.40) | 1.31 (+0.12) | 0.92 (+0.17) | 0.82 (−0.07) | 1.05 (+0.04) |

  Large cells leak sunlit air through the walls, small ones are often empty, and without band 1 the
  sun's forward scattering is lost.
- **Cells on request (2026-12-26)**: a cell was trained only by the fog rays that happened to pass
  through it, which in a room are few and unevenly spread. After a cut in the fog gallery to a view
  with the sunlit air at its back, lookups found no cells and read the volume's bright edge for
  hundreds of frames (#308). Now each lookup leaves its point in one of 65536 slots (1 MiB, at the end of
  the cache's buffer), chosen by a hash of the point. A second dispatch of `fog_inject` takes one
  NEE sample and one uniform indirect ray at each and deposits them. A cell with 32 samples no
  longer takes those of the rays that pass through. The fog's own rays have half of the slots for
  themselves: the dispatches run at the same time, so slots shared with other passes would make the
  result depend on their order. NVIDIA L4 at 1440p output, mean SDR error of the fog gallery turned
  2 rad left after a cut (mean of 4 seeds):

  | frame | 4 | 16 | 64 | 120 | 300 | 1000 |
  |---|---:|---:|---:|---:|---:|---:|
  | rays passing by | +1.90 | +6.13 | +6.50 | +4.65 | +1.67 | +0.98 |
  | requests | +0.75 | +1.23 | +0.60 | +0.51 | +0.82 | +1.02 |

  In the gallery's own view the RMSE at frame 1000 went from 0.92 (+0.33) to 0.78 (0.00), and the
  densest closed room (0.3 / 1.0) from 0.959 to 0.950 at frame 768. `fog_inject` costs 0.26 ms more
  (2.54 → 2.80 ms and 3.25 → 3.51 ms), nothing without fog. Rejected: 16384 requests (0.05 ms, but
  slower to converge); taking only requests from 8 samples on (+1.4 at frame 1000); 0.1 m cells
  (−3.8); larger cells beyond 8 m (+0.3); a second cell for the NEE light (darker, four lookups).
- **Cost of the cells** (before requests): `fog_inject` 0.96 → 1.26 ms in the fog gallery and
  `gi_trace` 2.00 → 2.16 ms; frames without fog cost the same as before. Following the ray in every
  pass that reads the fog, without cells, gave the same light but took `gi_trace` from 2.6 to 7.4 ms
  on A4, even without fog.
- **Fog-lit surfaces** (`cache_update`, §5.1): each training segment is attenuated by the fog and
  adds the previous frame's froxel source along it, so the cache, and through it the fog's own
  indirect rays and every secondary GI bounce, holds the light that sunlit fog throws onto
  surfaces. Without it the surfaces of the gallery room were 10 SDR levels too dark.
- **Bias and warm-up (2026-12-22)**: the gallery fog room converged too bright. Three errors had
  partly cancelled:
  - A fog ray that ended on a surface whose cell the cache did not hold returned no indirect
    light. It now continues the path.
  - That loss was masked by scaling the rest up to its value towards the camera, by at most 2,
    in every direction. The rest was the plain band-1 lobe `l0 + g · b · u`, which flattens a
    forward peak (0.10 at the M7 gate). The lobe above keeps the peak, so nothing is scaled.
  - Always reading the median free flight overlit a closed room with a light shaft by 2 %.

  The fog and the cache also feed each other, so both keep early samples that lack bounces. While
  the fog is active, `cache_resolve` gives new samples 4 times the weight of old ones, as the
  froxel history does. Gallery view 10 at 1920×1080, SDR RMSE of 16×16 block means against
  Converge, and the bias:

  | | Frame 4 | Frame 16 | Frame 64 | Frame 512 | Bias at 512 |
  |---|---:|---:|---:|---:|---:|
  | before | 13.5 | 7.07 | 2.82 | 4.38 | +3.78 |
  | after | 6.8 | 2.27 | 1.09 | 1.29 | +0.31 |

  The M7 gate went from 0.055 to 0.023.
- **Converge** frames skip the froxel passes; `reference_pt` traces the fog itself (§3.3).
- **Cost of local volumes** (NVIDIA L4, `gallery_fog`, 1440p output at render scale 0.5, volumes spread over
  the view so that most rays cross several). Every segment of every ray tests every volume, so the cost
  grows with their number, outside the fog passes too:

  | Local volumes | `fog_inject` | `fog_integrate` | GPU frame |
  |---|---|---|---|
  | 0 | 3.0–3.1 ms | 0.33 ms | 10.7–10.9 ms |
  | 8 | 4.0–4.1 ms | 0.43 ms | 13.4–13.6 ms |
  | 32 | 6.8–6.9 ms | 0.80 ms | 23.8–24.2 ms |

- **Cost** (RX 7900 XT, `kagami_mirror0 --perf`, fog 0.03/m): `fog_tiles` 0.02 ms, `fog_inject`
  0.69 ms (0.82 ms without the hidden-froxel rate; in this view hidden froxels cost 0.18 ms at the
  full rate), `fog_integrate` 0.02 ms, against the +1.0 ms budget of §12. In the gallery fog room
  (`--scene gallery_fog`) `fog_inject` costs 0.76 ms: 0.48 ms before the bands and the inside test,
  which add 0.12 ms and 0.17 ms. Limiting the inside test to points within a slice of the surface
  saves 0.15 ms but fails the gate (0.067).
  With full paths on cache misses (2026-12-22) `fog_inject` went from 0.81 to 0.95 ms there.
- **Gate**: every grid must score mean FLIP ≤ 0.03 against the same Converge reference (0.06 until
  2026-12-22). The M7 view is a sunlit pillar casting shafts towards the camera in height fog
  (albedo 0.7). High, Medium and Ultra score 0.0208, 0.0212 and 0.0207; the same view without fog
  scores 0.025.

### 4.6 Key light of toon surfaces

Stages S1, S2 and S2b of [RFC 0003](rfc/0003-stylized-lighting.md). A material with toon parameters
(`MaterialDesc::toon`) answers one light of the frame, the **toon key light**
(`LightDesc::toonKey`; `Light.response: ToonKey` in a scene), with its shading model instead of its
BSDF. The key light is directional or spot, and a frame has at most one. All other light on the
surface (other lights, indirect light, reflections, emission) stays physical, and so does the key
light on every other material. Without a key light the material is entirely physical.

**Scope**: opaque and cutout surfaces in the primary view. Blended and transmissive materials
ignore their toon parameters, and a toon material has no subsurface scattering. Mirrors,
refraction, indirect rays and `reference_pt` see the physical material, so Converge is not a
reference for toon pixels; Mean is.

**Energy bookkeeping**: the DI target function is zero for the key light on a toon receiver
(`evaluateSample`), and the receiver's flag is part of the reservoir history's surface, so spatial
and temporal reuse across the border of a toon material stays unbiased. The model's radiance is
added to `emission`, after lighting and before the denoiser. `dn_compose`, ray reconstruction and
the Mean accumulation all add `emission` unchanged, so no composition knows about toon pixels.

**`toon_visibility`** traces one ray per toon pixel towards a random point of the key light. The
model's ramp decides where a surface that turns away from the light darkens, so the surface's own
body must not cut the ramp at the geometric terminator. Where the geometric normal faces away, the
ray therefore starts behind the surface and passes up to eight back faces of the same instance. A
front face of the instance (an arm over the torso) blocks it, as does any other instance. On a Face
surface the ray also passes the front faces of the instance, with a probability equal to the SDF's
weight: the SDF already holds the shadows of the nose and the brows. Colored glass gives a gray
shadow: the visibility is one channel.

**`toon_temporal`** averages the visibility over up to 32 frames.
- The history is fetched bicubically where the instance covers the 4×4 footprint. Bilinear taps
  widened a 5-pixel penumbra to 11 pixels under a camera that moves 0.4 pixels per frame.
- The history's length is scaled by the bilinear weight of its valid taps. Otherwise a shadow
  is dragged in from the border of the screen.
- Change detection compares the 5×5 mean of this frame's samples with the 5×5 mean of the history.
  Samples are nearly binary, so the difference has a binomial deviation. What exceeds 1.5
  deviations moves the history and shortens it.
- Mean frames keep a plain `1/N` average without any of this.

**`toon_shade`** filters the visibility over 7×7 pixels of the same surface, with a range weight from
the standard error of the average, and skips pixels without a shadow edge nearby. It then evaluates
the material's shading model (`shaders/common/toon.slang`, a `switch` over `ToonRecord::model`).

**Generic** is the target of the MToon 1.0 import:

    x        = N·L + shadingShift + shift texture
    ramp     = saturate((x − (toony − 1)) / (2 − 2 · toony)), averaged over the pixel's footprint
    lit      = min(painted shadow, ramp, lerp(1, visibility, shadowStrength))
    rim      = rimColor · saturate(1 − N·V + rimLift)^rimFresnelPower · lerp(1, lit, rimLightingMix)
    specular = specularStrength · min(painted shadow, shadow) · BSDF specular · N·L
    radiance = ((lerp(shadeColor, baseColor, lit) + rim) / π + specular) · key irradiance at normal
               incidence, with shadow = lerp(1, visibility, shadowStrength)

The footprint is the change of `N·L` to the neighboring pixels, and the average is analytic, so a
hard edge is one pixel wide at any distance. Metals have no diffuse color, here as in the BSDF.

**Specular**: the term is the specular part of the material's BSDF (§3.1) with all its lobes, so metals,
satin, clearcoat and brushed surfaces respond as they do to any other light. Generic and Face have
it; Hair has highlights of its own.
- Mirror lobes are left out, as in ReSTIR DI (§4.3): `spec_trace` shows the light in them.
- The light is a point in the evaluation. Its disk of angular radius `r` and the pixel's footprint
  widen the lobes: `α² += r² / 8 + min((|dN/dx|² + |dN/dy|²) / π, 0.18)`. A lobe keeps its energy, so a
  highlight thinner than a pixel gets dimmer instead of flickering.
- `specularToony` hardens the edge of the base lobe. With `d` the GGX distribution relative to its
  peak, the lobe is scaled by `ramp(d) / d`, a ramp from `toony / 2` to `1 − toony / 2`: the peak keeps
  its height and the slope becomes an edge at half of it.

**Outlines and the depth rim** (`shaders/common/toon_edges.slang`, `ToonDesc::outline` and `depthRim`)
are lines on the edges of a surface, found in the distances around a pixel. Both lie on the nearer
surface, inside its silhouette. There the G-buffer has the material that colors the line, its motion
and its depth, so TAAU antialiases it, and motion blur, depth of field, fog and translucent surfaces
in front treat it like the surface. A pass after TAAU would have to reconstruct all of that. Widths are
in pixels of a 1080-line image.
- *Outline*: the surface behind must be farther by more than 20 units per unit across the image, or
  the limb of every smooth shape would be a line several pixels wide. A sample `k` pixels from the
  nearest such surface covers `saturate(width + 1 − k)`, which gives the line its width, also below one
  pixel. The line multiplies the albedos that remodulate the denoised light, the emission and the key
  light by its color. Where more than half of the neighborhood lies behind, on thin strands, it fades.
  Only distances count: a character has many instances and parts whose borders are no edges, and
  creases get no line.
- *Depth rim*: light of the key light, `depthRimColor / π · irradiance · min(painted shadow, shadow)`,
  where a step of the width towards the light, on the screen, meets a surface 0.1 to 0.2 m farther. The
  step is scaled by the sine of the angle between the light and the view. The four texels around its
  end are blended. The outline is drawn over the rim.
- `toon_shade` reads the distances once per 8×8 group, as far as the widest outline in it needs. On an
  RX 7900 XT at 1080p, a ball that fills the height of the image costs 0.07 ms more with an outline of
  1.5, 0.10 ms with a rim of 4 added, and 0.16 ms at the largest widths of 4 and 16.
- TAAU narrows whatever is bright in front of black. At render scale 0.5 a rim of 4 output pixels loses
  up to a quarter of its width there; outlines stay within 16 %, except that a line of half an
  output pixel is up to a quarter thinner.

**Brows and lashes through the hair** (`shaders/common/toon_through_hair.slang`,
`ToonDesc::throughHair`): a rasterizer draws them a second time over the hair. Here `toon_shade` sends a
ray on from each Hair pixel, away from the camera, over 0.1 m. It sees only the instances with a
`throughHair` above 0, which have a TLAS mask bit of their own (`kTlasMaskThroughHair`), so it
costs little where there are none.
- What it finds is a pigment on the hair. By `throughHair` it replaces the hair's base color, its
  shade color and the albedo of the denoised light, and dims the highlights. The hair's lighting,
  motion and depth stay, so there is nothing to shade, denoise or reproject twice.
- A second ray looks for a blocker in between: everything but Hair hides the brow. The last
  millimeter does not count, as brows lie on the skin. Back faces do not show.
- The last quarter of the reach fades out. Textures are read at mip 0, as in the other passes that
  hit a surface near the camera; TAAU averages them.
- On an RX 7900 XT, hair that fills a 1080p image costs 0.02 ms more with a brow behind it, and
  0.32 ms if every ray finds one.

**Instance frame**: Face and Hair also read the axes of the character, which are those of its model
in glTF's convention: the face looks along +Z, +Y is up and +X is the character's left. They follow
the instance and, in a model whose meta names a `"head"` joint, the turn of that joint
(`toonFrame()`, [animation.md §3](./animation.md#3-cooked-data)).

**Face** replaces N·L by a painted shadow, a signed distance field (`ToonFace::sdf`):

    L_h = L without its part along up, normalized
    x   = lerp(N·L, 2 · sdf − 1 + L_h·forward, weight) + shadingShift + shift texture

- A texel is lit while the light, seen from above, is within `acos(1 − 2 · sdf)` of the direction the
  face looks in: 0 is lit only from the front, 1 from everywhere. On the
  equator of a sphere under a horizontal light, `sdf = (1 + N·left) / 2` has the terminator of N·L.
- R holds the SDF for a light on the character's left. For a light on the right it is read at
  `1 − u`, so the face must be unwrapped symmetrically about u = 0.5.
- G is the weight, usually 1 on the face and 0 on ears and neck. There the surface is Generic, and
  its own shadows count again.
- The weight fades out for a light within about 15° of the vertical, which has no horizontal
  direction.
- The edge is averaged over the change of the SDF across the pixel, as the ramp is for N·L.

**Hair** adds two Kajiya-Kay highlights to Generic, scaled by `lit`:

    H         = normalize(L + V_h), V_h = V without its part along up, normalized
    S         = normalize(strand + N · (shift + shift texture))
    highlight = color · (1 − (S·H)²)^(exponent / 2)

- The strand is the bitangent, so hair is unwrapped with its strands along v. A positive shift moves
  the highlight towards v = 0, the roots.
- `V_h` ignores the height of the camera: the light sets the height of the highlights.
- A highlight has the angular variance `1 / exponent`. The pixel's footprint, `change² / 12` of `S·H`,
  is added to it and the peak lowered in proportion, so a highlight thinner than a pixel keeps its
  energy and does not flicker. The change of `S` follows from that of the normal.

**Limitations**
- The shade color scales with the key light's *unshadowed* irradiance, as in MToon: a surface in
  full shadow still receives it. An interior needs its own key light, not the sun.
- `lit` takes the smaller of ramp and visibility, not their product: a penumbra that falls on the
  ramp is sharper than its physical counterpart.
- The diffuse term does not lose what the specular term reflects, as MToon's does not: a dielectric
  with a bright base color reflects slightly more than it receives.
- A painted shadow flips sides as the light passes the front of the face. Texels with an SDF near 0
  jump there unless both sides agree.
- A hard ramp turns the weave of a cloth normal map into speckles where the surface crosses the band.
  The footprint covers the change between neighboring pixels only where it is the smaller one, so such
  materials need a lower normal scale or a softer ramp.

**Gates** (`renderer_toon{,_models,_specular}_test.cpp`, RFC 0003 §3.7; measured on RADV, 192×128)

| Gate | Requirement | Measured |
| :--- | :--- | :--- |
| 1 Model | A sphere against a CPU evaluation, four parameter sets, single- and double-sided: mean error < 0.002 of the reflectance, worst < 0.02 (< 0.08 for a step) | 0.0004, 0.0017 (0.019) |
| 1 Face | A sphere with an analytic SDF, upright and turned, four lights on both sides, SDF weight 1 and 0.5: mean < 0.003, worst < 0.02 | 0.0017, 0.0056 |
| 1 Hair | A sphere, upright and turned, two shifted highlights: mean < 0.003, worst < 0.03. A highlight thinner than a pixel (exponent 20000) keeps its energy within 5 % of a supersampled sum | 0.0005, 0.0067; 2.7 % |
| 1 Hard highlight | A metal sphere at hardness 0.5 and 0.9: mean < 0.0005 of the peak, worst < 0.02 | 0.00002, 0.0033 |
| 2 Visibility | Temporal against a 1024-frame Mean under a 2° disk, thin rod and slab. Still: rms < 0.03, p95 < 0.06. Camera at 0.4 px/frame: 0.04, 0.08. Occluders at 2 cm/frame: 0.08, 0.17 | 0.018, 0.038; 0.026, 0.060; 0.047, 0.118 |
| 3 Terminator | TAAU 0.75, 64 frames: ≤ 2 toggles per pixel (45/55 % hysteresis), swing < 5 % of the band. Light turning 1° per frame: p95 against a still frame < 1 % | 0 toggles, 1.2 %; 0 |
| 3 Face, Hair | As the first half of 3, for the edge of the painted shadow and a highlight of exponent 2000 | 0 toggles, 0.9 % and 2.9 % |
| 3 Highlight | As the first half of 3, a metal of roughness 0.2 at hardness 0 and 0.9: swing < 10 % of the peak | ≤ 1 toggle, 1.9 % and 6.4 % |
| 4 Energy | Ramp = saturate(N·L), black shade color, against the physical sphere: worst < 1 % (key alone); rms < 1.5 % at 1024 frames (two lights); mean within 1 % (201 lights, ReSTIR reuse) | 0.5 %; 1.1 %; 0.07 % |
| 4 Specular | Five materials (metals, dielectric, clearcoat, anisotropic) against Converge, a delta light and a disk of 0.05 rad, in units of the peak: rms < 0.005, worst < 0.04. Partly shadowed, where only the reference antialiases the edge: rms < 0.02 | 0.0024, 0.038; 0.015 |
| 5 Exposure | ±9 EV and a step within the history: worst < 0.5 % | Passes |

**Cost** at 1080p internal (RX 7900 XT, medians):

| | `toon_visibility` | `toon_temporal` | `toon_shade` | Frame, net of the cheaper DI |
| :--- | :--- | :--- | :--- | :--- |
| No toon surface in view | Not declared | Not declared | Not declared | — |
| One figure | 0.17 ms | 0.08 ms | 0.05 ms | +0.21 ms |
| Full screen | 0.22 ms | 0.49 ms | 0.30 ms | +0.52 ms |

A full screen of Face adds 0.19 ms to `toon_visibility`: one more ray per pixel finds what the shadow
ray may skip. The Hair model costs the same as Generic. The specular term adds 0.02 ms to `toon_shade`.

### 4.7 Directional light over flat mirrors

Sunlight that a mirror throws onto a wall is a caustic, which neither path finds by chance: the sun
has a radius of 0.27°, so the reference met it in rare fireflies, and real time has no path for it.
Over *flat* mirrors it has a closed form. Light that comes from one direction still does after a
mirror, so a chain of mirrors turns a directional light into another one that shines only where the way
back meets every mirror of the chain.

**Input**: `FrameDesc::mirrors`, or the `Mirror` component of an entity with a model: a rectangle on an
instance, at most 16. Its material must be an opaque smooth metal (metallic 1, roughness below 0.035)
without textures or extensions, because one reflectance has to hold for the whole mirror.
`renderFrame` refuses anything else.

**`gatherMirrors`** (`mirror_lights.cpp`) builds one `MirrorLight` for each chain of up to three mirrors
that some light takes, at most 32 per frame. It follows the lit part of each mirror along the light into
the plane of the next one and clips it there, so chains that no light takes cost nothing. The short
ones come first, so those past 32, which are dropped, are the faintest. The reflectance is the product
of Schlick's of each mirror.

**Sampling**:
- `di_reuse` adds the mirror lights to its loop over the directional lights (§4.2), one sample each and
  more in penumbrae. So does `fog_inject` at its froxels (§4.5). All
  other next-event estimation (GI and cache rays, subsurface, translucents, particles, the
  reference) draws uniformly among the directional lights and the mirror lights that reach the point.
- `reachesMirrorLight` tests the way back against each rectangle in turn. The outline of a mirror
  has the penumbra of the sun over the whole length of the way.
- The shadow ray follows the same way: from the surface to the last mirror, and from mirror to mirror to
  the light. A blocker anywhere darkens it.
- While a mirror or a light moves, the mirrors and mirror lights of the previous frame follow those of
  this one in the same arrays, and `di_reuse` marks the pixels that they reached as dynamic (§6.2). No
  ray from there meets anything that moved, and without the mark half of the light was still there
  8 frames later.
- A flat mirror is the *only* path for this light. So a path that leaves a surface with next-event
  estimation and then meets only flat mirrors skips directional lights (`mirrorSegment` in
  `reference_pt`, `PathVertex::mirrorSide`), else it would count them twice.

**Not covered**: chains of more than three mirrors, curved or rough mirrors, and lights other than
directional ones. Their caustics stay out of the image as before (§9.5).

**Gates** (`renderer_mirror_light_test.cpp`): over one and two mirrors, Converge and Temporal match
`E · cos · R · albedo / π` within 2 % (1.008 and 0.999 at 64 frames), nothing arrives beside the
image, a blocker between the sun and the mirror darkens it, and 8 frames after the mirror turned less
than 2 % of its light is left where it was. In a wide penumbra, frame 3 is within 8 % of the reference (RMS).

## 5. Indirect Lighting

### 5.1 World-space radiance cache

This is the runtime RT-updated cache that Charter §10.1(a) allows.

**Contents**: the *indirect diffuse* reflected radiance of a cell: light that arrived after at
least one bounce, times the cell's diffuse response. This is view-independent, so glossy
reflections are never stored. A secondary hit adds its own NEE and emission rules (§4.1) and takes
only further bounces from the cache.

**Key**:
- Level of detail: `L = clamp(⌊log2(d / 4 m)⌋, 0, 7)`, where `d` is the distance to the camera.
  The cell size is `0.025 m · 2^L`.
- Integer cell coordinates are world-stable. The CPU passes the camera's integer cell at level 0
  and its sub-cell remainder (`float3`), both derived from the double camera position
  (Charter §6.3). Cells are addressed modulo 2^32 (#96 A29): the CPU reduces `floor(x / 0.025)`
  to `[0, 2^32)` in double (exact, so defined at every finite position) and passes the bit pattern
  as `int32×3`. The GPU computes, in `uint` arithmetic (wrapping add, logical shift),
  `cell_L = (camCell0 + floor((p_rel + camRemainder0) / 0.025)) >> L`, which is the true level-L
  cell modulo `2^(32 − L)`: no range limit and no seam. Cells `2^32 · 0.025 m` (107,374 km) apart
  share keys; the camera never sees both, and unused slots are evicted after 64 frames.
- The key is the hash of `(cell_L, L, normal axis 3 bits)`.

**Storage (no 64-bit atomics)**:
- 2²¹ slots, each holding:
  - a 32-bit fingerprint, claimed by a 32-bit CAS;
  - radiance (RGB f16×3);
  - a sample count (u16);
  - the last-used frame (u32).
- That is 16 B per slot, plus padding to 24 B, for 48 MiB in total. The learned
  light mix (§4.1) adds 4 MiB and the requests of the fog cells (§4.5) 1 MiB.
- The slot index comes from a second, independent hash, with linear probing over a window of 8.
- Lookups always scan the full window, so evicted slots never break a probe chain.

**Update**:
- Training segments carry the froxel fog: attenuation and the previous frame's direct and
  indirect in-scattering (§4.5, fog-lit surfaces and warm-up), or this frame's after a reset.
- While instances move or lights glide (§6.1), and for 10 frames after, `cache_resolve` keeps 0.75 of each
  cell's sample count per frame, randomly rounded (2026-12-23). A cell averages up to 32 samples
  and feeds other cells, so its light lagged behind a moving blocker by dozens of frames. Over a
  motion cycle of §6.2's moving view the error of the light went from 4.6 % to 2.6 % (RMS), and
  32 frames after the instance stops it is 0.2 % (before: 4.9 % when it stops, and still there
  250 frames later). `gi_trace` costs +0.24 ms on A4 while something moves, as emptier cells make
  more paths continue. Static scenes are unchanged.
- `cache_update` starts one training path per 8×8 pixel tile (a random pixel, per frame), or per
  4×4 tile for the first 8 frames after the cache was emptied, with up to 4 bounces; on a cache
  miss its last vertex continues with the same full-path miss continuation as `vertexIndirect`
  instead of depositing a one-bounce-deep tail. A light that steps in every frame (§6.1)
  empties the cache every frame and gets no denser training.
- Each estimate is deposited at four levels, the vertex's own `L` to `L + 3` (2026-12-22; before,
  `L` and `L + 1`). A lookup takes the fine cell once it holds 16 samples. Until then it fills up
  with the samples of the next coarser cells. After a reset a cell holds about one sample, and
  every ray that ends in it repeats that sample's error, over more pixels than the denoiser can
  average: these were the cloudy blotches of the first frames. Reading `L + 2` on a miss alone
  used to leak light in the A4 room (R-GI p95 0.224 over the 0.20 gate); a settled cell now
  stands alone, so thin walls keep their fine cells.
- The M6 opaque control uses the glass view with transmission zero, 64 TAAU frames at scale 1
  (last 16 averaged) against 1024 spp Converge. With §4.2 temporal visibility and the miss
  bounce below, capped means rose from 0.959 to 0.971 on the floor, 0.943–0.949 to
  0.964/0.972/0.969 on the spheres and 0.905 to 0.962 on the box (#58). Sharper TAAU (§7.1,
  `dn_temporal` on the unjittered grid) stopped the lit floor bleeding into them: 0.968, 0.963,
  0.970, 0.958 and 0.958 in the same order. Lower bounds are 0.96, 0.955, 0.955, 0.955 and 0.95;
  all upper bounds remain 1.05. See §6.2 for the current breakdown.
- Each vertex adds its indirect estimate, as `uint32` fixed point, to a staging accumulation buffer
  (32 MiB) with `InterlockedAdd`. The estimate is capped at 1023 times the exposed white, and a
  cell takes 512 deposits a frame, so its sums fit. The cap was 64 until 2026-12-22. In a room lit
  through one narrow slit the patch of sun is above that, and the room lost 10 % of its light
  (now 0.991 of the reference at frame 128, RMSE of 120 px blocks 6.49 → 0.72). A test case
  (`renderer_cache_test.cpp`) holds such a room within 4 %.
- `cache_resolve` folds the staging sums into an EMA capped at 32 samples, clears the staging
  buffer, and evicts slots unused for 64 frames.
- **GI paths train too** (Phase 7b B6): a `gi_trace` path whose first hit misses the cache traces the
  whole continuation anyway, so it deposits the estimate for that cell. It runs after `cache_resolve`,
  so the next frame folds it in, and that frame's training deposits use the same, previous exposure
  (`CacheUpdateParams::stagingExposure`). Scenes with fog skip these deposits: GI paths past the first hit do not
  carry the fog that training paths do. There `fog_inject` adds the fog cells' samples, at the points
  that lookups requested (§4.5).
- **Replacement**: a deposit whose probe window is full takes the window's least recently used slot
  if nothing used it for 2 frames. On Stress-7b's `walk` the camera meets new cells faster than the
  64-frame eviction frees them; the windows stayed full, and hits in the new cells had to continue their paths.
- Instances flagged in `history_reset` reset the cells their training paths touch.

**Lookup**:
- A GI ray shorter than 4 cells does not end in the cache; its path goes on (2026-12-22). Next to a
  crease the rays of many pixels end in the same few cells of the adjacent wall, and one cell that
  had found the sun showed as a bright spot in the crease for dozens of frames (4 seeds of the slit-lit
  room, crease RMSE at frame 4: 5.5 → 4.6; A4 +0.12 ms). Doing the same in training paths
  cost another 0.13 ms for 4.0.
- Real-time paths terminate in the cache at any secondary vertex with a hit. A miss continues
  the indirect path — one NEE sample per hit and a stochastic BSDF sample to the next, with the
  reference's Russian roulette (`vertexIndirect`, capped at 64 vertices) — until a cache hit, a
  dielectric interface, or the environment. A cold cache therefore renders full paths instead of
  one bounce deep while training catches up (#58).
- Footprint jitter (#120): a `spec_trace` reflection can be much narrower than a cell. Its ray
  cone at the hit is `w = spread_px · |p| + (spread_px + 2·Δn + spread_lobe) · t`, where:
  - `spread_px` is the angle of one pixel;
  - `Δn` is the largest geometric normal change to the right and lower G-buffer neighbours (the
    receiver's curvature);
  - `spread_lobe = 1/√pdf` for a sampled glossy lobe, and 0 for a mirror.
- When `w` is under 6 cells of the hit's level, the lookup moves by a uniform offset in the hit's
  tangent disk of radius `(6 cells − w) / 2`. Without the jitter, a mirror maps one cell onto many
  pixels in every frame, and the high-variance cells under the gallery spheres showed as stable
  square blobs in Mean-256.
- The threshold was tuned on two measures: blobs in `gallery_metals` Mean-256, and the D-c
  mirror ghost trail (15 px gate, 14 px without jitter):
  - 4 cells: 12 px, but soft spots remained;
  - 6 cells: 13 px, faint mottling only;
  - 8 cells: smooth, but 16 px.
- Sampled glossy lobes use 12 cells instead (#183). Their cone is already wide, so a convex
  glossy reflector (the gold sphere in `gallery_metals`, roughness 0.15) took little or no
  jitter and showed the floor-shadow cells under it as bright patches. The patches are cache
  variance, not bias: they move between 64-frame windows at frames 512, 1024 and 2048, and they
  vanish when the hit skips the cache. Cell errors there correlate over 10–20 cm, beyond the
  6-cell disk. With 12 cells, the low-passed relative error of the reflected shadow drops from a
  15.7 % to a 7.5 % standard deviation (p95 +24.9 % → +6.9 %) at frame 512, with an unchanged
  mean. Mirrors keep 6 cells: 12 cells everywhere fails the D-c trail (16 px). `spec_trace`
  costs +0.01 ms in A4.
- An earlier variant made narrow hits take the miss bounce. That lost the floor → mirror → floor
  light, because the next vertex reads only the cache's diffuse term: the reflected shadows came
  out 30 % darker.
- Lookups are done only on hits whose geometric normal faces the ray.
- NEE at secondary vertices traces the shadow ray of a contribution below 0.05 exposed luminance with
  a probability in proportion to it, and divides by that probability (`sampleDirect`).
- A front-facing miss at a secondary vertex now shares the existing glossy ray with diffuse
  transport. Rough dielectrics use one cosine sample and the same specular-to-diffuse scaling
  as a cache hit. Other materials choose by albedo, dividing by the chosen lobe probability.
  Diffuse transmission samples the back hemisphere in proportion to its albedo. A hit adds NEE;
  a miss continues the path with the same lobe rules and Russian roulette until a hit or a
  dielectric interface (owned by `followInterfaces`), instead of stopping after one miss bounce
  (#58). No new lookup radius or training density. This also covers moving objects entering
  fresh cells (M4, D-c); back faces remain uncached.
- Emissive triangles along specular continuations (#168): in `spec_trace` and `gi_trace`, a
  continuation ray that samples a vertex's specular lobes adds the emission of the emissive
  triangle it hits, and that vertex's NEE weights the specular part of its triangle samples by the
  power heuristic against `share · pdf_spec` (`continuationSpecularShare`). Analytic lights and
  diffuse continuations keep NEE weight 1. One NEE sample among a thousand 3 cm emitters
  almost never lands in a 0.15-roughness floor's lobe, so the floor a mirror sphere reflects in
  `gallery_night` stayed black in Temporal.
- The sky, the atmosphere or an environment map, takes the same weights where such a ray misses
  (2026-12-26, `reflectedEmitters`). No sky
  sample lands in the lobe of a mirror, so paths that met one lost the sky it reflects: the shade in
  front of a mirror wall had 68 % of its light, and has 100 % now ("a mirror sends the sky into its
  shade"), and metal balls were black in each other's reflections. `cache_update`, `fog_inject` and the
  particles collect both kinds of emitters too. SDR RMSE of 16×16 block means against 1024-frame
  Converge, at 64 frames: `gallery_metals` 2.29 → 1.11, `gallery_animation` 5.25 → 2.51,
  `gallery_sunset` 1.00 → 0.82, `gallery_night` 4.17 → 4.13. The first vertex seen through or by a
  translucent surface keeps its RIS sample at weight 1 and collects none. The sun stays with NEE: its
  reflection by a mirror is a caustic, which Temporal leaves out (#317).
- In `gallery_animation` the shade in front of the mirror also lost light while the foxes moved: the
  antilag clamp cut the gloss of the floor (§6.2).

**Reset convergence (#58)**: The real-time path used to be one bounce deep on a cache miss, so a
history reset started dark, while the cache's unbounded fixed point eventually passed the
8-vertex Converge reference and looked overbright. With the full-path miss continuation above and
the reference's 64-vertex roulette cap (reference p50 rose 251.9 → 290.8 nits, +15.4%), Mirror-0
(1920×1080, Converge 2048 frames, p50 ratio) reads: Temporal TAAU 0.825 / 0.968 / 0.966 / 0.959
and Mean 0.883 / 0.966 / 0.989 / 0.989 at frames 16 / 64 / 256 / 512 (baseline Temporal TAAU
0.617 / 0.933 / 1.042 / 1.060 against the old reference). The closed high-albedo room gate in
`renderer_glass_test.cpp` checks frames 16 and 256 against Converge at 0.93–1.05.

**Leak control**: the normal axis in the key, front-face-only lookups, and ray-origin offsetting
(Charter §9.3).

### 5.2 Diffuse and rough indirect light

One path-traced ray per pixel that ends in the radiance cache; the denoiser (§6) does the
accumulation. No sample is reused across frames or pixels.

- **`gi_trace`**:
  - One ray per pixel, on every pixel, including rough metals (§5.3). Where
    the base GGX lobe is too rough for spec_trace, the ray is a visible-normal reflection of that
    lobe with probability `p = A_spec / (A_spec + A_diffuse + A_sheen)` (directional albedo
    luminances) and cosine-weighted otherwise; its pdf is the one-sample MIS mixture of both.
    Cosine rays alone rarely land in a glossy lobe: at roughness 0.35 the metals of gallery
    views 1 and 6 broke into sparkling grain (M9 VLM gate, #168).
  - Two rays, in two dispatches of half weight, in the first 4 frames after a denoiser reset
    (2026-12-22; `GiRate::Full` only). The slit-lit room, RMSE of 16×16 block means (2 seeds):
    3.18 → 2.88 at frame 1, 1.97 → 1.79 at frame 4, and a quarter of the stray pixels in its
    creases. A4 +2.3 ms in those frames, nothing after. A third and a fourth ray gave 1.74 and
    1.72 for another 2.3 ms each.
  - The hit radiance is NEE at the hit (one §4.1 sample, and one of each directional light) plus the
    cache lookup. Its lights shine on lobes of a GGX alpha of at least 0.25 (`kIndirectLightAlpha`,
    2026-12-30), as do those of the cache, the fog and the particles; `spec_trace` and `reference_pt` keep
    the real one. The image of a lamp in a polished floor is a thousand times brighter than the floor, so
    one ray in hundreds that met it left a blot on a wall. Wider lobes spread the same light over more rays,
    and blur the caustics of glossy surfaces.
    It includes no emission at the first hit (§4.1).
  - A miss adds what DI does not sample: the uniform environment and, below the horizon, the
    planet's ground (`missRadiance`, 2026-12-25). The ground was missing before: a free-standing wall
    in shade kept 36–62 % of its light, and the outer side of the diorama's platform was too dark.
  - In scenes with transmissive instances a separate entry point runs the same estimator with
    interface continuation (§9.5). The opaque entry still runs on every pixel (or sparse cell):
    when its ray hits a dielectric it appends the pixel to a queue and stops, and `gi_trace_glass`
    dispatches the glass entry indirectly over the queue. It traces the same ray again from the
    same random sequence. The glass entry needs 256 VGPRs with spills and runs 3 subgroups per
    SIMD where the opaque one runs 8, so a frame-wide glass dispatch cost every pixel. On the
    Gensokyo W22 pilot (7.4 M triangles, glass and water in view, 720p internal, RX 7900 XT,
    RADV) the split took full-rate `gi_trace` from 43.4 ms to 28.7 + 1.7 ms and the frame from
    91.4 to 78.5 ms; checkerboard from 66.1 to 60.0 ms. The firefly filter compares queued
    pixels with each other rather than with their screen neighbors. A sparse sample is
    reconnected at the first hit, not at the refracted endpoint.
    Training follows the same chain between opaque bounces, scaling the returning light only on
    the near side. Neither the view-dependent chain nor its attenuation is deposited in the
    far-side cell.
  - The pixel's own lobes reflect the ray's light: the diffuse lobe into `diff_radiance`, the
    rough-specular lobes of §5.3 into `spec_radiance`.
- **Outliers**:
  - The radiance of a hit is capped at 16 × 65408 ≈ 1.05·10⁶ nits per channel, about 30 times a
    white surface in direct sun. Only the sun's image in a glossy surface exceeds it. The
    reservoirs' RGB9E5 storage used to cap at 65408, which cost gallery_metals 0.5 SDR levels;
    without any cap clearcoat's caustics doubled its RMSE at frame 128 (1.09 → 2.03). A cap
    relative to the exposure does not work: in Mirror-0 the sun patch that lights the room is
    several hundred times brighter than the exposed white, and capping at 32 lost 2 levels.
  - Firefly filter, after the boiling filter of ReSTIR GI: where `p > 0.5`, a sample whose
    reflected light exceeds 256 times the mean of the other such pixels in its subgroup, and 4 in
    exposed luminance, is dropped. Without it metals went from SDR RMSE 3.0 to 4.6 at frame 128.
    Diffuse receivers keep every sample: dropping theirs cost a room lit through a 16 × 50 cm slit
    6 % of its light. The reduction uses subgroup ballot and arithmetic, which the RHI requires in
    compute: a groupshared one cost 0.23 ms on A4 (RADV keeps ray-query traversal stacks in LDS),
    the subgroup one 0.01 ms.
- **Why no ReSTIR GI** (removed 2026-12-22). Until then temporal and spatial reuse (Ouyang et al.
  2021) ran between the trace and the denoiser. Reuse lowers the variance of one frame but
  correlates frames and neighbors, which is what a denoiser cannot average out: lowering the
  temporal confidence from 30 to 4 had already improved every view. With the energy-conserving
  filter of §6.2, plain samples match or beat it. SDR RMSE of 8×8 block means at `Full`, with
  reuse → without:

  | View | Frame 1 | Frame 4 | Frame 16 | Frame 64 | Frame 128 |
  |---|---:|---:|---:|---:|---:|
  | Mirror-0 | 4.97 → 5.10 | 3.45 → 2.98 | 2.39 → 2.16 | 1.59 → 1.66 | 1.52 → 1.56 |
  | metals | 5.53 → 5.57 | 4.58 → 4.30 | 3.90 → 3.37 | 3.27 → 2.72 | 3.07 → 2.55 |
  | night | 18.27 → 18.18 | 12.81 → 12.69 | 7.84 → 7.80 | 5.27 → 5.02 | 5.04 → 4.67 |
  | fog | 22.82 → 20.76 | 16.83 → 13.69 | 9.36 → 6.75 | 2.00 → 1.79 | 2.29 → 2.34 |
  | clearcoat | 3.00 → 3.14 | 2.17 → 2.15 | 1.54 → 1.45 | 1.14 → 1.08 | 1.11 → 1.07 |
  | glass | 4.84 → 4.88 | 3.50 → 3.52 | 2.85 → 2.89 | 2.71 → 2.71 | 2.74 → 2.74 |

  Part of the metals gain is the higher radiance cap, and part of night's the longer variance divisor
  (§6.2). Mirror-0's seams improved while warming up
  (RMSE 5.5 → 4.6 at frame 4) and lost a little at frame 128 (2.02 → 2.18). Costs are in §5.2.2.
- Creases have high input variance: their pixels see bimodal hits, the adjacent surface a few
  centimetres away against the far room. It showed as short bright dashes along ceiling–wall
  creases (#184) until the three-signal denoiser; §15 has the remaining offset.

### 5.2.1 Sparse GI rates (quality tier)

RFC 0002 direction 8: the GI sampling rate is a quality-tier setting (`FrameDesc::giRate`), not an
engine constant. `Full` is §5.2 as written. `Checkerboard` and `Quarter` run `gi_trace` once per
cell of 2 × 1 or 2 × 2 internal pixels, so its cost falls to about 1/2 and 1/4; `gi_upsample`
then shades every pixel at full resolution.

- **Receivers**: each cell traces from one of its pixels, which rotates every frame: the column
  alternates per row and frame for 2 × 1 (a checkerboard), and 2 × 2 cells visit their four
  pixels in Bayer order, offset per cell so that neighbors pick different pixels. Over 2 or 4
  frames every pixel is a receiver.
- **`gi_trace`**: the §5.2 ray at the receiver, stored per cell (`GiSample`, 24 B) instead of being
  shaded: the hit with its normal, radiance and area-measure weight, or the direction and radiance
  over pdf of a miss.
- **`gi_upsample`**: each pixel gathers its own cell and the three nearest across its side of it
  (2 × 2), or its own cell and the cells left or right, above and below (2 × 1, whose receivers
  are then its direct neighbors). Each cell's hit is reconnected at the pixel, unless the
  geometry terms at the pixel and the receiver differ by more than 10×, and evaluated with the
  pixel's own BSDF; a miss is reflected at the pixel when its direction is in the pixel's
  hemisphere. The receiver's visibility is reused.
  Cells average with weight 1 / (1 + d²) over the pixel distance d to their receiver, times 10⁻³
  when the receiver fails the §4.2 similarity test, so that a thin feature with no similar cell
  nearby is still lit. The hit distance written for the denoiser is the strongest cell's.

Reusing a neighbor's visibility and reconnecting without MIS make the sparse rates a biased
approximation of §5.2: thin occluders between two receivers can leak or darken. The tiers run the
same R-GI, D-a, D-b and D-c gates as `Full`, with the same bounds; a tier whose gate fails is not
offered.

Both tiers pass every gate with the `Full` bounds under synchronization validation (A4 R-GI mean
luminance error 0.0036 and 0.0044 against 0.0032 at `Full`), so both are offered. Costs are in
§5.2.2.

### 5.2.2 Visibility and dispatch cost

A4 scene, RX 7900 XT, RADV Mesa 26.3.2, release, validation off, 1080p internal → 1440p at a fixed
scale (no lighting budget), GPU medians in ms over 340 frames, two alternating runs per build that
agreed within 0.02 ms. With ReSTIR GI reuse → without:

| Rate | Frame | gi_trace | gi_reuse | gi_upsample |
| :--- | ---: | ---: | ---: | ---: |
| Full | 11.69 → 9.69 | 2.36 → 2.09 | 1.65 → 0 | n/a |
| Checkerboard | 10.18 → 9.06 | 1.31 → 1.08 | 0.81 → 0 | 0.40 → 0.35 |
| Quarter | 9.20 → 8.58 | 0.75 → 0.61 | 0.46 → 0 | 0.37 → 0.33 |

The two reservoir histories were 111 MiB of the transient targets at that size (1405 → 1295 MiB).

**Compare costs at a fixed scale.** A4 itself runs with a frame budget (§7.3): a cheaper
pass raises the internal resolution and leaves the frame span where it was. This change moved the
span from 7.15 to 7.11 ms and the internal size from 1456×816 to 1616×904.

RFC 0002 direction 2: `gi_trace` uses 8×4 groups for pixels and sparse cells, including glass
tracing, which took it from 2.46 to 2.33 ms at 1080p and from 9.76 to 9.24 ms at 4K with the same
ray count. `gi_upsample`, `di_candidates` and `di_reuse` keep 8×8: 8×4 cost both DI passes about
0.1 ms each at 4K. Visibility rays terminate at the first accepted hit, between offset endpoints;
shortening that segment could miss a thin blocker, and forcing opaque hits would bypass cutout
tests.

Rejected on 2026-12-28 (2304×1296 internal, still room with local fog): moving the rare paths that
`continueIndirect` extends out of `gi_trace` into the queue of `gi_trace_glass`. It took 0.20 ms from
`gi_trace`, but the queued rays, traced again, cost 0.08–0.15 ms, and would cost more where more paths go on. The
closed-form fog flight (§4.1) took `gi_trace` from 1.32 to 0.97 ms in the same room.

### 5.3 Specular indirect and reflections

- **`spec_trace`** runs on pixels with `roughness < 0.3` (M3 knob 1; the 0.6 of the original plan
  was re-measured on 2026-12-14 after the glossy denoiser work: 9-scene gallery RMSE 5.80 → 5.60, but
  spec_trace 0.16 → 0.66 ms, and A4's dynamic resolution fell from 1600×896 to 1520×856):
  - One VNDF-sampled ray (mirror pixels use the exact reflection direction).
  - The hit is shaded with full `bsdf.slang`, NEE and the cache. Glossy hits take one NEE sample.
    Mirror hits take 8 and average them: mirrors skip spatial filtering (§6.1), so the light
    selection of a single sample (sun, sky or emitter) stayed as grain after 64 frames. In
    `gallery_sunset` the mirror's floor reflection went from SDR RMSE 17.2 to 12.4 against
    Converge (16 samples: 12.3) for `spec_trace` 0.188 → 0.214 ms on A4. The rest is a darker,
    blotchy cache term at the hits.
  - The first hit adds no emission, except on mirror pixels; a miss adds the sky on mirror and
    glossy lobes below `roughness 0.3` only (§4.3).
  - It writes the hit distance.
  - Where the first glossy ray meets a mirror, 3 more follow (2026-12-23), and those that meet a
    mirror too are averaged with it. The first ray's chance of a mirror stays the weight, so the
    mean does not change. The small lamps in a mirror are found by chance alone (§5.1), and these
    pixels are few: `spec_trace` 0.27 → 0.33 ms on A4. With 7 more rays the reflection of §6.2
    scored 8.7 instead of 9.4 (8×8 block means), for 0.49 ms. More light candidates at the vertex
    behind the mirror (8, resampled) had no effect.
  - A ray that meets glass goes on through it (`followInterfaces`), up to the interfaces of indirect paths. It stopped
    there until 2026-12-31, which left windows, bottles and the rooms behind them black in every mirror and metal. After
    a mirror, smooth interfaces also pass on the lamps they show: no light sampling owns those.
  - Beside a lighting grid metals trace their own ray up to a roughness of 0.6 (`specTraceLimit`). GI has one ray for 16
    lit pixels there, and on a metal, all of whose light is a reflection, that showed as clouds. They cover few pixels:
    +0.2 ms where one fills a tenth of the picture's width, 0.1 ms elsewhere.
- **Rough pixels** (`roughness ≥ 0.3`): specular indirect takes the GI ray, as
  `f_spec(V, ω_i) · cos θ_i · L_i / pdf(ω_i)` (§5.2).
- **Specular occlusion only** (Charter §10.2): no standalone AO term exists. Short-range ray
  occlusion may guide the denoiser, but never multiplies lighting.

**Rays per pixel** at High, worst case (pixels with `roughness < 0.3`):
- DI: up to 5 (BSDF candidate, one visibility ray per group of emitters present, final visibility);
- GI: 2 (trace, NEE at the hit);
- specular: 2 (trace, NEE at the hit);
- cache training: about 0.5.

Mirror pixels (§5.3) skip DI but take 9 specular rays: the trace and 8 NEE samples at the hit
(#218).

That totals about **7.5 rays/pixel** with one group of emitters, 9.5 with a sun, a sky and lamps. Mirror-0 traced about 4 rays/pixel in the 1.24 ms
`indirect` pass, about 6.7 G rays/s including shading. That puts the raw tracing of §5 at roughly
2.6 ms, which is inside the §12 budget.

**Gate R-GI**: same method as R-DI, on the A4 scene and on a Cornell box with a 5 cm dividing wall
and strong color bleed. Pass *(calibrate)* if:
- mean luminance error ≤ 5 %;
- p95 ≤ 20 %;
- mean LDR-FLIP ≤ 0.06;
- no light on the shadowed side of the wall above the reference + 2 %.

## 6. Denoiser (Charter §10.4)

The engine-owned Slang denoiser runs on three signals:

| Signal | Holds | Demodulated by |
| :--- | :--- | :--- |
| `diffuse` | Indirect diffuse light and the sky's; also the direct diffuse light of subsurface materials, whose pass replaces this signal (§14) | diffuse factor |
| `specular` | Reflections, the sky's included; also direct highlights of lobes below roughness 0.3, which move with the reflection | specular factor |
| `direct` | Direct light of the diffuse lobe and of rough specular lobes, but for the sky's | sum of both factors |

Direct light left the other two signals on 2026-12-22. Its one shadow ray per pixel is nearly free
of noise, while indirect light swings by several times its mean. In a shared signal that noise hid
moving shadow edges from antilag, and `dn_temporal` and À-Trous smeared them over about 100 px.
Ray reconstruction (§7.6) denoises the remodulated sum of all three.

### 6.1 Contract

**Demodulation factors**: one function, `demodulationFactors(material, V)` in `bsdf.slang`, is
used by stage 4 to divide and by `remodulate` to multiply. It reads the stored values in
`diff_albedo` and `spec_albedo` (Rgba16F, linear Rec.2020 RGB), never recomputed values:
- **Diffuse**: `max((1 − metallic) · baseColor · (1 − E_spec(μ_o)) · coatAttenuation · sheenAttenuation, 1e-3)`.
- **Specular**: `max((A · F0 + B · F90) · msCompensation · coatAttenuation · sheenAttenuation + clearcoat · E_c + sheenAlbedo, 1e-3)`.

The `1e-3` clamp is applied per channel and stored in f16 exactly. The choice of denominator
changes only noise, not correctness, as long as division and multiplication use the same stored
value.

**Hit distance**: each signal stores the distance of its dominant contributor, which is the
larger-luminance one of direct versus indirect for that lobe. It is clamped to [1e-3, 1e4] m
before f16 storage. Directional lights and sky use 1e4, so they reproject by direction only.

**Bypass**:
- Emission, sky and miss pixels, and mirror pixels skip spatial filtering.
- Emission is added after remodulation.

**Storage (M4)**: the signals hold pre-exposed values (`radiance · exposure / albedo`), which keeps
them inside f16 range; writers clamp sums to 6e4. Slow histories are Rgba16F with stochastic
rounding, because a round-to-nearest f16 exponential average drifts about 1 % dark. The two fast
histories share one Rgba16F target (luminance and hit distance per signal); the direct signal has
its own statistics target (antilag reference, its slow mean, first moment, deviation). It has no hit
distance; its w holds two bits for each of the first five directional lights and mirror lights (§4.7),
as many as an f16 can hold: 0 where the light shines, else 3, 2 or 1 for a penumbra that is there
narrower than 2.25 px, than 3.75 px, or wider. Its width is `2 · angularRadius · blocker distance /
pixel size` (§6.2).

**Exposure changes**: every pre-exposed history (the denoiser's slow, fast and moment
histories, the translucent temporal history, the froxel fog source and TAAU history) holds the
previous frame's exposure. `FrameConstants::exposureRatio` (this frame's exposure over the last one's, exactly 1
when unchanged) rescales each on read: luminances by the ratio, second moments by its square.
Without it, a Manual EV100 edit or auto-exposure adaptation (§11) shows the old exposure's
brightness until the history decays (a 2 EV step was 4× off). A gate checks that the frame after a
2 EV step matches a steady render at the new EV100 within 2 % (`renderer_exposure_test.cpp`).
The TAAU gate compares a static, nonuniform emissive scene at half internal resolution in both
exposure-step directions; the history RGB is rescaled before clipping and blending.

**History invalidation (M4)**: besides `resetHistory`, a change of any light's world-space
parameters (a hash of the `LightDesc` fields) drops ReSTIR DI temporal reuse for that frame.
Animated lights therefore lose temporal reuse while they move. `LightRecord::changed` marks the
lights that differ from the previous frame's, so the pixels they light become dynamic (§6.2).

What else happens depends on how far the lights changed (2026-12-27):
- **A step**: a light added, removed or switched, a new intensity or color, a new environment, or a
  light that moved by more than 0.1 m or turned by more than 5° since the previous frame. It clears
  the radiance cache, whose cells kept a removed light's contribution far beyond the D-b window.
  Since M4b it also restarts the denoiser histories, and since M6 (#58) the TAAU history too, unless
  the previous frame was a step as well: a light that steps in every frame keeps them.
- **A step of a lamp among many** (2026-12-30): the finite lights that changed, came or went hold less than
  half of the power of all lamps, and the sun and the sky are the same. Only what it lights starts over, as
  for a glowing surface below. Before, the headlight of a scooter restarted a street of thousands of lamps,
  and the noise of the whole view rose from 11.5 to 38 %; it is 17 % now, on the walls that the headlight reaches.
- **A glide**, any smaller movement: nothing starts over. The cache fades as for moving instances
  (§5.1), and the marks of dynamic light shorten the histories where the light really changes.

- **A glowing surface** that goes on or off (2026-12-30) is no light of the scene, and starts nothing over
  everywhere: with thousands of lamps in view, one more or less is a small thing. `EmitterTable::powerSwitched`
  tells it from a lamp that grows or fades: the power changes by more than 4 times what it did in the frame
  before. In that frame (`kFrameLampsSwitched`) `dn_dynamic` compares, for each 8×8 pixels, 512 samples from the
  40×40 around them with their histories. One sample says little among thousands of lamps: with 24 per pixel, 40 %
  of the pixels started over by mistake. Where one of the two is twice the other, or they differ by a tenth and
  by 4 standard errors, and that is an eighth of all the light there, the change counts. Light that is gone goes
  at once as the histories start over. A gain above a quarter of the current total light restarts the
  affected signal too. Smaller detected gains fade in over 8 frames to limit grain. When lost direct
  light exceeds the total remaining light, indirect histories in the same tile restart too. The cache
  normally keeps a tenth of its samples then and fades for 10 frames. If the switch removes more than
  half of total finite emitter power, even that tenth can dominate the remaining light. Drop pending
  deposits and give old cell samples zero weight on that frame. Resolve before sparse GI reads the
  cache, keeping the slots, training density and requested GI rate. Sky and sun are outside this power sum.
  Before, nothing noticed. A room of a realistic scene whose lamps went out stood in 5 times its light
  and took 50 frames to darken; when they came back, a quarter of the light was still missing after 50. The dark is
  there in the first frame now, and of the light 86 % is.

Before, a glide was treated as a step. In a room lit by a lamp and a moon that turned by 1.25° per
frame, the light of the whole room shook when the moon set off: the noise from one frame to the next
was 0.157 SDR levels where nothing changed, against 0.017 under a still moon. It is 0.023 now, and the
lag behind the reference there fell from 0.25 to 0.22 (3840×2160 at scale 0.6). The restart is needed for a
step: the 32-frame diffuse history otherwise held the old lighting for most of the D-b window; resetting only the denoiser left
0.101 of the moved-light step at frame 8 with TAAU at 0.75, versus 0.043 resetting both. The
`history_reset` target is still absent, and non-finite pixels are not yet counted in
`non_finite_pixels`.

### 6.2 Passes

As built, the prepass is fused into `dn_temporal` (one 3×3 read gives the spatial moments) and
`remodulate` into `dn_compose`; each pass handles all signals in one dispatch. There is no
output-side stabilizer: a 3×3-clamped blend (α = 0.2) ran after À-Trous until 2026-12-22. It kept
the first frames' error alive, TAAU follows anyway, and removing it lowered the SDR RMSE of every
evaluation view at frames 1–32 while the frame-to-frame difference of still views rose by at most
0.005 SDR levels. The moments and filter variances store standard deviations, not squares: exposed signals
reach `kMaxSignal` (6·10⁴), and their squares above an exposed luminance of 256 overflow f16. The
moments keep `(m1, σ)` and rebuild `m2 = σ² + m1²` per history tap, so the variance never comes
from cancelling two rounded values.

1. **`dn_prepass`**:
   - Gather the first and second luminance moments of the **8 neighbors**, excluding the center
     (diffuse and specular separately).
   - Normalize hit distance.
   - Replace NaN or Inf with 0, set history length to 0, and count it for the `non_finite_pixels`
     perception telemetry.
2. **`dn_temporal`**:
   - **Diffuse pre-blur** (before accumulation, as in NRD's pre-pass): four golden-angle taps
     in the tangent plane, rotated per pixel and frame, radius 5 px for a new history down to
     2.5 px after 16 frames and limited by the hit distance; plane distance `< 0.002 · depth`
     and `(n·n')⁶⁴` weights. Moments and antilag keep the raw 3×3 statistics. On mirror0 it
     lifted the #184 crease mean bias from −1.24 % to −0.44 % and gallery_fog's 4-seed RMSE
     from 6.05 to 5.45 SDR levels; clearcoat and glass rose 0.05–0.07; dn_temporal +0.05 ms.
     Pre-blurring specular as well cost 0.07 on those two views. A per-tap firefly cap
     changed nothing (the reference keeps the outlier cap).
     A tap also needs a value close to the center's (#216): with a history, its reprojected
     history luminance within `σ / sqrt(length) + 0.02 · mean` of the center's
     (`exp(−Δ / tolerance)`), σ the center's per-sample deviation; a new history compares raw
     samples within the 3×3 deviation plus 10 %. Unguided, the blur crossed sun shadow edges
     before accumulation: the alpha cutout gate's shadows washed out (FLIP 0.061) and glass
     umbrae read 1.065 / 1.139 (NoUpscale / TAAU) of the reference. Comparing history means
     rather than raw samples keeps heavy-tailed taps from being rejected one-sidedly.
     The guide costs part of the gain above (4 seeds each, unguided / guided / no pre-blur):
     gallery_fog RMSE 5.48 / 5.75 / 6.08, mirror0 crease mean bias −0.45 / −1.48 / −1.24 %
     (crease P95 +6.17 / +4.61 / +4.89 %). The unguided crease gain came from mixing the dark
     crease pixel with brighter neighbors, the same mixing that crosses shadow edges; looser
     guides (slack up to 0.5, hard cut-offs, hit-distance classes) did not recover it without
     failing the two gates.
   - **Diffuse**: reproject with surface motion.
     - A bilinear tap is valid if:
       - the plane distance `|n_prev · (p − p_prev)| < 0.01 · depth` (positions rebased by
         `prevOriginDelta`);
       - `n·n_prev > cos 25°`;
       - the instance id matches;
       - `history_reset` is clear.
     - For these tests the surface goes back by the motion of its instance (`beforeMotion`, 2026-12-30). Before,
       one that came towards the camera by more than 1 % of its distance per frame had no history: a board under
       sky light showed 6 times the noise of the same board at rest (now 0.93 times).
     - Weights are renormalized over the valid taps.
     - Slow history is capped at 128, and shorter where the light changes (2026-12-27; 32 before, and 6 wherever
       a ray met something that moves). One texel per 8×8 pixels (`dn_change`) averages over 12 frames the
       difference between the samples and the histories they join. `steadyLength` reads the 3×3 texels
       around a pixel, takes off 2.5 standard deviations as noise, and picks the length at which the history
       lags by at most 2 % of the light. While the sun turned, frame-to-frame noise in a corner fell from
       0.100 to 0.035 levels, and the error against the reference went from 1.39 to 1.47. At 1.5
       deviations over 6 frames the noise itself cut histories and left blotches. `dn_temporal` +0.17 ms.
     - The fast history (the antilag reference) averages 6 frames,
       3 on dynamic pixels (M4: a 4-frame raw-sample average, `0.75⁸ = 0.10`, left no margin for
       the D-b 10 %-in-8-frames criterion).
   - **Specular**:
     - The virtual point is `x_v = x − V · image`, where `V` points from the surface toward the
       camera. That puts the point behind the reflector, at `normalize(x) · (‖x‖ + image)` in
       camera-relative space. It is reprojected with `prevViewProjection`. On a flat surface
       `image` is the hit distance. A convex surface shows the point nearer, by the mirror equation
       `1 / image = 1 / hd + 2κ`, with `κ` the mean turn of the normal towards the four direct
       neighbors (2026-12-22). Taken as flat, a sphere smeared every light along the motion.
     - Surface and virtual motion are blended by
       `w_virtual = 1 − smoothstep(0.2, 0.6, roughness)`.
     - A virtual tap is rejected if `|hd − hd'| / hd > 0.1` or `n·n' < cos 15°`; it then falls back
       to surface motion. The test reads the texel under the unjittered virtual position, the
       grid the history taps use (§7.1). Mirror pixels restart instead (M4): their history at the surface motion
       is the reflection of another point, which ghosts moving reflected objects.
     - The virtual point of a mirror pixel also moves with what it shows (2026-12-26): `spec_trace`
       writes the displacement of the hit since the previous frame, reflected across the mirror, to
       `image_motion` (Rgba16Float), and the reprojection adds it, times the magnification `image / hd` of
       a convex mirror. Without it a moving object kept its hit distance, passed the test above and
       blurred its own image over six frames (#317). Wider lobes take no such motion. Stripes that
       slide past a mirror by a fifth of their width per frame keep 1.00 of their contrast instead of
       0.82, and 0.95 instead of 0.71 under TAAU (§7.2). It costs nothing measurable on an NVIDIA L4.
     - Slow history is capped by the reflection's parallax against the lobe footprint: mirrors 6, or 128 while
       neither the camera nor anything in the scene moves (2026-12-28; with the maps of §4.5 the glass of a
       still mirror flickers by 0.3 to 0.5 % instead of 0.9 to 1.6 %);
       otherwise `clamp(0.5 · radius / travel, 4, 64)`, the frames in which the virtual point
       drifts half a footprint against the surface. `travel` is its motion in pixels and `radius`
       the lobe footprint `fraction · r²` projected to pixels, with
       `fraction = image / (image + depth)`. A still camera reaches 64. Lights at several distances
       share a pixel and move at different speeds. The earlier cap,
       `lerp(6 + 20·r, 64, 1 / (1 + 4·travel / radius))`, still allowed about 43 frames there and
       smeared the lamps of `gallery_night` under a strafing camera (2026-12-22: SDR RMSE of 4×4
       block means 18.0 → 10.3, of 16×16 means 14.7 → 6.5).
     - Glossy pixels (`0.035 ≤ r < 0.6`) blend the virtual motion in by the agreement of the
       reflection fraction with the previous frame's (`1 − smoothstep(0.04, 0.2, Δfraction)`)
       instead of rejecting on the hit distance, and shorten `maxLength` toward 1 with that same
       confidence so falling back to surface motion does not drag an old reflection across a moving
       silhouette (2026-12-26, #308); mirror pixels keep the strict test. The hit distance uses the
       3×3 spatial reflection fraction directly without surface-motion history smoothing (D-c lamps
       glossy floor FLIP 0.099 → 0.086; `gallery_night` strafe mirror-ball block RMSE 13.19 → 12.76,
       max error 71.5 → 59.2).
   - **No firefly limit** (removed 2026-12-16). It was `min(mean + 6σ, 16 · (m1 + σ))` of the
     3×3 neighbors (the second term without the brightest), raised once a pixel had history to
     `16 · (max(m1, stable) + σ_temporal)`. Clipping the tail darkened every view: SDR bias −1.1
     to −1.7 levels, −3.3 on fog. And the floor rose with the history the limit fed: a GI reservoir
     that temporal reuse handed on for 20–30 frames at 1000× its neighbors raised the limit about
     4× per frame (16 → 72 → 263 → 451) until it entered whole. `gi_trace`'s boiling filter
     removed such reservoirs at the source (since replaced by the cap and filter of §5.2). Without the limit, against the boiling
     filter alone, Temporal64 SDR RMSE fell on every view: night 14.72 → 13.28, metals 5.40 →
     5.25, fog 9.28 → 9.13, pan 4.11 → 3.98, the rest within 0.04. Bias: night −1.73 → +0.14,
     metals −1.41 → −1.31, the rest 0.01–0.12 levels closer to zero. Isolated output spikes
     (above 40 levels over the 5×5 median) did not increase on any view. Before the boiling
     filter, removing the limit doubled RMSE on anisotropy (4.75 → 9.31).
   - **Antilag** (updated 2026-12-16): a symmetric clamp of the history's luminance, after
     ReBLUR's fast-history clamp (from a clean-room description of NRD, no NRD code):
     - The reference is the 3×3 mean of the input luminance over the neighbors on the center's
       instance (#216: a 1–2 px fence wire took the floor behind it as its reference, and the
       clamp washed the wire out; a pixel with no such neighbor is its own reference), its
       brightest pixel capped at 3× the mean of the others, averaged over 6 frames. A single raw
       sample of a heavy-tailed signal sits below its mean most frames; one uncapped outlier lifted the reference of its eight
       neighbors and the clamp pulled their histories up into a cross (night +1.5 levels).
       Dropping the brightest pixel instead biased the reference low.
     - In a mirror a neighbor also needs a hit distance within 10 % of the center's (2026-12-28). The side of a
       turning pane reflected a bright wall, and the clamp drew it as lines along the edge of the front.
     - The history's luminance is clamped into `reference ± 2 · sqrt(max(v_prev, v_sample) / 6 +
       v_spatial / 9)` with weight `smoothstep(2, 12, length)`, and the rgb follows by the luminance ratio. The length falls towards 3, never
       below, by `1 / (1 + excursion · length / 12)`, `excursion` the relative distance moved.
     - **Dynamic pixels**: an instance whose transform changed since the previous frame carries
       `kInstanceMoving`. A DI shadow ray (but the sky's, §4.2) or a GI ray that it blocks
       or that hits it marks the pixel (emission w), and so does a DI sample on a moving
       emissive instance or a changed light (2026-12-22). So does a shadow ray of `di_candidates`
       that a moving instance blocks: with several lights the blocked winner is dropped there and
       another light wins, whose own ray says nothing (2026-12-23).
       A pixel that a directional light does not reach is marked only if the light came there in the
       previous frame (2026-12-27): when a mover blocks the light, or the light turned, one more ray
       tests its previous direction (`LightRecord::tangent`) against the instances that stand still
       (`kTlasMaskStill`). Before, a turning sun made all of its shade dynamic, and a mover the
       shade of the wall behind it, which left the light of lamps there with 2 frames of history.
       A DI sample that sees its moving or changed emitter has a mark of its own (2026-12-26, #494): that
       light changes smoothly, and cutting its history to 2 frames showed grain around every lamp that
       moves. Blocked samples of such an emitter mark a moving shadow. `dn_dynamic` turns the marks of each 3×3
       neighborhood into two ages, that of the marks of DI and that of GI rays, which fall from 8 to
       0 frames through the reprojected history. Direct light follows the first alone; what changes it
       also changes the light it reflects, so the other two signals follow both (2026-12-26, #442).
       With one age, any mover that GI rays found cut the history of direct light all around it, and the
       still penumbrae there showed the noise of two frames (D-d: RMS error in them 6.2 → 4.2 % of the
       lit floor). Fewer than 3 marks of DI in the 3×3 pixels do not
       count (2026-12-27): where a dim emitter moves, a few samples find it and cut the history of all
       others. Where fewer than a quarter of the marks are of a moving shadow, only the smooth light
       counts: a lamp that moves also shades the light of dimmer emitters. Its age is 15 and falls to 0 past 11. *Direct* light then keeps 3 frames and the usual clamp and filter: with 4
       frames 0.18 of the light from 16 frames earlier remained (D-b), with 3 it is 0.13 (0.08 before), and
       more frames did not lower the grain. Around a lamp that grows, the grain fell by about a third.
       Light that a mover uncovers in one frame meets no mover any more (2026-12-27): `di_reuse` keeps the
       instance that blocked the sample of a pixel (`DiSample::normal` of a dropped sample), and
       `di_candidates` marks the pixel when that instance moves in the next frame. Where 3 of the 3×3 pixels
       are marked and no shadow moves, the direct history and its antilag reference start over (age 9, for
       that frame alone) and the indirect light counts as dynamic. Antilag did not notice such a step, as it
       widens its own box and as young histories are spared: the light of a lamp in Prism Atelier whose
       cover falls away came up over 100 frames, with black grain in the first 20. It is there in the first
       frame now, and its noise from one frame to the next halves. With reuse (§4.2 step 3) blocked samples
       are dropped earlier and mark nothing. The look at the previous blocker costs `di_candidates` 0.1 ms
       on an L4 at 2304×1296.
       A lamp that lights up while it is small is drawn by few pixels, and the others kept their dark
       histories (2026-12-30). `di_candidates` marks a pixel where a moving emitter brings more than twice the
       light held so far (`kSignalBrightened`). While the power of the lamps changes (`kFrameLampsChanged`),
       two such marks among 24 taps within 10 px give direct light the age of smooth changes.
       Directional lights have no reservoir, so `di_reuse` marks their pixels itself (2026-12-29, #538):
       where the instance that blocked a light in the previous frame moves, and the light, unchanged,
       shines on the pixel now, one more ray repeats the direction of the previous frame's ray. If it is
       clear, the light is new here. Any other direction would also pass a still penumbra by chance, and a
       test against the triangle that was hit fails on fine meshes, whose neighboring triangles block the
       rays of the next frame. The first 3 directional lights are covered, not the images in mirrors.
       This test and the one for shadows that arrive share one ray query (`markChanged`, 2026-12-30). Few pixels
       trace it, but a query of its own inside the loop over the lights cost all of `di_reuse` registers: 0.5 ms
       in the Bistro at 4K.
       Where the age is above 0:
       - *Direct* light, with an age of at most 8, follows this frame's 3×3 mean alone, without sparing young histories, and
         a clamp cuts the length to 3: a moving shadow edge stays where its rays put it. The filter
         takes its variance from the 3×3 pixels too, as the moments still hold the light from
         before the edge arrived. Its history holds at most 2 frames, and À-Trous does not widen its
         range as for other new histories (2026-12-25): with 3 frames and the widening, the edge of a
         running figure's shadow was blurred over about 3 px (D-d: RMS error within 4 px of the edge
         0.170 → 0.119 of the lit floor). One frame gives 0.099 but noisier lamp light.
         Before that, the pixels exchange their outliers (`spreadOutliers`, 2026-12-30): what exceeds the
         third brightest of the 8 pixels around a pixel is shared among those of its surface. No light is
         lost, and a lamp of many whose rays mostly fail no longer leaves a dot per frame.
       - *Specular* in a mirror (`r < 0.035`) averages the reference over 3 frames, keeps only the
         spatial term of the box and spares a history by `1 / (1 + 2 · length)`.
       - The specular light of rougher surfaces (2026-12-26, #317) only shortens its history to 6 frames.
         *Diffuse* light did the same until 2026-12-27 and now measures the change (`steadyLength`, above). GI rays that meet the instance mark much of a room, and
         clamping those pixels cost them 3.4 % of their diffuse energy. 4 and 3 frames follow the
         light better still, but flicker (8×8 blocks: 0.024 levels at 8 frames, 0.028 at 6, 0.036 at
         4, 0.046 at 3). A floor seen flat before a mirror gets part of its gloss from rare rays that
         find the sky in the mirror: with the clamp, the shade in `gallery_animation` had 0.90 of its
         light in SDR while the foxes moved, now 1.00 (RMSE of 16×16 block means 3.3 → 1.3).
       - `di_candidates` caps the temporal confidence at 2 instead of 20 (§4.2).
     - **Direct light compares like with like**. The reference is a 3×3 mean, so at a static
       shadow edge it differs from its own pixel for good, and the clamp lifted the outermost
       umbra pixels under TAAU's jitter (glass umbra 1.065, gate 1.05). The direct signal keeps a
       slow mean of the reference next to the fast one; the box tests the slow mean, and the
       history moves by the correction it gets (glass umbra 1.043).
     - **Narrow shadow edges take the raw direct signal** (2026-12-26, #442). Under TAAU's jitter and a
       moving camera the history of the direct signal is a blur of such an edge, and TAAU cannot restore
       it: a still shadow's edge was 3.8–4.1 px wide at 4K from scale 0.65, against 1.7–3.1 px in the
       reference. Away from the edge one sample per directional light has no noise (§4.2), and at the edge
       TAAU averages the samples that the jitter spreads over it. So where the 5×5 pixels of the instance
       hold both a lit and an occluded sample of the same light and its penumbra is narrow, `dn_temporal`
       passes on this frame's signal with variance 0, which À-Trous leaves alone: all of it below
       2.25 px, half of it below 3.75 px, and none above, where the penumbra needs the filter. The
       widest edge among the lights decides, as the signal holds the noise of all of them. A light that
       grazes the surface by less than 3° does not count: its samples are on both sides of the surface at
       random. Edges are now 2.1–2.7 px wide, and the RMS error around them fell from 8.7 to 5.5 %
       (still) and from 11.4 to 9.0 % (moving). Without jitter nothing averages the samples, and the
       history stays.
       The raw signal also holds the grain of the lamps there. Along the mouldings of a front in moonlight
       that street lamps light, TAAU kept only the dark of it: 0.47 nits against 1.29. So the raw signal now
       counts by `d² / (d² + 16 σ²)` (2026-12-30), with `d` the light of the directional lights, whose share
       `di_reuse` stores above the marks (`setDirectionalShare`), and σ² the variance of the rest: 1.15 nits.
     - A clamp with weight `1 − 1 / (1 + 2 · length)` acted on histories of two frames, whose
       reference sits below the mean of a heavy-tailed signal: mirror0's `dn_temporal` kept 88 % of
       the energy at frame 2, now 98 %.
     - The previous trigger rescaled the history onto a 3-frame average of raw samples and cut it
       to length 3 when either signal agreed on a step. It fired more often below the mean:
       mirror0's dn_temporal kept 97.6–98.7 % of the raw mean's energy, now 99.6–100.6 %.
       Temporal64 SDR RMSE: fog 9.13 → 7.26 (bias −3.16 → −1.00), night 13.28 → 12.97, mirror0
       3.76 → 3.63, glass 3.89 → 3.83, clearcoat 2.79 → 2.77, metals 5.25 → 5.26, anisotropy
       4.67 → 4.79, mirror0 pan 3.98 → 4.03. D-c trail seen directly 28 / 27 / 25 px (was 29 /
       32 / 27); glass shadow TAAU ratio 1.044 (was 1.024, gate 1.05). `dn_dynamic` costs
       0.04 ms and is skipped 10 frames after the last moving instance, changed light or reset,
       when both age textures hold 0. Its 3×3 mark gather costs 0.005 ms of that; fused into
       `dn_temporal` the pass cost +0.045 ms there, so it stays separate.
     - Measured without the dynamic marks: one wide box everywhere left a 69 px D-c trail; the
       spatial box everywhere, or wherever the 3×3 neighborhood is tight, also with a 15–50 %
       step test, lost the fog and mirror0 gains (fog 8.0–9.2): on the fog room's walls the
       correlated ReSTIR swings reach those steps.
   - Diffuse hit distance is averaged over the history (finite values only), so one GI ray into
     the adjacent wall of a crease does not shrink the filter radius for a frame and leave 1 px
     specks. The filter variance divides the sample variance by the history length. Until
     2026-12-22 the divisor stopped at 12, because ReSTIR GI correlated consecutive frames; without
     it the full length sharpened night (SDR RMSE 5.02 → 4.78 at frame 128) and changed the other
     views by at most 0.02.
   - The first and second luminance moments are updated here. Pixels with history length < 3 use
     a 3×3 spatial moment estimate instead, fused into this pass.
3. **`dn_atrous` ×5** (steps 1, 2, 4, 8, 16; 32 and 64 too after a reset), each a **3×3** kernel (9 taps).
   - Memory traffic sets its cost, not the taps: with one tap instead of 8 a pass took 0.400 ms instead of
     0.415 (2304×1296), as neighbors share the cache. Reading each group's texels once into groupshared
     memory was slower (0.447). So the G-buffer and the hit distances, 32 of the 80 bytes that a pass moved per
     pixel, come packed in 8 (`FilterGuide`, written by `dn_temporal`): normal, distance to 0.02 %, roughness
     and both radius limits. The five passes went from 1.77 to 1.14 ms, for 0.03 ms more in `dn_temporal`; block
     means of the image moved by at most 0.12 % (1st and 99th percentile; 2026-12-28).
   - Steps 2 and 4 were 5-tap crosses until 2026-12-22. A bright outlier came out as a cross of its
     own, and many of them as a grid over the walls. The 3×3 kernels cost the A4 frame
     0.1 ms; block errors stay the same.
   - Steps 8 and 16 filter diffuse, and specular from roughness 0.3 on. They reach ±31 px, against
     ±7 px before: shorter steps left the low frequencies of the residual as blotches on GI-lit
     surfaces. Rough specular comes from the same GI ray and is as noisy (2026-12-22: the side of a
     plinth that faces a sun patch, roughness 0.6, was covered in spots; the deviation of its
     filtered specular at frame 4 fell from 0.195 to 0.076 in a slit-lit room, 0.188 → 0.121 in
     Mirror-0; +0.2 ms). On smoother surfaces the wide steps smeared the floor reflections of small
     emitters (gallery_night).
   - Smoother surfaces take them only where they reflect a mirror and noise hides its image:
     `spec_trace` marks a pixel whose glossy ray ends on a surface with a mirror lobe
     (`kSignalMirrored`, a bit in the emission target's w), and there the filter fades in as the
     relative deviation left by the narrow steps goes from 0.5 to 0.75, on both sides of an
     exchange. `gallery_night`'s glossy floor finds the lamps through a mirror ball so rarely that
     the ball's reflection was a cloud of colored dots, which a moving camera never averaged out.
     The deviation alone cannot tell them from the reflections of distant lamps: without the mark,
     0.5 smeared those (D-c lamps: FLIP on the floor 0.122, limit 0.11) and 0.85 kept part of the
     dots; with it the test gives 0.102, against 0.101 without the filter. A threshold of 0.25
     blurred the ball's reflection itself (error of 8×8 blocks 10.7 against 10.1). Not in the first
     4 frames after a reset, when every pixel is that noisy (night RMSE at frame 1: 11.9 → 15.4).
   - After a reset two more steps, 32 and 64, filter diffuse and rough specular. They act fully for
     16 frames and fade out until frame 64. One GI ray per pixel rarely finds the sun patch of a
     slit-lit room, and the blotches of the first frames were wider than ±31 px. They cost 0.5 ms
     while they run and nothing after. RMSE of 16×16 block means at frame 4: 3.6 → 2.4.
   - **Weights**:
     - plane distance;
     - normal (`pow(n·n', 64)` for diffuse; for specular `exp(−‖n − n'‖² / clamp(2α², 6.5e-4,
       0.031))`, the chord form that keeps f16 normals' small angles);
     - luminance difference divided by `4σ + 1e-4`, σ the larger deviation of centre and tap; for
       direct light the smaller one, so that a noisy penumbra cannot wash out the umbra (glass
       umbra with the larger: 1.122). The test must be symmetric: a centre-only scale lets a
       low-variance dark pixel depress a noisy neighbour without accepting light in return.
     - for diffuse light the scale is at least `min(64σ, 0.25 · light)` (2026-12-27): the narrow range kept
       outliers of rays that found a sunlit patch apart, as blotches that stood on a wall for seconds, and
       left a dark line along creases. With independent seeds the noise of such a wall fell from 0.29 to
       0.12 levels, the change of the tile threshold above included. The edge of a shadow in the light
       differs by more than a quarter.
   - **Energy**: the weight the luminance test rejects goes to the centre, `out = (Σ w·r·tap +
     (w₀ + Σ w·(1 − r)) · centre) / (w₀ + Σ w)`, `w` the kernel times the geometric weights and
     `r` the luminance weight. Normalizing by `Σ w·r` instead loses part of every bright outlier:
     its neighbours took a small share, and it kept less than the rest. Together with an asymmetric
     cap this darkened a new history by 16 % (mirror0, frame 1: temporal 0.968, filtered 0.816 of the
     reference's energy; now 0.968 and 0.967). The pre-blur returns rejected weight the same way.
   - **New histories**: the deviations are widened by `lerp(4, 1, length / 32)`, for the
     specular signal by `lerp(4, 1, length / 12)`, as its history stays short under parallax.
   - **Per-pixel radius limit `r`**:
     - diffuse: the hit distance projected to pixels at the view depth;
     - specular: `hd · tan(lobe half-angle)` projected at the virtual depth `viewDepth + hd`.
   - Iterations whose step exceeds `r` are skipped; specular taps fade out with
     `saturate(2r / step − 1)` instead of a hard cut.
4. **`dn_compose`**: computes `(diff + direct) · diff_albedo + (spec + direct) · spec_albedo +
   emission`, then applies aerial perspective and fog.

**Warm-up, ghosting and creases (2026-12-22, RX 7900 XT, 1080p, TAA at scale 1)**. SDR RMSE of
8×8 block means against 2048–3072-frame Converge references, before → after the three-signal
split, the energy-conserving filter, the removed stabilizer and a GI confidence of 4 instead of
30. Removing GI reuse the same day improved on this again (§5.2):

| View | Frame 1 | Frame 4 | Frame 16 | Frame 64 | Frame 128 |
|---|---:|---:|---:|---:|---:|
| Mirror-0 | 15.65 → 4.97 | 16.38 → 3.45 | 5.70 → 2.39 | 1.77 → 1.59 | 1.51 → 1.52 |
| metals | 6.72 → 5.53 | 6.41 → 4.58 | 4.51 → 3.90 | 3.38 → 3.27 | 3.13 → 3.07 |
| night | 21.01 → 18.27 | 14.78 → 12.81 | 8.69 → 7.84 | 5.89 → 5.27 | 5.79 → 5.04 |
| fog | 35.31 → 22.82 | 31.02 → 16.83 | 14.91 → 9.36 | 4.09 → 2.00 | 1.76 → 2.29 |
| clearcoat | 3.80 → 3.00 | 3.94 → 2.17 | 2.02 → 1.54 | 1.16 → 1.14 | 1.09 → 1.11 |
| glass | 4.90 → 4.84 | 4.28 → 3.50 | 3.00 → 2.85 | 2.69 → 2.71 | 2.72 → 2.74 |

The late fog frames settled above the reference; §4.5 has the cause and the fix.

**Blotches of the first frames (2026-12-22)**. What was left at frame 4 was not filter noise. With a
trained cache and only the filters restarted, frame 4 of Mirror-0 was already at 1.50, against 2.37
with an empty cache. The denser training and the blend over four levels of §5.1 close most of that
gap, and the wider specular filter of new histories helps the metals. SDR RMSE of 16×16 block means:

| View | Frame 1 | Frame 4 | Frame 16 | Frame 64 |
|---|---:|---:|---:|---:|
| Mirror-0 | 4.00 → 2.4 | 2.37 → 1.6 | 1.63 → 1.3 | 1.11 |

After all changes of 2026-12-22 A4 takes 9.9 ms at a fixed 1080p internal size, against 11.8 ms
before the DI changes of §4.2.

Cost at a fixed 1080p internal size (§5.2.2): the frame went from 11.39 to 11.70 ms, and to 9.69 ms
without GI reuse. The denoiser is 2.63 ms of it: dn_temporal 1.10, dn_atrous 3 × 0.30,
dn_atrous_wide 2 × 0.16, dn_compose 0.26 and dn_dynamic 0.06.

The R-GI gate (§4.2) also checks the denoised image four frames after a reset: mean luminance
within 8 % of the reference (measured 1.9 %, and 28.7 % without the energy-conserving filter).

Mirror-0's mean brightness error at frame 4 went from −14.7 to −0.3 SDR levels. The RMSE of its
ceiling and corner seams (2×2 block means) went from 18.5 to 5.5 at frame 4 and from 2.88 to
2.44 at frame 64. With a plinth and a prop crossing a sun patch at 1.5 m/s, the RMSE of the
blocks they changed within 10 frames went from 13.5 to 5.6, and the share of the image of 10
frames earlier in the error from 14 % to 3 %.

**Moving instances (2026-12-23)**. A plinth with a prop crosses a sun patch at 1.5 m/s. Three
causes made the image worse than its shadows alone explain:
- After §4.2 dropped blocked candidates, the leading edge of a moving shadow was no longer marked
  and kept white dots. Marking them again: 3.24 → 3.04 at frame 120, RMSE of 16×16 block means.
- The filter variance of the direct signal, above: 3.04 → 2.98, and a sharper edge.
- The radiance cache lagged behind the instances (§5.1): 2.98 → 1.9. It read as "slightly too
  bright" only in that part of the motion cycle.

Frame 120 of the moving view went from 3.24 (bias +2.4) to 1.9 (+1.0), over a whole cycle from
2.85 to 1.96. Tried without effect: marking pixels whose GI ray's shadow ray the instance blocks,
and a shorter cache average (8 samples) at all times.

**Reflections under a moving camera (2026-12-23)**. `gallery_night` with a strafing camera at
1 m/s: the reflection of the mirror ball in the glossy floor was blurred and grainy. The rays that
find it reflected are noisy (§5.3), and `dn_temporal` reprojected by a hit distance as noisy as
one ray. The new sample's part of that distance is now the mean over the 3×3 pixels of
`hd / (hd + depth)`. RMSE in the reflection, 1×1 / 4×4 / 8×8 block means: 17.4 / 12.5 / 11.3 →
16.0 / 10.6 / 9.3; the whole region around the ball 17.0 / 10.4 / 8.4 → 16.8 / 10.0 / 8.1. A
weight by luminance or of 0.5 for the new sample blurs the reflection's edge more and the rest
less. What is left is noise: the reflection still is less sharp than the reference in motion.

**Opaque control (#58, RX 7900 XT, 480×270)**. Ratios to Converge-1024, by reference instance,
capped at four times its median. Mean bypasses both filters; the 16-frame Mean follows 48
Temporal warm-up frames. Temporal rows average frames 49–64 (and steady-state frames 193–256).
TAAU runs at scale 1.

| Path | Floor | Smooth | Frosted | Rough | Box | Floor umbra |
|---|---:|---:|---:|---:|---:|---:|
| Mean, frames 49–64 (after 48 warm-up) | 0.990 | 0.991 | 0.991 | 0.994 | 0.979 | 0.874 |
| Mean, frames 193–256 (after 192 warm-up) | 0.997 | 0.995 | 0.996 | 0.998 | 0.997 | 0.970 |
| Mean, 1024 | 0.997 | 0.995 | 0.996 | 0.999 | 0.997 | 0.968 |
| NoUpscale 49–64, PR #138 → unified `dn_temporal` | 0.984 → 0.980 | 0.985 → 0.984 | 0.984 → 0.982 | 0.990 → 0.988 | 0.971 → 0.965 | 0.844 → 0.826 |
| TAAU 49–64, PR #138 → unified `dn_temporal` | 0.982 → 0.978 | 0.977 → 0.975 | 0.977 → 0.976 | 0.978 → 0.976 | 0.964 → 0.957 | 0.847 → 0.831 |
| NoUpscale 193–256, PR #138 → unified `dn_temporal` | 0.992 → 0.992 | 0.991 → 0.992 | 0.991 → 0.991 | 1.000 → 1.000 | 0.990 → 0.992 | 0.967 → 0.972 |
| TAAU 193–256, PR #138 → unified `dn_temporal` | 0.992 → 0.993 | 0.987 → 0.987 | 0.988 → 0.988 | 0.994 → 0.994 | 0.986 → 0.987 | 0.994 → 1.001 |

The umbra uses its own median and the glass shadow gate's mask (2085 floor pixels below 0.01
in the direct-only opaque reference). With glass restored its TAAU ratio is 1.046 → 1.043
(NoUpscale 0.985 → 0.976). The frames 49–64 umbra deficit is dominated by cold-start GI and
radiance-cache warm-up lag: by frames 193–256 Mean rises from 0.874 to 0.970 and TAAU reaches
1.001 (NoUpscale 0.972). The slightly lower 49–64 umbra after fixing antilag reflects the 32-frame
EMA no longer being reset to length 3 by noise during warm-up. After the #58 reset fix (§5.1:
full-path cache miss continuation and the 64-vertex reference cap), the TAAU frames 49–64 row
reads 0.993 floor, 0.987 smooth, 0.987 frosted, 0.989 rough and 0.993 box; the table row above
was measured before that fix.

**Noisy heavy-tailed diffuse ablation (#58, RX 7900 XT, 480×270)**. A uniformly lit matte quad
with exact unit-mean i.i.d. heavy-tailed multipliers injected into `addDiffuse`, comparing
frames 65–128 of `Accumulation::Temporal` against 256-frame `Accumulation::Mean` (which stays
unbiased at 0.9621–0.9629 against the noiseless luminance). `Lognormal(1.4)` has CV 2.47;
`SparseExp(0.25)` draws `Exp(1)/0.25` with probability 0.25 and 0 otherwise (CV 2.65).

| Signal / ablation | NoUpscale / Mean (noise) | TAAU / Mean (noise) |
|---|---:|---:|
| `Lognormal(1.4)` 1 spp, baseline | 0.8007 (0.0484) | 0.7949 (0.0311) |
| — `dn_temporal` firefly clamp off | 0.8759 (0.0588) | 0.8688 (0.0342) |
| — `dn_temporal` antilag off | 0.8313 (0.0115) | 0.8296 (0.0093) |
| — `dn_temporal` firefly + antilag off | 0.9760 (0.0159) | 0.9742 (0.0124) |
| — `dn_atrous` unbounded tap scale (with firefly + antilag off) | 0.9975 (0.0174) | 0.9956 (0.0138) |
| — output stabilizer clamp off (since removed; baseline `dn_temporal`) | 0.8039 (0.0469) | 0.7985 (0.0276) |
| — TAAU Karis weight / variance clip off (baseline `dn_temporal`) | 0.8007 (0.0484) | 0.7950 / 0.7945 |
| `Lognormal(1.4)` 1 spp, unified `dn_temporal` | 0.9712 (0.0161) | 0.9687 (0.0125) |
| `Lognormal(1.4)` 2 spp, baseline → unified `dn_temporal` | 0.8881 → 0.9821 (0.0403 → 0.0124) | 0.8837 → 0.9800 (0.0265 → 0.0096) |
| `SparseExp(0.25)` 1 spp, baseline → unified `dn_temporal` | 0.6359 → 0.9849 (0.0904 → 0.0210) | 0.6276 → 0.9824 (0.0607 → 0.0163) |
| `SparseExp(0.25)` 2 spp, baseline → unified `dn_temporal` | 0.8838 → 0.9920 (0.0670 → 0.0144) | 0.8788 → 0.9902 (0.0464 → 0.0113) |
| `Exp(1)` 1 spp, baseline → unified `dn_temporal` | 0.9953 → 0.9948 (0.0300 → 0.0076) | 0.9930 → 0.9933 (0.0210 → 0.0061) |

These rows predate the symmetric, energy-conserving À-Trous weights of 2026-12-22; the 1–2 % deficit
of the unified row sat in the cap on the diffuse tap scale that they replaced, plus ~0.2 % f16
rounding. On the opaque control, replacing f16 denoiser histories with f32
recovered 0.002–0.003 per object with TAAU; dropping just the luminance weight in §7.2 recovered
less than 0.0003. Without GI temporal reuse the last-16 Mean in the umbra rose from 0.874 to
0.927, narrowing to 0.968 vs 0.975 at 1024 frames. Forcing secondary cache lookups to miss
lowered the last-16 result to 0.856. The denoiser changes do not alter cache training, reservoir
reuse or the residual warm-up lag in indirect light.

### 6.3 Denoiser gates

**Setup**:
- Compare against the Converge reference: 4096 frames for static views, per frame for animated
  views.
- Run at 480×270, scale 1.0, with TAAU off, so that the denoiser is isolated.
- LDR-FLIP is measured on the ACES 2.0 SDR output at fixed exposure.
- Every gate requires zero NaN or Inf pixels.
- D-b runs again after M5 with TAAU on, with the same thresholds plus 2 frames.

| Gate | Scene | Pass criteria *(calibrate)* |
| :--- | :--- | :--- |
| **D-a** Demodulation fidelity | High-frequency albedo checker, detailed normal map, conductor and dielectric spheres, clearcoat on black paint | Frame 32 at 1 spp: mean FLIP ≤ 0.08. Laplacian-energy ratio to the reference over textured regions within [0.90, 1.15] |
| **D-b** Antilag | Light toggled on and off, and moved by 1 m; a glowing surface toggled; a light, a lamp and 144 lamps that keep moving; a sun that turns above a roof | Mean luminance error in the affected region ≤ 10 % of the step within 8 frames. FLIP ≤ 0.10 by frame 30. Moving: ≤ 25 % of the image 16 frames earlier remains. Below the roof the change from frame to frame is ≤ 1.25 times that under a still sun |
| **D-d** Outdoor motion | A figure of boxes runs at 4 m/s, with swinging limbs, over a floor in sun and sky light with three small lamps, at 165 fps | Relative to the lit floor, at frame 119: 8×8 block RMS on floor that stays lit ≤ 0.015; 4×4 in shadow ≤ 0.020; ≤ 5 % of the shadows 16 frames earlier remains |
| **D-d** Edges upscaled | The same figure, TAAU from scale 0.65; and the figure at rest under a camera that moves at 1.5 m/s | RMS error of the floor within 2 px of an edge of a shadow, relative to the lit floor, at frame 119: running ≤ 0.165 (0.15; 0.24 before `moved`, §7.2, and 0.17 before the raw edges of §6.2), at rest ≤ 0.12 (0.09; 0.21 before the raw edges) |
| **D-d** Still penumbrae | The shadow of a board 12 m up, beside a slab that swings, TAAU from scale 0.65 | RMS error of the penumbrae, relative to the lit floor, at frame 119 ≤ 0.05 (0.042; 0.062 while GI rays that met the slab cut the history of direct light) |
| **D-d** Uncovered lamp | A lamp whose cover shrinks in one frame, after 40 frames in the dark, direct light only | Radiance in the 4th frame over the reference within 5 % (0.995; 0.15 before the restart) |
| **D-d** Uncovered sun | A finely tessellated board that moves off the floor after 64 frames, in one step and going on, beside a second light that a wall keeps off; native and TAAU from scale 0.65 | Radiance of the uncovered floor in the 4th frame over the reference within 5 % (0.99; 0.22 before the restart). Floor always lit within 5 %, always in shadow below 2 % |
| **D-d** Shade before a mirror | A floor in the shade of a mirror, seen flat, beside a sphere that turns on the spot | Mean radiance of frames 49 to 64 over the reference within 2.5 % (0.997; 0.951 with the clamp on specular light) |
| **D-d** Approaching board | A board under sky light that comes 6 cm closer per frame, from 4.3 to 2 m | RMS variation over the view, against the board at rest: ≤ 2 times (0.93; 6.1 without the motion of the instance) |
| **D-c** Specular stability | Mirror (`r = 0`), `r = 0.15`, `r = 0.5`, a curved sphere, and a moving reflected object, under a 120-frame orbit | Per-frame FLIP p95 ≤ 0.10. Flicker (mean absolute frame-to-frame luminance delta) ≤ 1.5× the reference's. Mirror case FLIP ≤ 0.03. Ghost trail ≤ 2 px at 10 % contrast |

**As built and calibrated (M4, 2026-12-10)** in `tests/renderer/renderer_denoise_test.cpp` and
`renderer_specular_test.cpp`:
- **References**: Converge jitters primary rays (box anti-aliasing); the real-time side is
  unjittered until M5. D-c compares 8 sampled frame pairs `(k, k + 1)` against 1024-frame
  references of each frame's static scene, rather than all 120 frames at 4096.
- **D-a**: FLIP 0.053. The Laplacian-energy ratio (1.13) is taken on 4×4 block means over interior
  pixels, since the anti-aliased reference has less per-pixel energy at any denoiser quality.
  Until M6 a black glossy dielectric stands in for clearcoat on black paint.
- **D-b**: frames 1, 3 and 8 are compared with frame 64 of the same sequence, so the
  real-time estimator's own bias is not counted, measured separately on the brightening and
  darkening sides. M4: off 0.04, on 0.10, moved 0.19 of the step. Since M4b's denoiser restart
  on a discrete lighting change (§6.1): off 0.002, on 0.03, moved 0.07; FLIP at frame 30 ≤ 0.036.
  The bound is the LLD's 0.10 in all three cases. The moved case's residual sits on the glossy
  metal sphere's specular and the contact shadow, where ReSTIR confidence rebuilds.
  For a glowing surface turning on, frame 3 must reach ≤ 5 % regional error and mean FLIP ≤ 0.08
  against the after-reference. On B390 at native resolution, reducing the restart threshold from
  half to a quarter lowered frame 3 error from 5.49 % to 3.26 % and FLIP from 0.086 to 0.058.
  When the dominant glowing surface turns off, frame 3 must reach ≤ 0.5 % regional error and
  mean FLIP ≤ 0.05. On B390, dropping stale cache contributions reduced frame 3 FLIP from 0.139
  to 0.026 at native resolution and from 0.160 to 0.037 at quarter GI.
  Emitters that keep moving at 1.5 m/s (2026-12-22): the error projected on the change over 16
  frames is 0.11 for a light, 0.14 for a lamp and 0.17 for 144 lamps. Before the renderer marked
  the pixels they light it was 1.41, 0.82 and 0.67: the light pool and the shadows trailed.
  Below the roof (2026-12-27) a pixel changes by 0.38 % per frame under a turning sun and under a
  still one.
- **D-d** (2026-12-25, `renderer_motion_test.cpp`): 0.012 / 0.014 / 0.033 over three random sequences;
  the renderer before §4.2 step 6 has 0.022 / 0.031 / 0.103 and fails all three. What remains of the
  earlier shadows is the blur of the present edges: more than 4 px from them the error is below 1 %.
  Since 2026-12-26, with the disk sampling of §4.2 step 6: 0.007 / 0.015 / 0.034.
- **D-c**: p95 FLIP 0.037, flicker 0.68× the reference. Mirror FLIP is 0.055, against 0.050
  for the real-time lighting without the denoiser (a 256-frame Mean of the same frames): the
  estimator, the reference's residual noise and its anti-aliasing already exceed 0.03. The bound
  is therefore the denoiser's increment: `mirror ≤ baseline + 0.03`. Ghost trail: 13 px behind
  the object's reflection in the mirror and 25–28 px behind the object seen directly; bounds 15
  and 30 px (M4: 16 and 32). M6 widened the direct bound to 38 px: with the algorithms
  unchanged, other DI reuse random streams measured 29–35 px, and a never-taken branch in
  `bsdf.slang` moved it from 29 to 35 px through driver codegen alone. Without GI reuse it reads
  13–44 px over four GI random streams and the three rates (median 24); the bound is 50.
  - **M4b analysis**: the static converged scene alone measures 2–17 px. The estimator darkens
    the contact region by about the 10 % threshold, so part of the trail is a bias floor, not lag.
  - The rest is lag spread over the DI and GI reservoir confidences, the 32-frame diffuse
    history, the cache EMA and the stabilizer (GI reservoirs and stabilizer are removed since).
    Each knob alone (stabilizer α 0.4, DI `c ≤ 10`, GI `c ≤ 15`, diffuse history 16) gains
    1–3 px.
  - A ReSTIR temporal-gradient antilag (re-evaluating the previous sample at its old surface,
    both directions) had no measurable effect and was dropped: the lag is in sky and area-light
    occlusion folded into the reservoir weight, not in the selected sample.
  - A GI sample-validation ray cost 1.3 ms with no effect.
  - The 2 px target needs per-pixel occlusion gradients for the denoiser (an A-SVGF-style
    gradient pass). That is open after M4b.

### 6.4 Lighting grid (`FrameDesc::lightingDivisor`, `lighting_grid.cpp`)

For scenes too heavy to light every pixel. With a divisor k of 2 to 4 one pixel of each block of k × k internal
pixels is lit; which one rotates, so that every k frames cover the columns and rows of the block and every k² its
pixels. Geometry, materials and TAAU keep every pixel: the grid saves light, never detail of surfaces. Frames that
TAAU does not resolve (another accumulation mode, ray reconstruction, the solid view) or that show toon surfaces
ignore it. The default is 1; a game asks for it with `lighting_rows` (shipping.md §7).

- **Two frames in one.** `lighting_inputs` copies the visibility of the picked pixels, and `resolve_lit` shades them
  into G-buffer targets of the grid's size with the mip bias of the full frame. All passes of §4 to §6.2 then run as
  they are, with a second `FrameConstants` whose jitter is that of the picked pixel (`lightingConstants`,
  `kFrameLightingGrid`). `swapGrids()` exchanges the extents and ids while such a pass is declared or recorded.
- **Rays.** Loops that average several rays per pixel take half of them (`extraRays`), and a ray tests at most 16
  cut-outs. TAAU and the histories average more frames instead. Indirect paths pass at most 2 dielectric interfaces
  there (`kGridIndirectInterfaces`), not 8, and play Russian roulette from their second
  vertex on, not the fourth (`kGridRouletteBounce`): each pass waits for its longest path.
  One saving holds without a grid, too: indirect paths go on from a dark varnish at most twice as often as it reflects
  (`kSpecularContinuation`).
- **`dn_spread`** (`denoise_spread.slang`, before `dn_temporal`): one outlier on the grid covers k² pixels. Within
  tiles of 32 × 32 lit pixels that shift every frame, a sample too bright for the capped mean of its surface (instance
  and facing axis) gives the excess to the other pixels of that surface. The sum stays the same. A metal shows something
  else at every turn of its normal, so it shares only within cells of its normals (0.35 wide, elsewhere in every frame) and
  patches of 8 × 8 lit pixels: across a whole bowl its highlights went dark, and across a tile the dark image of a bottle
  in it filled up. A pixel's share follows the square of the light that its history holds, so shadows stay dark; in
  proportion without a cap, bright pixels grew at the cost of the others until they were white. On metals the share is
  linear, as in small patches the square made clouds out of noise. Direct light is shared there too: without that a
  brushed counter under glasses broke up into black and white blocks while the camera rested.
  From roughness 0.6 on, where metals have no ray of their own, their indirect light is shared across the whole tile
  like that of other surfaces: it varies slowly there, and the few GI rays of a patch left gray clouds on the counter.
- **Histories.** The lit pixel of a block changes every frame, and with it the surface. Without a fitting history there or in
  the 8 blocks around, `dn_temporal` takes one of those whose normal is up to 41° off (`standsIn`) instead of
  starting over; up to 60° gave fewer dark dots yet, but blurred more. So does the light of another instance on the same
  plane, with nearly the same normal and roughness: where two walls coincide, each jitter shows the other one, and the
  whole wall lost its history every few frames.
- **`dn_compose`** (`dnComposeSparseMain`) gives every pixel the light of the four lit pixels around it on its plane and
  with its orientation, or of the next five on its side where none fits, and its own material.
- **Seen light** (`shaders/common/seen_light.slang`). A reflection or GI ray that ends on a surface which the previous
  frame showed takes that surface's light from the denoiser's histories instead of drawing one lamp among hundreds.
  The ray decides what is seen; nothing is searched in the image, so this is not a screen-space reflection. Surfaces
  smoother than 0.35 are left out, as their light depends on the direction.
- **Samples of single pixels** (`shaders/common/pixel_samples.slang`). To the histories of the grid a block is one
  pixel. What changes from one pixel to the next therefore also keeps the samples taken at each pixel of the frame, up
  to 24 (6 in motion), in 8 bytes: glass (`glass_gather`), reflections of opaque surfaces smoother than 0.4, with
  the direct light of metals, and all light of pixels beside an edge (`specular_gather`). `translucent_upsample` and
  `dn_compose` weigh them against the grid's filtered value, which counts as a few samples. Bright outliers weigh less
  in the mean and in the filters; `withOutliers` returns their energy, spread over the instance's pixels up to 12 away, but
  a pixel brighter than its surroundings gains no more than they do. On a flat pane it spreads over 1.5 pixels only: a
  lamp behind it is whole there, not broken up into dots, and had a halo 10 pixels wide (28 instead of 8 nits). On clear glass `translucent_upsample` also takes in the
  samples up to 2 pixels away (`smoothSamples`) that differ by no more than the noise of so few samples explains, so
  the area shrinks as they add up. A switched lamp or a moving instance cuts the count to 1.
  The samples of a mirror move with its image. A flat pane that moves over what it shows drops its samples, as the
  frame has that image in full detail; carried along with the pane, they drew the room behind a door out into streaks.
  Where the pane's frame hid the image before, the layer is reactive for TAAU.
- **Unlit samples.** Where none of the lit pixels around lies on a pixel's own surface, compose marks the sample.
  TAAU lets it count 2 % and keeps its history.
- **Relighting.** 16 pixels lit with the normal of one lose the joints of bricks, the letters of signs and the leaves.
  di_reuse therefore also writes the mean direction of the direct light (`SignalSlots::direction`: the sum of l · L / cos
  and of l), which the denoiser accumulates and filters like that light. Compose scales the direct light of a pixel by
  what its normal receives from that direction over what the lit normals did, from 0.1 to 3 times. After the temporal
  pass the direction is corrected so that the lit normal gets a factor of exactly 1: histories pass light on between
  normals up to 25° apart, and surfaces that lamps graze turned black. Below a mean cosine of 0.25 the scale fades out.
- **Direct light that comes into view.** One sample in several finds a lamp, so a few dark frames prove no shadow. On
  the grid the variance of a history below 48 frames is at least that of its 3 × 3 neighbors, fading from 24 on;
  otherwise the À-Trous filter left black dots, a block wide, wherever the camera uncovered a wall.
- **Glass** (§9.2) is traced at the lit pixels, on async compute beside the lighting. `resolve` moves to async compute
  only without glass in view: there it held up `translucent_resolve`, and the frame with it. `visibility` is a
  concurrent resource on the grid, as passes of both queues read it at once.
- **Formats.** Radiance, the upscaled image and the bloom levels are Rgba16F, half of the bandwidth. A visible sun is
  brighter than f16 holds, so a directional light whose disc exceeds 65504 nits keeps them at Rgba32F. Compose clamps the
  odd brighter lamp.

Bistro at night, RX 7900 XT, native 3840×2160, k = 4 with GI at `Quarter`, camera moving, GPU time of a frame as the mean
of 40: 13.4 ms over nine recorded routes, 14.2 ms on the slowest. At commit c9453d99, before the seen light, the samples
of single pixels and glass at every lit pixel, it was 11.6 and 12.8 ms. Views of the published ORCA pictures, against two path-traced
references of 512 samples:

| Measure | in3 before → after | in1 before → after | night before → after |
| :--- | :--- | :--- | :--- |
| Detail kept at 0.8 / 1.6 / 3.2 px | .35/.63/.80 → .39/.67/.83 | .41/.66/.81 → .45/.68/.84 | .59/.78/.90 → .58/.76/.87 |
| Bright dots per Mpx | 2629 → 1383 | 2039 → 706 | 1446 → 567 |
| Dark dots per Mpx | 4331 → 899 | 3513 → 1083 | 1989 → 989 |
| Pixels that jump by more than 25 % per Mpx and frame, still camera | 1678 → 13 | 2315 → 669 | 1600 → 11 |

Walking to the door at 1080p with k = 2, RMS error in stops of blocks 16 px wide against 2048 samples: 0.67 → 0.56 in the
left half of the picture, 0.93 → 0.49 at the door windows. References of 256 samples show the dark parts of this place 12 %
too bright, as the display curve lifts their noise.

Known costs: paving stones have slightly less contrast at the scale of 1 to 2 px, near glass keeps bright dots while the
camera moves, and the door windows are 13 % darker than the reference in that walk (19 % before). Thick glass is too dark while the
camera rests: a mug has 58 of 91 nits, the foot of a tall glass 30 of 48 (82 and 57 in motion), thinner parts all of their light. The samples
themselves are right (78 and 47 nits as a plain mean). A reach of 16 pixels gave 68 and 35 nits, but washed out the contrast in the glass.

## 7. Jitter, TAAU and Dynamic Resolution

### 7.1 Jitter and frame constants

**Jitter**: Halton(2, 3) in internal pixels, with `phaseCount = clamp(8 · (native/internal)², 8, 32)`.

How the jittered and unjittered matrices are used:
- `visbuffer` rasterizes with the jittered projection.
- Motion is computed from the *unjittered* current and previous clip positions. `resolve`
  writes it for every covered opaque pixel from the analytic surface, and zero for the background.
  The VisBuffer no longer emits opaque motion or clears the reactive mask; resolve initializes
  the latter before translucent passes write it. The refracting prepass retains rasterized motion.
  The current point comes from
  the ray-plane distance, and the previous point adds the instance's transform difference, which
  is exactly zero for a still object. The rasterizer interpolates the previous clip position
  across the triangle; on the gallery's 1000 m floor that was off by up to 0.4 px with a still
  camera, so `dn_temporal` resampled its history by that much every frame and blurred static
  shadow edges over 10–25 px. The analytic motion stays below 0.001 px. Temporal64 RMSE:
  glass 5.93 → 4.18, clearcoat 4.47 → 2.87, metals 5.75 → 5.42, anisotropy 5.07 → 4.75.
  Scenes whose old error was only 0.01–0.06 px lose that slight recurrent blur and come out a
  little noisier: mirror0 3.83 → 3.89, fog 9.04 → 9.38, night 14.59 → 14.72. `resolve` costs
  about 0.02 ms more on A4.
- `resolve` reconstructs with the jittered `inverseViewProjection`, matching the rasterized pixels.
- `dn_temporal` keeps the denoiser histories on the *unjittered* internal grid: it reprojects
  with the motion alone, so each history texel averages its pixel's samples over the jitter
  sequence and a still camera reads it texel-exact. Following the jitter (sampling the previous
  frame at its jittered position) resampled the histories bilinearly every frame and blurred
  edges over 6–8 pixels under TAAU; the #58 glass shadows read 1.33× their reference mean that
  way, 0.97× now. The ReSTIR DI and GI temporal reuse reads the same grid (nearest texel,
  `previousUnjitteredPixel`). Following the jitter, `floor(0.5 + Δjitter)` of Halton(2, 3) is not
  zero-mean: over 8 phases the nearest texel drifted by (+1, −3) pixels, so on a still camera every
  GI reservoir marched about 12 pixels diagonally over its 30-frame confidence. That drew diagonal
  streaks on flat walls and dragged near-crease samples along creases into a feathered fringe
  (2026-12-14; mirror0 seam band RMSE 7.35 → 4.91 with the §6.2 changes below). The translucent
  denoiser (§9.2) reads its history on the same grid since 2026-12-16: following the jitter
  spread a refracted sun (one pixel, ~10⁴× its neighbors) over ±5 pixels, and its ring hid one
  pixel at zero. Gallery glass view: translucent-layer error 0.149 → 0.092, SDR RMSE 4.14 → 3.89.
  The jitter resample had also blurred noise; the tracked history went from 4 to 8 frames to
  compensate (glass view test: smooth sphere moving error 0.0629 → 0.0659, static unchanged). `accumulate`
  (Mean and Converge) reads its history per pixel, without reprojection.
- `pick` no longer reads the VisBuffer. It traces an unjittered primary `RayQuery` at native
  `(u, v)`, so it also sees glass and alpha-blended surfaces.

**New `FrameConstants`**:
- `jitter` and `prevJitter`;
- `internalExtent`, `prevInternalExtent`, `nativeExtent`;
- `prevOriginDelta`: `float3(prevCameraPos − cameraPos)`, computed in double on the CPU. It rebases
  every previous-frame position (Charter §6.3).

**Cross-frame UVs**: any internal-resolution history is sampled at
`uv · prevInternalExtent / allocatedExtent`, clamped to
`(prevInternalExtent − 0.5) / allocatedExtent`, so padding texels are never read.

### 7.2 TAAU (`taau`, internal → native, after the translucent composite)

1. **Current sample**: Gaussian reconstruction from the 3×3 internal samples around the output
   pixel's jittered position, with σ = 0.4 *native* pixels. A σ fixed in internal pixels
   (0.25–0.6 swept) measured worse at every scale below 1.
2. **History**: motion dilated to the closest-depth sample in 3×3; 5-tap Catmull-Rom history
   sampling.
   - The depth is that of the depth buffer, which holds the nearest glass, as `motion` does (2026-12-28).
     The G-buffer position holds what is behind the glass: the outline of glass was not dilated.
   - Where a mirror's specular albedo exceeds its diffuse one, `dn_temporal` replaces `motion` with that
     of the image (§6.2), as `translucent_temporal` does behind refracting surfaces (2026-12-26). FSR,
     motion blur and frame generation read the same motion. When a vendor's upscaler denoises,
     `dn_temporal` does not run and the motion stays that of the mirror.
   - The dilation prefers samples that do not show a mirror's image (`dn_compose` marks those that do with
     0 in the alpha of the radiance; 2026-12-28). The side of a turning mirror's frame that is farther away
     than its glass took the motion of the image: it lost its history, went down to 0.4 of its light and
     left a trail one to two pixels wide. FSR 3.1 and the vendors' upscalers dilate on their own and still do.
3. **Rectification**: YCoCg variance clip, γ = 1.0, rising to 1.25 when history length exceeds 8,
   intersected with the range of the 3×3 samples. Beside a hard edge the variance box alone reaches past
   both sides and kept the overshoot of the Catmull-Rom history as a line of dark dots.
4. **Blend**:
   - Anti-flicker weight `1 / (1 + Y · exposure)`, computed on exposure-scaled luminance.
   - `α = max(1 / historyLength, max(0.8 · reactive, moved))`, with history length dropped toward 0
     by `moved` (`min(lerp(historyLength, 0, moved) + 1, max(16, phaseCount))`) and the anti-flicker
     weight faded out by `moved` so dark shadow history does not cling to newly lit pixels (2026-12-26,
     #442).
   - `moved` (2026-12-26) is lighting that moves over a surface, a shadow edge above all, which motion
     vectors do not describe. It rises from 0 to 1 while the mean of the history over the 3×3 samples'
     area differs from their mean by 0.3 to 0.7 of their deviation (0.5 to 0.9 before #442). The
     current sample then widens to σ = 0.42 internal pixels (0.5 before #442), as one frame alone
     would show the internal grid. Without it, the clip box of a pixel near the edge holds both sides
     and keeps the old edge until the edge has left the box: shadows of moving objects lagged, and
     their edges had steps of 3×3 internal pixels (D-d moving shadow edge RMS 0.24 → 0.15 → 0.12).
     `moved` is also 0 where the 3×3 samples do not lie on one plane (2026-12-27, `onePlane`): an edge of the
     geometry passed for a shadow edge and dropped the history that hid the noise of a lamp beside it.
     `moved` is 0 where the age of dynamic direct light (`dn_dynamic`, §6.2) is 0. A still line thinner
     than an internal pixel looks the same to the test: some jitter phases miss it, the clip drops it from
     the history, and the next phase that hits it came back at α = 0.8, a flash once per jitter sequence
     (D-d: 0.44 of the light of such lines, now 0.10, as without `moved`). Telling lines from shadow edges
     by their shape instead cost a quarter of what `moved` gains, as the raw samples of a moving edge
     (§6.2) hold single bright and dark pixels.
5. **Resets**: `history_reset` resets the pixel; discrete lighting steps reset the history
   with the denoiser (§6.1). So does a pixel around which `dn_temporal` found at least 7 of the
   3×3 surfaces nowhere in the previous frame (2026-12-28, `uncovered`), at no cost in memory. The
   variance clip lets the light of what moved away through where it lies between those of the background's
   pixels: within 4 frames of a fast object, the error on a striped background was 0.24, now 0.16. Fewer
   than 7 would restart still outlines and thin bars, which the jitter shows only at times, so a strip
   narrower than about 3 internal pixels per frame is left to the clip. So is what glass uncovers.
6. **Stage 6 inputs**: `taau` will also write `motion_native` (native pixels) and `depth_native`
   (the dilated, unjittered nearest depth). *M5 status*: deferred until their first stage-6
   consumer (`dof`, `motion_blur`) lands.

### 7.3 Dynamic resolution

- **Scale range**: [0.5, nominal] per axis, in steps that keep the internal extent a multiple of
  8 px. Internal targets and histories are allocated at the nominal scale, so a scale change
  never reallocates (§2.1).
- **History across a scale change**: internal histories are addressed through
  `prevInternalExtent` (§7.1). The changed footprint costs the denoiser a 50 % history-length cut.
- **Controller** (`Taau::frameBudgetMs`; `taau.cpp`):
  - Measures the time the graphics queue spends on the frame's passes, the union of their
    intervals. Until Phase 7b B6 it measured the lighting passes only and the caller subtracted a
    guess for the rest, which holds on one scene and one GPU. Frame F reads the timings of frame
    F − 3 (`kFramesInFlight` + 1 back), and `RenderGraph::passTimingsFrame()` names it.
  - Each sample counts once, and only if the controller rendered its frame at the current extent
    and operating point (nominal scale, budget, native extent). A new operating point restarts
    the window, so a resize or enabling the budget never mixes in older timings (#96 A28).
    `GpuStats::scaleSampleFrames` lists the frames in the open window.
  - Averages 8 such frames before deciding, so it steps at most once per 10 frames.
  - Holds the time inside [0.9, 1.0] × budget (10 % hysteresis) and aims at 0.95 × budget.
  - PI in log-scale units: error `½ ln(0.95 · budget / measured)` (cost follows scale²), gains
    0.8 and 0.2; the integral resets inside the band and on every extent change. The part of the
    frame that does not scale makes a step fall short, and the next window closes the rest.
  - The budget is the caller's. It leaves room for the spread of the frames and for the gaps between
    the queue's passes, which the frame time of the gates counts: A4 uses 7.7 ms for a median of
    8 ms, G-budget (geometry.md §9) 14.25 ms for a p95 of 16.6 ms.
- **Fixed scales**: `Taau` without a budget, as quality presets.
- **Fit to memory** (`FitMemory`; #278), which the Mirror-0 window uses: native resolution without
  TAAU while its targets fit the `TransientTargets` budget, else TAAU at the highest scale that
  does, in steps of 1/16 down to 0.5.
  - A frame that runs out of memory has submitted nothing yet, because the graph allocates the
    blocks of every frame slot before the first submission; it is declared again at the next scale
    down. The first search starts at native.
  - Later searches start from a measurement (#299). At a new target extent the renderer releases the
    old targets, reads how much of the budget is left, and scales what the last search's targets
    took: TAAU's two histories with the native extent, 8 MiB of fixed-size targets not at all, the
    rest with the memory of a texture at the internal extent. It starts at the highest scale whose
    estimate exceeds the budget by at most 3 %, as drivers pad every format and extent differently.
  - The first frame that fits is measured in turn. If no scale failed before it and its own
    measurement puts a higher one at most 1 % over the budget, the next frame moves there: the old
    measurement was too high, say because glass with its own histories has left the scene since.
  - At the same extent the scale otherwise only falls. Frames that cannot scale, such as captures
    between two window frames, keep it.
  - With `frameBudgetMs`, the controller above holds the frame time below the scale that fits. These
    frames run TAAU at native resolution too, so that a step needs no new targets.
  - The Mirror-0 scene at Low and the 8 GB tier: 2048×1152 is native, 2304×1296 renders at 0.875,
    2560×1536 at 0.75 and 3840×2160 at 0.5.

  - During a compositor-reported interactive resize, the standalone Mirror-0 window uses TAAU
    at 0.5 as a preview and keeps the swapchain at the compositor's size (#505). It returns to
    the normal memory fit when the resize ends, even if the last configure keeps the same size.
    The preview requires the native Wayland xdg-shell path and the default TAAU upscaler. MCP
    sessions, vendor upscalers and frame generation keep their configured rendering path.

**Gate T**: static views, and a moving 60-frame dolly, at each scale below, against a native
Converge reference. Static views are measured at frame 32; moving views per frame, at p95 ≤ the
static bound + 0.03.

| Scale | Mean FLIP | M5 measured (static, dolly p95) | 2026-12-13, before / after unjittered `dn_temporal` (§7.1) |
| ---: | ---: | ---: | ---: |
| 1.0 | ≤ 0.045 | 0.039, 0.057 | 0.025, 0.043 / 0.023, 0.042 |
| 0.75 | ≤ 0.05 | 0.045, 0.063 | 0.033, 0.049 / 0.029, 0.047 |
| 0.67 | ≤ 0.055 | 0.047, 0.066 | 0.035, 0.052 / 0.030, 0.050 |
| 0.5 | ≤ 0.07 | 0.060, 0.085 | 0.050, 0.071 / 0.044, 0.070 |

FSR 3.1 (§7.4), DLSS (§7.5), FSR 4 (§7.7) and XeSS (§7.8) have the same bounds. Ray
reconstruction (§7.6) has 0.035 static and 0.047 in the dolly at every scale. On an NVIDIA L4,
2026-12-25, DLSS 310.4.0 (static, dolly p95):

| Scale | TAAU | FSR 3.1 | DLSS | DLSS Ray Reconstruction |
| ---: | ---: | ---: | ---: | ---: |
| 1.0 | 0.024, 0.052 | 0.031, 0.043 | 0.022, 0.045 | 0.020, 0.025 |
| 0.75 | 0.031, 0.060 | 0.037, 0.055 | 0.028, 0.056 | 0.024, 0.030 |
| 0.67 | 0.033, 0.065 | 0.043, 0.062 | 0.031, 0.061 | 0.027, 0.032 |
| 0.5 | 0.049, 0.082 | 0.060, 0.076 | 0.045, 0.073 | 0.032, 0.042 |

TAAU and FSR 3.1 measure within 0.001 of this on the RX 7900 XT (RADV). There, on the same
day:

| Scale | FSR 4.1.2 | XeSS 2.0.2 |
| ---: | ---: | ---: |
| 1.0 | 0.030, 0.043 | 0.022, 0.043 |
| 0.75 | 0.036, 0.057 | 0.028, 0.053 |
| 0.67 | 0.036, 0.058 | 0.030, 0.058 |
| 0.5 | 0.049, 0.067 | 0.040, 0.068 |

The bounds were calibrated in M5. The original 0.03 and 0.04 at scales 1.0 and 0.75 sit below the
denoiser's own residual on this view (D-a: 0.051 without TAAU).

D-b (§6.3) re-runs through TAAU at 0.75: region error after 8 frames ≤ 0.071 of the step, FLIP
after 30 frames ≤ 0.048, against the same bounds.

The controller gate (`runtime.gpu.perf`) is a 2000-frame camera random walk through the A4 room
at 1440p, on every GPU: its budget, 70 % of the frame time at the nominal scale, scales with the
GPU. It must make ≤ 6 scale changes per 60 frames. The p95 frame time must be ≤ 1.10 × budget,
excluding frames pinned at 0.5. Phase 7b B6 measured at most 1 change per 60 frames and a p95 of
5.61 ms against a 5.65 ms budget on the RX 7900 XT.

**Image review** (roadmap VLM gate, 2026-12-25). A multimodal model compared the Temporal captures of
the upscalers at scale 0.5, 960×544 → 1920×1080, with Converge (1024 frames): Mirror-0 with
`--pan 1`, and `gallery_foliage`, `gallery_glass`, `gallery_animation` and `gallery_night`. It looked at the
three regions of each view that differ most from Converge.
- None of them leaves a trail behind moving objects or a wrong color.
- FSR 4 has the cleanest edges, then XeSS. TAAU shows steps on moving shadow edges. FSR 3.1 leaves
  ragged edges and bright dots on thin rims.
- FSR 4 and XeSS keep small dark specks of the denoised image that TAAU and FSR 3.1 mostly remove.
- At half resolution all four lose links of the thin lantern chain under the pan. Blur of thin shadows, and
  noise in glass and in reflections of small lights, are in their common input.

DLSS and Ray Reconstruction were reviewed the same way on an NVIDIA L4 with DLSS 310.4.0, next to TAAU
on the same GPU. RMS error of the 8-bit sRGB image against Converge, whose own noise is included:

| View | TAAU | DLSS | Ray Reconstruction |
| :--- | ---: | ---: | ---: |
| Mirror-0 | 6.72 | 6.68 | 6.44 |
| `gallery_foliage` | 7.78 | 6.99 | 6.08 |
| `gallery_animation` | 10.81 | 9.96 | 7.33 |
| `gallery_glass` | 8.94 | 8.97 | 7.42 |
| `gallery_night` | 18.56 | 19.02 | 20.03 |

- Neither leaves a trail behind moving objects. Both lose links of the lantern chain as well.
- DLSS has cleaner object edges than TAAU. It sharpens what the denoiser leaves: grain in shadows, small
  dark specks, ragged edges in glass, and a rough fringe in the area that a moving leg uncovers.
- Ray Reconstruction is clearly the best in the first four views: sharp shadow edges and rims, smooth edges
  in glass, and no fringe behind the leg. Dark areas show a faint regular grid when brightened.
- It is the worst in `gallery_night`. Reflections of the many small lights stay grainy, the lights turn into
  small crosses, and the reflections in the metal balls lose their color.

### 7.4 FSR 3.1 (`Upscaler::Fsr3`, `fsr3.cpp`)

`Taau` and `FitMemory` name the upscaler. TAAU is the default. This one is the super-resolution of
the FidelityFX SDK 1.1.4 (MIT).

**Integration.** The passes are AMD's own HLSL headers, fetched unmodified, pinned by SHA-256, and
compiled by the pinned Slang (Charter §10.4 has the same rule for denoisers). They run as passes of
the render graph on every GPU and both systems. The SDK's Vulkan backend, its GLSL shaders and its
libraries are not used. What the engine supplies instead is `shaders/common/fsr3_callbacks.slang`,
the access to constants and textures, and the two pyramids.

**Why not a newer SDK.** Releases 2.x ship the upscaler as signed Windows libraries without source.
FSR 4 (§7.7) is that kind of library.

**What it shares with TAAU**: the jitter sequence, the native color history, the dynamic resolution
and the memory fit of §7.3, and the resets. A switch between the two restarts the history. FSR's
own histories are released when a frame uses TAAU.

| Pass | Extent | Work |
| :--- | :--- | :--- |
| `fsr3_clear` | native | Clears the locks and the reconstructed depth |
| `fsr3_inputs` | internal | Luma; dilated motion and depth; scatters the depth to the previous frame |
| `fsr3_luma_pyramid`, `fsr3_shading_pyramid` | internal | Half-size farthest depth; three levels of luma change |
| `fsr3_shading` | ½ internal | Shading change |
| `fsr3_reactivity` | internal | Disocclusion, `reactive`, accumulation, new locks |
| `fsr3_instability` | internal | Luma flicker over four frames |
| `fsr3_accumulate` | native | Lanczos upsampling, rectified history, output |

**Conventions**:
- Colors enter pre-exposed, and `exposureRatio` rescales the history. Unexposed values would
  overflow half floats.
- Depth is `1 / view z` of the G-buffer position, 0 for the sky, whose motion is reprojected from
  the view direction.
- The SDK's jitter is the negated `jitter` of §7.1. With the other sign, the static FLIP of gate T
  at scale 0.5 rises from 0.060 to 0.070.
- The transparency-and-composition mask is empty: `reactive` covers translucent surfaces.
- The sharpening pass (RCAS) is left out.

**Choice.** TAAU stays the default. Gate T puts FSR ahead in motion and behind on static views, and
FSR costs more. On the A4 scene, 1080p → 1440p on an NVIDIA L4: 1.9 ms for the FSR passes against
0.84 ms for `taau`, and 62 MiB more targets. On the RX 7900 XT: 0.72 ms
against 0.27 ms.

A player picks it in `runtime::Settings::upscaler`, an agent with `render_settings`, and the
samples take `--upscaler taau|fsr3|dlss|dlss-rr|fsr4|xess`.

### 7.5 DLSS (`Upscaler::Dlss`, `vendor_upscale.cpp`, `rhi/src/dlss.cpp`)

DLSS super resolution through NVIDIA NGX, on NVIDIA GPUs. It is optional: the repository holds no
NVIDIA file, and a build without the SDK has no DLSS.

**Build.** Download the [DLSS SDK](https://github.com/NVIDIA/DLSS), accept its license, and configure
with `-DKAGAMI_NGX_ROOT=<SDK>`. Linux x86-64 only for now. The model library is loaded at run time
from `KAGAMI_NGX_FEATURE_DIR`, by default the SDK's `rel` directory, and in shipping builds from the
directory of the executable. Packages contain it only on request ([shipping.md](./shipping.md) §7).

**The SDK must suit the driver.** NGX checks the signature of the model library, and a driver rejects
libraries it does not know. Driver 580.82.07 runs 310.4.0. It rejects the signatures of 310.5.3,
310.7.0, 310.9.1 and 310.9.16, and does not run 310.6.0 either. The log then says
`NGX reports no SuperSampling.Available`. `libnvidia-ngx.so.1` of the driver must be on the library
path.

**Release duties.** Packages of `kagami_export` do not contain DLSS. Whoever ships a game with it has
to follow NVIDIA's license.

| Pass | Work |
| :--- | :--- |
| `vendor_inputs` | Pre-exposed color, reversed depth, and motion with that of the sky |
| `vendor_upscale` | `CommandList::tryUpscale()` |
| `vendor_output` | Removes the exposure, or takes this frame's nearest samples if the upscaler failed |

**Interface.** `CommandList::Upscale` names no vendor: it holds what the temporal upscalers of all
vendors read. `vendor_upscalers.cpp` keeps what they share: extents and failures. A build
contains the `VendorBackend` of a vendor only with its SDK.

**Conventions**:
- NGX wants the offset of the image, the negated `jitter` of §7.1. With the other sign, the static
  FLIP of gate T at scale 0.5 rises from 0.045 to 0.072.
- DLSS keeps its own history. A switch to another upscaler frees it.
- NGX clears its output image, which therefore needs the transfer-destination usage.

**Fallback.** `Renderer::upscalerAvailable()` tells whether the build, GPU and driver have DLSS; menus
and `render_settings` offer it only then. Otherwise `Upscaler::Dlss` renders with TAAU. So does an
extent at which DLSS fails, until the extent changes: it refuses an output of 40×27.

**Tests** cover it where it is available; `KAGAMI_REQUIRE_DLSS=1` fails a run without it. Hosted CI
has no NVIDIA GPU and never runs DLSS.

**Cost** on the A4 scene, 1080p → 1440p on an NVIDIA L4: 2.75 ms for the three passes, 2.0 ms of it
DLSS itself, against 1.9 ms for FSR 3.1 and 0.82 ms for `taau`. The engine's targets are 60 MiB
smaller than with TAAU, but the driver reports 142 MiB more in total: NGX allocates its own.

### 7.6 DLSS Ray Reconstruction (`Upscaler::DlssRr`)

One network denoises and upscales, in place of the engine denoiser (§6) and TAAU. Build, driver,
license, fallback, tests and the three passes are those of §7.5; `CommandList::tryRayReconstruction()`
takes the place of `tryUpscale()`. Its model is a second library (`nvngx_dlssd`) with its own
availability.

**What still runs of §6**:
- `dn_dynamic`, because ReSTIR DI reads the age.
- `dn_guide`, only with a toon surface in view: the instance ids that `dn_temporal` writes otherwise.
  `toon_temporal` reads those of the previous frame.
- `dn_compose`, on the raw signals. Aerial perspective, fog and the translucent surfaces are thus in
  the color that the network sees.

The other histories and the À-Trous sets are not allocated. A switch to or from another upscaler
frees one set before it creates the other, and restarts the denoiser.

**Guides**: `diff_albedo`, `spec_albedo`, `normal_roughness`, and the matrices of the unjittered camera.

**Fallback.** A frame with `Readback::Denoiser` uses TAAU, as does everything that falls back in
§7.5. A frame whose evaluation fails shows its raw signals; the next one uses TAAU.

NGX copies the network's weights again whenever the internal extent changes, which dynamic
resolution does. Its own barriers do not order these copies after those of earlier frames, so
`dlss.cpp` does.

**Choice.** Gate T (§7.3) puts it closest to the reference at every scale, by the widest margin in
motion. The image review (§7.3) agrees, except for a night scene with many small lights, where it is
the worst. It also costs the most. On the A4 scene, 1080p → 1440p on an NVIDIA L4, the whole frame takes
23.8 ms, against 20.1 ms with the engine denoiser and TAAU and 22.6 ms with the engine denoiser and
DLSS. The network alone takes 8.6 ms. The engine's targets are 296 MiB smaller than with TAAU, and
the driver reports 71 MiB more in total.

### 7.7 FSR 4 (`Upscaler::Fsr4`, `rhi/src/fsr4.cpp`)

AMD's neural upscaler, on Radeon GPUs. Interface, passes and fallback are those of §7.5. AMD ships
it with Vulkan support since FSR SDK 2.4.0, only as a signed Windows library.

**Build.** Get the [FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), accept its
license, and configure a Windows target (MSVC or MinGW-w64) with `-DKAGAMI_FSR_SDK_ROOT=<SDK>`. The
library, `amd_fidelityfx_upscaler_vk.dll`, is loaded at run time from the directory of the
executable, else from `KAGAMI_FSR_RUNTIME_DIR`, by default the SDK's `signedbin`. Shipping builds
look only next to the executable and in the system directory. Packages contain it only on
request ([shipping.md](./shipping.md) §7).

**Availability.** The library also holds FSR 3.1 and 2 and falls back to them. `Upscaler::Fsr4` is
available only if it offers a version 4 for the GPU. The engine has FSR 3.1 on every GPU (§7.4).

**Linux.** The Windows build runs it under Proton. Checked with Proton-CachyOS on an RX 7900 XT with
RADV 26.3.3, the only configuration tested so far: neither Windows nor an RX 6000 or 9000 has been.
Plain Wine 11.23 offers no version 4.

**Conventions**:
- The library cannot see which features the device was created with. Builds with the SDK enable what
  its shaders use on RDNA 3: 8-bit integers, integer dot products and linear compute derivatives.
- `robustBufferAccess` is on as well: GPU-assisted validation finds stores beyond the end of a
  buffer, which are undefined without it.
- `jitter` is negated as for DLSS. With the other sign, the static FLIP of gate T at scale 0.5 rises
  from 0.049 to 0.082.
- It needs an exposure, from a texture or its own. The engine uses the library's automatic one, on
  colors whose pre-exposure it is told.

**Tests.** With the SDK, a cross build also has the GPU test programs, to be run by hand under
Proton; `KAGAMI_REQUIRE_FSR4=1` fails a run without FSR 4. Synchronization validation finds no
hazard. Validation does report defects inside AMD's shaders, which the engine cannot fix:
three-component writes to four-component images (`OpImageWrite-08795`), an image declared `rgba32f`
but bound as `rgba8`, and a race on shared memory in the automatic exposure.

**Choice.** Gate T puts it ahead of FSR 3.1 below native resolution, except at 0.75 in motion, and
ahead of TAAU in motion; TAAU stays better on static views above scale 0.5. On the A4 scene,
1080p → 1440p on the RX 7900 XT, the three passes take 1.78 ms, 1.54 ms of it FSR 4, against 0.72 ms
for FSR 3.1 and 0.27 ms for `taau`. The library says it uses 181 MiB; the driver reports 682 MiB
more in total than with TAAU.

### 7.8 XeSS (`Upscaler::Xess`, `rhi/src/xess.cpp`)

Intel's neural upscaler, on GPUs of all vendors. Interface, passes and fallback are those of §7.5.
Intel ships it as a Windows library only.

**Build.** Get the [XeSS SDK](https://github.com/intel/xess) 3.0.2, which holds version 2.0.2 of the
super resolution, accept its license, and configure a Windows target with
`-DKAGAMI_XESS_ROOT=<SDK>`. `libxess.dll` is found like the library of §7.7, with
`KAGAMI_XESS_RUNTIME_DIR` for development builds. It enters packages like that library.

**Device.** The library names the device extensions and features that it needs, so it is loaded
before the device is created. On the RX 7900 XT that is `VK_EXT_mutable_descriptor_type`, 8-bit
integers and integer dot products.

**Platforms.** Checked with Wine 11.23 on an RX 7900 XT (RADV 26.3.3) and natively on Windows 11 Pro
(`10.0.26300`) on an Intel Arc B580 (driver `32.0.101.9261`, XeSS SDK 3.0.2, `libxess.dll`
`2.0.2.68`).

**Conventions**:
- `jitter` is negated as for DLSS. With the other sign, the static FLIP of gate T at scale 0.5 rises
  from 0.040 to 0.072.
- The colors are exposed already, so the exposure scale is 1. Its automatic exposure measures 0.001
  to 0.002 worse in gate T.
- The quality setting is always Balanced. It bounds the input extent from below, here at half the
  output, and does not change the image.

**Tests.** As in §7.7, with `KAGAMI_REQUIRE_XESS=1` (plain Wine on Linux; native on Windows). On both
the RX 7900 XT and the Arc B580, synchronization validation reports nothing, and all three upscaler
checks pass (`upscalers keep the light*`, `every renderer pass runs*`, gate T). GPU-assisted
validation on the RX 7900 XT reports one race on shared memory inside Intel's shaders (not run on the
B580, where the renderer cases time out under GPU-AV, #231). On the B580, gate T measures static /
dolly p95 FLIP of 0.0212 / 0.0413 (scale 1.0), 0.0273 / 0.0514 (0.75), 0.0298 / 0.0560 (0.67) and
0.0393 / 0.0652 (0.5).

**Choice.** On static views gate T puts it closest to the reference of all upscalers that keep the
engine denoiser; in motion it is level with FSR 4. On the A4 scene, 1080p → 1440p on the RX 7900 XT,
the three passes take 1.29 ms, 1.05 ms of it XeSS, against 1.78 ms for FSR 4 and 0.27 ms for `taau`,
and the driver reports 111 MiB more in total than with TAAU. On the Arc B580, the three passes take
1.52 ms (0.21 ms inputs, 1.15 ms XeSS, 0.16 ms output), against 1.74 ms for FSR 3.1 and 0.62 ms for
`taau`, and the driver reports 140.5 MiB more in total than with TAAU.

### 7.9 Input latency (`rhi::Device::waitForInput()`)

Two frames are in flight. When the GPU is the limit, the CPU therefore waits in every frame, and input
that was read before the wait is old before its frame is recorded. A program with a window calls
`waitForInput()` right before it reads the input. The call waits for what `beginFrame()` would wait
for. Where the device has `VK_AMD_anti_lag` (`OptionalFeatures::antiLag`), it then tells the driver
that a frame starts, and the driver holds the CPU back until the GPU is nearly free (`drainGpu`). `present()`
marks the end of the same frame. RADV has the extension since Mesa 26.3. Mesa's anti-lag layer, which
offered it before, is gone.

From the return of the wait to the last GPU work of the frame (median), and the mean frame time.
Mirror-0 viewer on the RX 7900 XT, RADV 26.3.3, mailbox presents on headless Weston:

| Window | Input read before the wait | With the wait | And `VK_AMD_anti_lag` |
| :--- | :--- | :--- | :--- |
| 1280×720 | 10.2 ms, frame 3.70 ms | 7.4 ms, frame 3.71 ms | 7.2 ms, frame 3.80 ms |
| 3200×1800 | 26.7 ms, frame 9.28 ms | 18.6 ms, frame 9.28 ms | 12.4 ms, frame 9.37 ms |

There is no setting for it. The driver's part cost 1 % to 3 % of the frame rate there, but 6 % in the Bistro at
native 4K (65.5 → 61.7 fps), where the CPU needs 3 ms per frame that no longer overlap the GPU's work. So
`kagami_player` drains the GPU only while its work and the CPU's fit one after the other into the frame rate that
the player asks for (`chooseWait`). The time to the
display is not in these numbers, and vertical sync can add a wait in the acquire of the image.
Captures and performance runs do not call it.

`VK_NV_low_latency2` is not implemented. It works on a swapchain, and the NVIDIA GPU at hand, a cloud
L4, cannot present. It waits for one with a display ([roadmap.md](./roadmap.md#nvidia-low-latency--frame-generation-deferred)).

### 7.10 FSR frame generation (`rhi/src/fsr_frame_generation.cpp`)

AMD's frame generation puts one generated frame before each rendered one. It works with every upscaler
and is off by default. `SwapchainDesc::frameGeneration` asks for it, `SwapchainInfo::frameGeneration`
tells the outcome, and without it the swapchain is an ordinary one. Players find it in the settings of
the diorama, where `Device::frameGenerationAvailable()` holds; the Mirror-0 viewer takes
`--frame-generation`.

**Build.** As in §7.7, with the same option and SDK. The library is
`amd_fidelityfx_framegeneration_vk.dll`. The device needs the features of §7.7 and two queues that the
engine leaves free (`detail::selectPresentQueues()`): one presents, the other signals acquired images.

**Frame.**
1. `generation_inputs` gives the library depth, motion and camera. They are the depth and motion of
   §7.5, which are written for this even if the upscaler does not need them.
2. `encodeMain` writes the image without the UI. The UI goes to `present_ui`, native, Rgba16F, which
   lives as long as the renderer because `present()` reads it.
3. `present()` runs the library: it generates the frame in between from two images without UI. For both
   frames it calls back into the engine, and `composeMain` decodes the image, puts the UI over it in
   linear light, and encodes the result. The UI is therefore never warped, and it is as old in the
   generated frame as in the rendered one.
4. A thread of the library presents the two frames half a frame time apart.

Menu-only frames, and those after a cut or a reset of the history, have no generated frame. SDR and
HDR10 are tested; scRGB is implemented, not tested.

**Pace.** `waitForInput()` holds rendered frames to half the refresh rate of the monitor, as more could
not be shown. It does not use `VK_AMD_anti_lag` meanwhile, since a frame of the engine is then not a
frame of the driver. Generation shows a rendered frame later than it could be shown without, by about
half a frame time; this delay is not measured.

**Cost.** Viewer of Mirror-0 on the RX 7900 XT under Proton, mean time per rendered frame:

| Output | Without | With | Memory (library's figure) |
| :--- | :--- | :--- | :--- |
| 2560×1440 | 8.8 ms | 9.7 ms | 273 MiB |
| 3840×2160 | 9.1 ms | 11.2 ms | 586 MiB |

The work in `present()` is not part of the render graph, so neither its timings nor the controller
of §7.3 see it. A frame rate target that leaves no room for it is missed by that much.

**Tests.** "a generated frame moves the scene halfway and keeps the UI" captures both frames: a moving
box is halfway, and the FLIP error of the UI regions stays under its bound, in SDR and HDR10. It runs
with `KAGAMI_REQUIRE_FRAME_GENERATION=1`, by hand, under Proton in a headless gamescope. HDR10 needs `--hdr-enabled --hdr-debug-force-support
--hdr-debug-force-output` for gamescope, and `DXVK_HDR=1 ENABLE_HDR_WSI=1`. The only configuration tested
is version 3.1.6 of the provider on the RX 7900 XT with RADV 26.3.3.

**Image review** (roadmap VLM gate, 2026-12-25). A multimodal model compared generated frames with the
rendered frames around them and with the true frame in between, which a second run at twice the frame
rate rendered. SDR, 1920×1080, TAAU, 60 and 30 rendered frames per second. RMSE in 8-bit steps; two
runs of the same frame differ by the last column, because their noise differs:

| Capture | Generated to true | Previous frame to true | Same frame, two runs |
| :--- | :--- | :--- | :--- |
| Diorama with HUD, 60 per second, 7 frames | 1.1–1.5 | 1.4–7.5 | 1.1–1.5 |
| Diorama with HUD, 30 per second, 7 frames | 1.2–2.0 | 2.2–10.6 | 1.2–1.6 |
| Mirror-0, pan 1 rad/s, 60 per second | 1.8 | 10.1 | 1.2 |
| Mirror-0, 2 m/s sideways, 30 per second | 1.7 | 10.3 | 1.2 |
| `gallery_glass`, `gallery_metals`, `gallery_foliage`, moving sideways, 60 per second | 4.1–5.7 | 6.7–23.5 | 4.0–4.5 |
| `gallery_animation`, 30 per second | 5.1–5.2 | 9.1–10.8 | 3.9 |
| `gallery_particles`, 60 per second | 4.4 | 7.2 | 4.6 |

- **UI**: no warping. HUD text over a moving scene is the same in the generated and the rendered frame.
- **Cut**: the generated frame is a copy of the new one, not a blend of both.
- **Defects** of the generated frame, most visible at 30 rendered frames per second:
  - moving images in mirrors, and particles, show twice and fainter: the motion vectors are those of the
    surface behind them;
  - small parts that move fast or come into view, such as feet and hands, are partly transparent;
  - thin dotted lines run along the edges of moving objects. The sign of `jitter` does not change them.
- Not reviewed: HDR10, and generation from the output of other upscalers than TAAU.

**Validation.** No hazard, and nothing from the shaders of the engine. These remain, all outside it:
- `OpImageWrite-08795`, as in §7.7.
- `vkDestroyDevice-05137`: the library leaks one semaphore per image of each swapchain. A minimal
  program without the engine shows the same.
- `presentMode-02839` and messages about extensions, from Wine and gamescope.
- GPU-assisted validation cannot instrument the shaders of the library: RADV crashes on the result.
  The run therefore selected the modules of the engine (`gpuav_select_instrumented_shaders`, with
  `VkValidationFeaturesEXT` in a local change of `pipelines.cpp`).

## 8. Geometry Features

### 8.1 Double-sided materials

Double-sided instances use a pipeline variant with `VK_DYNAMIC_STATE_CULL_MODE` set to none. `meshlet_cull`
skips backface-cone culling for them. Shading flips the normal toward the viewer, and
ray hits do the same, using the raw front-face flag (§8.3).

### 8.2 Alpha cutout

**VisBuffer**: masked instances use a second mesh pipeline whose fragment shader samples base-color
alpha and discards below the cutoff. Two pipelines, not one per material (Charter §10.3).

**Ray tracing**:
- Masked instances get the TLAS flag `kInstanceForceNoOpaque`; all other instances keep
  `kInstanceForceOpaque`.
- `RAY_FLAG_FORCE_OPAQUE` is removed from the shared ray helpers.
- Every `RayQuery` loop handles `CANDIDATE_NON_OPAQUE_TRIANGLE`: it fetches UVs, samples alpha at
  ray-cone LOD, and commits when `alpha ≥ cutoff`.
- Shadow rays share the loop. Opaque instances keep the fast path (Charter §9.4).

**Gate**: a foliage card and a chain-link fence, in raster and in their shadows. FLIP against the
reference ≤ 0.05.

**As built (M6, part 1)**:
- The VisBuffer draws up to four buckets of the task list, opaque or masked pipeline times back-face
  or no culling. `VisBufferParams::taskBase` selects the bucket; `instance_cull` fills the buckets
  and their indirect group counts (docs/geometry.md §4.1).
- `shaders/common/trace.slang` holds the shared loops: `traceClosest` for path vertices, BSDF
  candidates and the pick, and `segmentClear` for shadow and reuse visibility. The reference path
  tracer keeps `RAY_FLAG_FORCE_OPAQUE` and its own pass-through loop.
- The alpha test samples at the caller's shading LOD (0 for shadow, visibility and pick rays), not
  yet at ray-cone LOD.
- Alpha-blended and transmissive instances get their §8.3 mask bits now, but stay in the opaque
  VisBuffer pipeline until the translucent pass (§9) draws them.
- `geometry.slang` still flips every hit normal toward the ray and keeps the raw front-face flag.
  Restricting the flip to double-sided surfaces waits for refraction (§9).

### 8.3 TLAS instance masks and RHI prerequisites

**8-bit instance masks**:

| Bit | Name | Covers |
| :--- | :--- | :--- |
| 0 | `Opaque` | Opaque and masked instances |
| 1 | `Transmissive` | Transmissive instances |
| 2 | `AlphaBlend` | Alpha-blended instances |
| 3 | `Subsurface` | Subsurface instances (also `Opaque`); only SSS probes use it alone |
| 6 | `Camera` | Every instance but those with `InstanceDesc::cameraHidden` |

Which bits each ray uses:
- **Shadow rays**: `Opaque | Transmissive`. Transmissive occluders attenuate (§9.5). Alpha-blended
  surfaces and particles cast no shadows in 7a, which is documented, and the reference does the
  same.
- **Transmissive TLAS**: `build_tlas` also builds `tlasTransmissive` from the transmissive
  instances alone. The TLAS instance array puts them last, so it builds from that tail of the same
  buffer; instance IDs stay the scene's. A query that hits nothing still visits every instance node
  along the ray, and the mask is tested only at those nodes; the W22 pilot has 3474 instances, 84
  of them transmissive (§9.5).
- **Camera rays** (`reference_pt`, `pick`): `Camera`. A hidden instance (`Model` with `camera = Hidden`) is not
  in the VisBuffer or the translucent pass either; it blocks light and shows in reflections and indirect light.
- **Other primary-equivalent rays and reflection rays**: all bits.

Ray hits return the raw front-face flag. `geometry.slang` flips the normal only for double-sided
opaque surfaces; refraction uses the flag to tell entering from exiting.

**RHI work**:
- Instance flags (`kInstanceForceNoOpaque`) and instance masks.
- Dynamic cull mode.
- `MeshPipelineDesc` blend states. Enable `independentBlend`, which `translucent` needs for
  premultiplied color plus MAX on `reactive`.
- Enable `fragmentStoresAndAtomics`: particles read the G-buffer position, a bindless storage
  image, in their fragment shader to fade softly.
- 3D textures (sampled and storage) with bindless 3D slots, for aerial perspective, froxels and
  `E_t`.
- Async pipeline creation on the job system: the RFC 0001 debt, issue #4. Pipeline count rises
  from 9 to about 40.
- Startup readiness (#96 A11): `Renderer::pipelineProgress()` polls the builds without
  waiting and reports a failed build. A `renderFrame()` issued before it is done joins every
  outstanding build, except a menu-only one, whose pipeline `create()` builds itself. This is the one startup exception to Charter §7.5, because any frame may
  turn on any pass.
  - On the RX 7900 XT (64 pipelines, 4 job workers), `create()` returns in about 24 ms. The
    builds finish in 0.53–0.65 s with a cold or a warm Mesa shader cache. The first frame after
    them takes 15–19 ms, or 112–119 ms with a cold shader cache. for scRGB, and 8 B/px FP16 display readback.

## 9. Translucency, Refraction and Particles (Charter §13 Invariant 6)

Everything here is drawn only by `translucent`:
- at internal resolution, after `remodulate`;
- depth-tested against the opaque Reverse-Z depth, with no depth writes;
- composited premultiplied into the opaque radiance before TAAU.

It writes `reactive` and never writes `history_reset`, so the opaque denoiser history is untouched.

### 9.1 Alpha-blended surfaces

**Lighting**:
- direct light from §4.3 RIS;
- indirect diffuse from a cache lookup;
- specular from one cache-terminated reflection ray at High, or a cache lookup at Medium.

**Order**: the CPU sorts instances back to front by their bounds' center. Order within an instance
is undefined; order-independent transparency is out of scope. `reactive = max(α)`.

### 9.2 Refractive media

The nearest refracting surface of each pixel traces a bounded inline `RayQuery` path:
- **Interfaces**: up to 8 at High, then one terminal ray past transmissive instances; 2 at Medium.
- **Alpha-blended surfaces** along the refraction and mirror chains pass with probability `1 − α`,
  as in the reference, up to 4 per chain on top of the interface count. Either way the surface
  becomes the refraction anchor, so the history follows one image instead of a per-frame choice.
  Shaded as opaque, the alpha vase behind the glass sphere of `gallery_glass` rendered dark
  (#168).
- **First interface**: traces both reflection and refraction. Deeper interfaces pick one
  stochastically by Fresnel.
- **TIR**: when `sin θ_t > 1`, the path reflects with weight 1.
- **Beer–Lambert**: inside a volume, apply
  `σ_a = −ln(attenuationColor) / attenuationDistance` over the traveled distance.
- **Thin-walled** (`thickness = 0`): the ray refracts without bending or absorption.
- **Rough transmission**: a VNDF-sampled refraction lobe with §3.1 compensation; 1 path at High,
  4 at Ultra (`FrameDesc::ultraTransmission`), each weighted ¼.
- **Dispersion** (Ultra only): 3 refracted paths per frame, one per Rec.2020 channel at 630, 532
  and 467 nm. Each channel's IOR comes from a Cauchy fit `n = A + B / λ²` through `n_d` at 587.56
  nm with Abbe number `V_d = 20 / dispersion` (F and C lines at 486.13 and 656.27 nm). A path
  keeps its channel through deeper dispersive interfaces. Without the Ultra flag, dispersive glass
  refracts with `n_d`. The reference path tracer picks one channel uniformly at the first
  dispersive hit (throughput × 3 in that channel) and keeps it for the path; its shadow rays still
  use `n_d` for Fresnel.
- **Path ends**:
  - a terminal opaque hit gets full `bsdf.slang` shading, one-sample RIS NEE, the cache lookup and
    emission;
  - a miss gets the sky, with aerial perspective.

The refracting layer is filtered temporally and spatially before TAAU (as built, part 3). `reactive`
on refractive pixels falls with roughness, from 0.25 on smooth glass to 0 on rough glass.

- **Still glass** (surface motion below 0.1 px, no moving instance on the path: `kMovingAlpha`) reads its history where it
  was and keeps up to 48 frames, whatever the anchors say. A wine glass shows another instance with every jitter, so that
  anchors gave it no history. Lamps that switch cut it to 2 frames.
- **On a lighting grid** (§6.4) `translucent_resolve` runs on async compute beside the lighting passes. The history takes
  the reflection in, and tracked smooth glass keeps 16 frames.
  - *Steady path*: the refracted path goes through every smooth interface at its share, instead of a random branch, up
    to 16 interfaces (`kMaxRefractionInterfaces`). Fewer left dark dots in stacked glasses. Where it ends on a surface that the
    opaque image of the frame shows, the layer stores what the glass lets through and the pixel's place, and the
    upsampling reads the finished image there: at full resolution, and filtered over what one pixel shows.
  - *Glint*: one of the interfaces on that path, picked by the light it sends on, reflects a ray. The mirror chain
    of the first surface likewise goes on through other glass. Both go through every further smooth interface and
    take what it reflects to be as bright as what lies behind; roulette measures a glint against the light it starts
    with. With random branches and roulette on its small throughput, few glints survived, each as a bright dot.
  - *Highlights*: a pixel of curved glass holds many normals (`Surface.normalTurn`), and an exact reflection
    finds a lamp in one frame of hundreds. From a GGX alpha of 0.02 on, the lamps' reflection is that of the rough
    surface which these normals make up (Tokuyoshi and Kaplanyan 2019), lit by light sampling with 16 candidates.
    The mirror and glint rays then leave lamps out.
  - *Turns*: mirror chain and glint alternate by thread groups and frames, each at twice its light, since a group
    waits for its longest path.

### 9.3 Particles

A minimal `ParticleEmitter` component feeds `translucent`. Its parameters are rate, lifetime,
velocity cone, size, color and opacity curves, and texture.
- **Simulation**: CPU, as billboards.
- **Rendering**: soft particles, fading over 0.2 m of depth. Lit as §9.1, without a reflection
  ray.
- **Determinism**: particle instances are cosmetic transient state. They reset on rollback and are
  excluded from the deterministic state hash, as Tier 2 is (roadmap planning rule 6).
- **Reference**: particles have none. The gates check their mask behavior; the VLM gallery checks
  how they look.

### 9.4 Translucency gates

All run in Converge mode against analytic expectations or the reference.

- **Furnace**: smooth and rough glass spheres in a uniform environment conserve energy within 2 %.
- **TIR**: a prism beyond the critical angle transmits < 10⁻³ of the energy.
- **Beer–Lambert**: 1, 2 and 4 cm slabs match `exp(−σ_a d)` within 1 %.
- **Glass view**: sunlit smooth, rough and stacked glass at 480×270 against the reference, per
  object, static and under a moving camera, with a reference firefly-rate check.
- **Composite**: glass, an alpha-blended panel and particles over a detailed opaque floor, under a
  moving camera.
  - The opaque denoiser history length behind the translucents equals the history length with
    them removed.
  - FLIP against the particle-free reference is within the D-c bound.

### 9.5 Caustics rule

Caustics are out of scope in 7a. Since 2026-12-26 directional light over flat mirrors is the exception
(§4.7).

In **both** the real-time path and the reference:
- shadow rays treat transmissive occluders as straight-line attenuators, using transmission,
  `(1 − F)` and Beer–Lambert. The real-time path reads only the factors and textures that this takes
  (`interfaceTransmittance`, 2026-12-30), not normal maps, waves or decals: evaluating the whole material at
  every pane took a quarter of `di_reuse` in the Bistro;
- after an opaque scatter, a BSDF-sampled path vertex reached through refraction, or through the
  exact reflection of a delta (mirror-smooth) dielectric interface (`L S D E`), adds no emitter
  radiance.

After opaque scatter, GI and cache training sample one BSDF branch per dielectric interface
(Fresnel, TIR, tint and Beer–Lambert; thin sheets continue straight). Before a refraction or
delta reflection, interface NEE sees reflection but stops at further glass. After either event
it stops altogether until an opaque surface restarts NEE and diffuse caching. NEE has weight 1:
the continuation never adds a sampled emitter or importance-sampled sky, but a miss still sees
an unsampled uniform environment. As in §9.2, roulette starts at interface three, with one
terminal ray past transmissive instances after eight interfaces.

Real-time and reference therefore stay comparable. The reference glass gates check that the rule
holds: fireflies through rough glass, with the sun behind it or across a sunlit glass view, do not
grow with the sample count.

**As built (M6, part 3: translucency and refraction)**:
- **Routing**: in Temporal and Mean frames, `alphaMode = Blend` and transmissive instances skip the
  VisBuffer buckets. Each becomes one indirect mesh draw over its own task range and draw slot
  (docs/geometry.md §4.1), sorted back to front
  by the camera distance of its bounds center. Converge frames keep them in the VisBuffer, which
  keeps readbacks the same for every material; the reference traces them itself.
- **Passes**: a Rgba16Float transient target holds premultiplied exposed radiance.
  - `translucent_prepass` draws the refracting (transmissive, not blended) instances front to back
    with the VisBuffer task and mesh stages. It writes their visibility into `translucent_visibility`
    and their depth into `depth`, so it keeps only the nearest refracting surface of each pixel.
  - `translucent_resolve` (compute, `translucentResolveMain`) shades that surface once per pixel
    and writes the target (cleared where there is none) with its refraction,
    `translucent_reflection` with the surface's reflection, and `translucent_guide` (normal and
    path roughness). A glass object behind another costs nothing beyond the front one's refracted path,
    and no helper lanes trace rays.
  - `translucent_energy_clear`, `translucent_temporal`, `translucent_gain` and three
    `translucent_spatial` passes filter the refracting layer in place, add the reflection back
    (see Denoise below) and raise `reactive`.
  - `translucent` draws blended instances and particles back to front over it with its own
    fragment stage (`ColorBlend::PremultipliedOver`, `reactive` by `ColorBlend::Max`), testing
    the opaque and refracting depth read-only.
  - `translucent_composite` is a compute pass, since blending into Rgba32Float is not mandatory. It
    lays the target over `radiance` after the denoiser or accumulation and before TAAU.
  - Single-sided transmissive instances cull back faces, so a closed mesh shows its front interface
    and the path traces the back ones. Real-time `depth` therefore includes refracting surfaces, as
    in Converge, where they are in the VisBuffer.
  - Measured in the glass view of the path-length note below: 9.5 ms for the forward pass,
    6.1 ms for prepass and resolve together, 5.5 ms with half-rate rough glass and the denoise
    passes, 5.8 ms with the denoiser of the next notes.
- **Shading**: emission; RIS direct light over 4 candidates with one shadow ray (also at the path's
  terminal hits); the cache plus `vertexIndirect` for the glossy lobes. A mirror base lobe traces
  its exact reflection, which collects emitters by hitting them. Mirror and glossy lobes split at
  the DI routing threshold (0.035).
- **Refraction**: `sampleRefraction` takes the first interface, weighted by `1 − F`, since the
  reflection is shaded separately. Deeper interfaces use `sampleBsdf` (Fresnel pick, TIR reflects
  with weight 1). Each interface with roughness ≥ `kMirrorRoughness` takes one emitter sample
  (`interfaceDirect`): through the rough refraction lobe where the path leaves a volume, through
  reflection where it meets one from outside. Its shadow ray stops at transmissive surfaces, so
  light through further glass stays the BSDF path's. Each segment adds `mirrorEmission` (emitters
  and environment), power-heuristic weighted against that sample, as in the reference; mirror-smooth
  interfaces, emissive triangles and the thin-walled direction keep weight 1. Thin-walled surfaces
  continue along `−v`. A non-transmissive hit ends the path.
- **Path length**: up to 8 interfaces, with Russian roulette on the throughput from the third on
  (absorbing media end early). A path still going after the eighth takes one terminal ray that
  skips transmissive instances and shades its hit like any terminal hit. It keeps the light rough
  interfaces trap by internal reflection, at the cost of the remaining bends, Fresnel terms and
  absorption. There is no Medium setting yet.
  - Measured in a 1080p view of three glass spheres (roughness 0, 0.25, 0.5) before a rough glass
    box, TAAU at scale 1, RX 7900 XT: `translucent` 7.39 ms at 4 interfaces (no terminal ray),
    9.25 ms as built. Rejected: 4 interfaces plus the terminal ray (7.73 ms) leaks through total
    internal reflection (1.5·10⁻³ in the TIR gate); a refraction about the macro normal before
    that ray (8.07 ms) total-internally reflects inside rough spheres (furnace 0.951 at roughness
    0.5); roulette with a fixed 0.5 survival from the fourth interface to 16 (8.38 ms) has
    heavy-tailed weights that 32 frames under-average (0.965).
- **Shadows (§9.5)**: `shadowTransmittance` replaces `unoccluded`. It tests opaque occluders with
  one any-hit ray. When the frame has transmissive instances (`kFrameTransmissive`), it then walks
  up to 4 transmissive hits, applying `baseColor · transmission · (1 − metallic) · (1 − F)` and
  Beer–Lambert on exit, tracing `tlasTransmissive` (§8.3). DI candidates, DI reuse
  (`visibleTargetPdf`) and shading use it. In the W22 pilot at 1280×720 the transmissive TLAS took
  the frame from 78.5 to 72.3 ms. The opaque ray and the walk then share one `TraceRayInline` in
  a single loop (step 0 opaque any-hit on the full TLAS, later steps on `tlasTransmissive`): RADV
  inlines a whole traversal loop at every call site, so two per inlined use cost occupancy. That
  gave 67.9 ms; compiling the walk out entirely gives 60.9 ms. A lighter material evaluation in
  the walk, or a forced-opaque walk query, each saved only about 1 ms. Rejected: an opaque-only `visibleTargetPdf` (69.8 ms) counts samples
  as visible where a straight shadow ray leaving glass meets total internal reflection, which
  darkened the floor in the glass view's shadows to 0.84 of the reference (gate 0.93). The DI
  BSDF candidate ray now intersects only opaque geometry, like a shadow ray, so its pdf in the
  light candidates' mixture also holds for lights behind glass and blended surfaces.
- **Denoise** (`translucent_denoise.slang`): TAAU alone gave refracting pixels about 5 effective
  samples, and its `1 / (1 + Y)` weight darkened their noisy input: in the glass view at 480×270,
  128 frames against Converge, the sphere means came out at 0.81 (smooth), 0.76 (roughness 0.25)
  and 0.74 (0.5) of the reference, with a per-pixel temporal deviation of 9–16 % of the mean.
  - **Half rate**: glass at roughness ≥ 0.2 traces a checkerboard that alternates each frame; the
    other pixels write alpha 0.
  - **Reflection apart**: the resolve writes the reflection off the refracting surface (its surface
    and mirror chains) to its own target, and the layer holds the refraction only. The last
    spatial step adds the reflection back unfiltered; half-rate pixels take the mean of their four
    edge neighbors, all traced. Filtered with the refraction, the sun's highlight on 0.25-rough
    glass spread into a soft disc and smooth glass showed a filtered blob where none belongs.
    Rough glass that anchors on itself (anchor w < 0) is the exception since 2026-12-16: its
    reflection is as noisy as its refraction, and unfiltered it left a band of grain along the
    frosted sphere's silhouette, where the Fresnel term makes it dominant. The temporal pass adds
    it to the refraction after the firefly clamp (whose per-instance gain would otherwise spread
    the clipped highlight over the sphere: bias +1.84 SDR levels). Gallery glass view: frosted
    sphere MAE 2.62 → 2.10, bias −0.47 → +0.78 (its highlight comes out slightly wider).
  - **Path roughness**: the guide holds the roughest non-delta interface the refracted path
    crossed, the surface's included, and the filters use it in place of the surface's roughness.
    Smooth glass in front of rough glass is as noisy as the rough glass: filtered by its own
    roughness, it kept 1 spp sparkle.
  - **Refraction anchors**: the image smooth glass shows moves with the scene behind it, not with
    the glass (a ball lens even inverts it). The resolve writes each pixel's anchor to
    `translucent_anchors` (Rgba32Float ping-pong): the first vertex of the refracted path past a
    delta interface that is not one (a rough interface or an opaque surface), in that instance's
    object space, or the path's direction when it leaves the scene; rough glass anchors on itself.
    The anchor follows the more probable branch of each delta interface and no roulette runs
    before it, so a stray internal reflection leaves a pixel without one instead of a wrong one;
    such pixels borrow a neighbor's. `translucent_temporal` searches the previous anchors for the
    pixel's (Gauss-Newton on their finite differences, up to 4 steps from the surface motion) and
    writes the motion found to `motion`, which its own reprojection and TAAU use. In the glass
    view at 960×540, 89 % of the smooth sphere's pixels track.
  - **Temporal**: reproject with the anchor motion, falling back to the surface motion. Keep
    bilinear taps on the same foreground instance (`translucent_instances`). Behind a delta
    surface also reject taps with a different nonzero anchor ID: otherwise sky, floor and box
    bleed across their refracted boundaries even with correct motion. Keep unanchored taps so
    rare internal reflections still contribute. Renormalize above 0.1 surviving weight, else
    restart. Blend at `1 / historyLength`; a tracked path keeps 8 frames at smooth, rising to 32
    at roughness 0.3. An untracked positive anchor keeps 4 at any roughness if over 99 % of the
    footprint survives, otherwise 2. Half-rate pixels without a sample keep the history.
    - For surface anchors, interpolate sample sums (RGB times history length) and lengths
      separately, then divide by the interpolated length. A checkerboard hole after a reset or
      disocclusion has zero samples, not one black sample. Interpolating means instead darkened
      the 960×540 rough objects by about two percentage points even at frame 48. Behind delta
      interfaces keep bilinear color weights so mature taps do not pull refracted edges.
    - Glass view, 960×540, frame 48, static / moving: replacing foreground-only Catmull-Rom
      with this filter narrowed the smooth sphere's refracted horizon (10–90 %) from 2.38 / 2.62
      to 1.70 / 1.75 px (Converge 1.57). The upper box edge went from 1.81 / 4.53 to 1.75 / 2.02 px
      (Converge 1.72); moving offset +0.42 to −0.06 px. Seed-pair noise (0 and 7919, interior,
      top 0.1 % of absolute differences excluded) fell from 3.60 / 2.94 % to 2.93 / 2.72 %.
      The ID test cannot separate features on one instance. Without any translucent history the
      edges measured 1.6–1.8 px but the smooth sphere's noise doubled (3.4 → 7.0 %). At 1080p the temporal pass measured
      0.137 ms vs 0.157 ms (RX 7900 XT, median of 36 frames after 12 warm-up frames).
    - The history is Rgba32Float:
    in Rgba16Float, `1 / 32` steps fall below the half-float spacing near 1 and the stores lost
    about 1 % of the mean on rough glass (real-time furnace 0.989 over 128 frames).
  - **Spatial**: three 3×3 passes (strides 1, 2 and 6 px) over the same instance, weighted by normal
    similarity (`dot^32`), by alpha and by path roughness (`1 − |Δ| / 0.1`, so smooth refractions
    stay sharp beside rough ones), the first on glass whose path is rough at least 0.1, the others
    at 0.2. They read the temporal result and also fill half-rate pixels that have no history yet.
    At path roughness ≥ 0.2 use uniform rather than binomial kernel weights. The first two passes
    cover ±3 px, so the last can reach ±9 px in total without gaps or extra taps. On that pass
    divide the weight by `1 + 8 d²`, where `d = (Ycenter − Ytap) / max(Ycenter + Ytap, 10⁻⁵)`
    uses prefiltered refraction only. Skip the contrast test when filling an empty center.
  - **Smooth refractions** (path roughness below 0.1 with a refraction anchor) take all three
    passes too, since 2026-12-16: an 8-frame history alone left them grainy wherever they show
    indirect light (the shadowed floor and vase through the smooth sphere). A tap counts only on
    the same anchored object, weighted by `exp(−(d / e)²)` where `d` is its anchor's distance from
    the center's and `e` twice the center's adjacent-anchor distance times the offset in pixels,
    and not at all when its luminance is over 4× brighter or darker (`|Δ| > 0.6`, ramped over
    0.2): a softer contrast term spread the refracted sun over 5 pixels again. Gallery glass
    view: smooth sphere MAE 4.75 → 4.23, bias −1.72 → −1.24; whole view with the reflection
    change above SDR RMSE 3.89 → 3.61. Glass view test: smooth sphere error static
    0.0586 → 0.0573, moving 0.0659 → 0.0617; temporal noise 0.0102 → 0.0091.
    Refractions of the sky (`kSkyAnchor`) are excluded: the sky lookup carries no noise, and the
    filter over their Fresnel falloff and total-internal-reflection edges failed the glass
    furnace (smooth 0.9975, thin-walled 0.9965 against ±0.002) and the TIR gate (light leaked
    past the critical angle). Without them the furnace reads 0.9986 for both, as before the
    filter, and the gallery glass view is unchanged (RMSE 3.61).
    - Glass view, 960×540, TAAU, frame 48, static / moving, seeds 0 and 7919 as above. Interior
      seed-pair noise (standard deviation of the difference divided by √2 and the first image's
      mean) and whole-object mean relative to 2048 spp Converge, before → after:

      | Object | Noise (%) | Mean / Converge |
      | --- | --- | --- |
      | Frosted sphere | 2.45 / 2.83 → 2.08 / 2.50 | 0.922 / 0.916 → 0.942 / 0.935 |
      | Rough sphere | 2.37 / 2.31 → 1.84 / 1.85 | 0.947 / 0.966 → 0.965 / 0.985 |
      | Rough box | 1.49 / 1.95 → 1.27 / 1.68 | 0.940 / 0.927 → 0.958 / 0.955 |

    - For low-frequency noise take the same difference over sliding 16×16 means entirely on
      the object, without trimming, normalized by the reference mean. The rough sphere went
      from 1.27 / 1.07 % to 1.13 / 0.95 %. The moving box went from 0.87 to 0.89 % despite
      lower pixel noise. The frosted sphere's interior peak stayed at 5.39 / 4.77 → 5.41 / 4.78.
      Total translucent GPU time at 1080p: 5.786 → 5.789 ms (RX 7900 XT, median of 36 frames
      after 12 warm-up frames).
  - **Fireflies**: sunlight reaching the camera through rough glass mostly takes paths with an
    internal reflection, which the Fresnel pick chooses with probability F of a few percent: per
    frame the rough spheres measured a deviation of 1.2–2.4× their mean with the sun (0.2–0.58×
    without), and samples above 10× the reference carried about 12 % of their energy. The history
    kept each for many frames, and the filter spread it into blots. On glass the spatial pass
    filters, `translucent_temporal` now clamps a sample to 4× the brightest traced neighbor on its
    instance and adds the luminance kept and clamped off to per-instance sums (`translucent_energy`,
    1/256 fixed point); `translucent_gain` turns them into a gain `(kept + clamped) / kept`,
    averaged over frames at 1/16, which step 1 applies where the clamp applies. A neighbor clamp
    without the gain lost 6–17 % of a rough sphere's energy. The missing sub-pixel sun glint on
    the smooth sphere is not a refraction clamp loss. At the final pose (960×540, 2048 spp),
    684.74 of the peak luminance 685.51 at (163, 285) came from a first-bounce mirror hit on the
    light. That reflection bypasses the clamp but still goes through TAAU.
  - **Rejected**: path regularization (NEE behind rough interfaces through a lobe widened by the
    α² crossed) raised the rough spheres from 0.93 to 0.99 of Converge in the glass view, but by
    blurring the sun it read −11 % at roughness 0.5 in the sun-through-glass gate (−6 % at half
    the widening, −3 % at a quarter); unbiased NEE stays. Fresnel splitting (NEE along a sampled
    internal reflection at the first rough interface met from inside each volume) lowered the
    0.5 sphere's temporal deviation from 0.76 % to 0.56 % (with regularization), at +4 ms in the
    1080p view
    with its own NEE call site (the driver inlines each) and +1.4 ms as a detour segment sharing
    the path's sites. A third à-trous step without the clamp spread the blots into a haze.
  - **Reactive**: refracting pixels whose motion is not tracked write
    `0.25 · (1 − min(roughness / 0.3, 1))` when indirect lighting is on; blended pixels write α. Without upscaling (`NoUpscale`) only refracting
    surfaces accumulate (in their own history); Mean frames do not average translucents either.
  - Measured in the same view: sphere means 0.87, 0.94 and 0.95, the box 0.96, with temporal
    deviations of 0.7–5 % before the firefly clamp, path-roughness guide and separate reflection;
    see the glass-view gates below for the current figures. Half rate measured no loss against
    tracing every pixel.
- **Ultra gates** (`renderer_dispersion_test`, a glass ball in front of neutral emissive stripes,
  128×96):
  - Dispersion (flint, `n_d` 1.62, `V_d` 20): chroma `(R − B) / (R + G + B)` over 4×4 blocks
    differs from the Converge reference by 0.0025 at Ultra after 64 frames, against 0.0050 at
    High (which shows no fringes); the reference's mean chroma is 0.0050 and the Ultra FLIP 0.025.
    Per pixel, the one-channel-per-path noise doubles the chroma error, so the gate compares blocks.
  - Rough glass (roughness 0.3, ior 1.5): after 4 frames the ball's mean radiance is within 0.3 %
    of the reference at both tiers, and its absolute error drops only from 9.9 % to 9.6 %. The
    temporal/spatial denoiser already removes most of the noise the extra paths avoid; after 64
    frames the two tiers match. The cost of the Ultra paths is not measured yet.
- **Not built yet**: the Medium setting.
  Disocclusion of a refracting surface restarts its history at one frame, with no spatial
  fallback beyond the three à-trous steps. In the glass view, the spheres' 16-pixel block means
  deviate from Converge by 2–3.5 % (standard deviation, shading differences included); rough
  silhouettes over rough glass show low-frequency blotches, with more grain while the camera
  moves.
- **Gates** (`tests/renderer/renderer_translucency_test.cpp`, RX 7900 XT):
  - Reference furnace: within 0.002 for smooth, rough (0.25 and 0.5) and thin-walled glass.
  - Real-time furnace (means of 32 frames): 0.9986 for smooth and thin-walled glass (delta
    interfaces, gated within 0.002; a GGX lobe at the roughness floor measured 0.9964); 0.9943 at
    roughness 0.25 and 1.0006 at 0.5, gated within
    0.008 (4 interfaces without the terminal ray measured 0.986 and 0.927). The denoiser filters
    the refraction alone, which falls towards the silhouette, and carries dimmer pixels into the
    measured disk: 0.994–0.997 at roughness 0.25 over four seeds, 0.3–0.4 % under filtering
    reflection and refraction together, whose sum is flat in a furnace; equal without the spatial
    filter.
  - Sun through rough glass (sun right behind a sphere, 32-frame mean against Converge): within
    5 %, measured −3.6 % at roughness 0.25 and +0.4 % at 0.5 (−20 % and −25 % without interface
    NEE).
  - TIR: leak exactly 0 in both modes (the reference leaked 3·10⁻⁶ through the GGX tail before
    smooth interfaces became deltas).
  - Beer–Lambert, 1, 2 and 4 cm at IOR 1: within 0.1 % in both modes.
  - Glass view (`tests/renderer/renderer_glass_test.cpp`): smooth, 0.25 and 0.5 spheres, the
    0.25 one before a 0.3 rough box, over a grey floor with the sun behind them, 480×270, TAAU at
    scale 1, against Converge at 1024 spp. Per object (Converge visibility mask), mean luminance is
    capped at 4× the object's reference median, so the sun that smooth glass images sub-pixel,
    which TAAU's weight suppresses by design, does not decide the mean (uncapped, the smooth
    sphere reads 0.86).
    - Static (mean of the last 16 of 64 frames): every object within [0.90, 1.05] and temporal
      deviation ≤ 2 % of the mean. Measured 0.93–0.96 (floor 0.928, smooth 0.953, 0.25 0.947,
      0.5 0.954, box 0.961) and 0.2–1.1 %. Before the firefly clamp: 0.93–0.95 at 0.2–3.8 %;
      without the denoiser the rough spheres read 0.80 at 5–6 %.
    - Moving camera (0.8 m sideways over 48 frames, last frame): each object within 6 % of a
      static run at the final pose, measured within 3.0 %. Ignoring motion in the translucent
      reprojection measures −14 % and +7.5 %. On the smooth sphere's interior (4 px inside its
      silhouette), the mean absolute error against Converge, both blurred by a 5×5 binomial and
      capped as above, may exceed the static run's by at most 0.02 of the reference mean:
      measured 0.0039 with anchor tap rejection, 0.0140 with anchor motion alone, 0.0277 with
      surface motion.
    - Reference fireflies (§9.5): 65 at 256 spp, 3 at 1024 spp; gated to not grow and to stay
      ≤ 0.01 % of pixels at 1024 spp.
    - Glass shadows (#58): floor pixels with opaque-control direct-only Converge luminance
      below 0.01 (2085 pixels). Against glass Converge, the NoUpscale capped mean (last 16 of
      64 frames, 1024 spp references) rose from 0.627 to 0.949 with GI continuation; gate
      [0.93, 1.05]. Under TAAU (scale 1) the same gate holds since `dn_temporal` reprojects on
      the unjittered grid (§7.1); before, the blurred histories bled lit edges into the mask (1.33).
  - Composite (glass sphere, rough glass block, blended panel on a checkered floor; TAAU at scale
    1, static camera): mean FLIP 0.058, gated at 0.065 within the D-c bound. The same view with an
    opaque sphere measures 0.062: the floor's denoised sun-shadow penumbrae set the level, not the
    translucents.

**As built (M6, part 4: particles)**:
- **Runtime**: `ParticleEmitter` (scene schema v6) holds rate, lifetime, speed, a cone around local
  +Y, a world acceleration, start/end size, color and opacity (linear over life), emission and a
  texture GUID. At most 4096 live particles per emitter (`rate · lifetime`). `FrameBuilder`
  simulates them on the CPU against simulation time (`tickIndex + interpolationAlpha`), so they
  freeze while ticks pause; a step is capped at 0.25 s. They are not in `Snapshot` or the state
  hash. Every world revision change (edit, commit, rollback) restarts them, as it resets renderer
  history. Input and commands that only reach scripts or the music (`SendMessage`, `CallUiScript`,
  `SetUiValue` of a script, `SetMusic`) change no revision.
- **Renderer**: `FrameDesc::particles` is a flat list of `ParticleDesc` billboards. Temporal and
  Mean frames sort them back to front and draw them in one mesh-shader draw (`particles.slang`,
  32 particles per group, no task stage) inside `translucent`. The draw sits among the translucent
  instances at the particles' centroid distance; within it, primitive order is blend order.
  Converge frames drop them.
- **Lighting**: per particle, at its center, as a two-sided diffuse card (`f = albedo / 2π` per
  face, so a uniform environment returns the albedo): 4 RIS direct estimates (4 candidates and 1
  shadow ray each) and 4 cosine rays from a random face that end in the radiance cache, as
  uncached path vertices do. No reflection ray. One estimate covers the whole billboard, so its
  noise shows as flicker that the reactive mask lets through.
- **Fragments**: texture (sRGB Rec.709, multiplying color and emission) or a soft disk
  `(1 − r²)²`; soft fade over 0.2 m of the distance to the G-buffer position behind; premultiplied
  exposed radiance and `reactive = α`. Reading the G-buffer storage image in a fragment shader
  requires `fragmentStoresAndAtomics`.
- **Gates** (`tests/renderer/renderer_translucency_test.cpp`):
  - Opaque history: a 24-frame run whose last frame drops a cloud of bright emissive particles
    matches a run that never had them, at mean |difference| 0, while the cloud doubles the
    view's mean radiance when present.
  - Composite: 48 particles added to the composite view measure FLIP 0.060 against the
    particle-free reference (0.057 without them), within the D-c bound (0.10).
  - Runtime: the cooked-scene test checks the texture dependency, the spawn count against
    simulation time and the restart on a revision change.

### 9.6 Petals, leaves and snow

What the wind carries and is large enough to have a shape is geometry, not a billboard: a `Flurry`
component shows up to 1024 copies of a small model in the box of its entity (2026-12-26, #236).
- **Rendering**: each copy is an instance of the model. The copies share its BLAS, so a frame only writes
  their TLAS instances. They cast shadows, appear in mirrors and in Converge frames, and have exact motion
  vectors, so they need no reactive mask. Alpha-tested and diffuse-transmitting materials work as on any
  model.
- **Motion**: a drift with the wind and the fall at a constant velocity, a sway, and tumbling about an axis
  of its own for each copy. A copy that leaves the box comes in on the other side; near the sides it
  crosses it shrinks to nothing, so nothing appears at once.
- **Determinism**: places follow from the simulation time, the seed and the number of a copy alone
  (`placeFlurry`). There is no state to save, roll back or warm up, and a film shows the same petals at the
  same frame each time. Physics does not see them.
- **Cost**: in `gallery_petals` at 1080p on High, 200 petals add 0.76 ms and 1000 add 1.97 ms to a frame of
  7.04 ms (RX 7900 XT, RADV).
- Authoring: the alternatives were a mesh mode of `ParticleEmitter` and flipbook billboards. An emitter
  has state that restarts with every edit and must run for a lifetime before it is in balance; billboards
  have no shadows or reflections.

### 9.7 Waves

Water that moves is a property of the material (`waveSlope`, `waveLength`), not of the mesh: waves turn the
shading normal of level surfaces, up and down, and leave the surface flat (`common/waves.slang`, 2026-12-26,
#236).
- **Shape**: ten plane waves in directions a golden angle apart, each 0.75 of the length of the one before it
  and with the same share of the slope. They run at the speed of deep water, `ω = √(g·k)`,
  so the material sets no speed.
- **Everywhere the same**: `evaluateMaterial` adds them, so camera rays, reflections, GI and Converge frames
  see the same water. They need no texture, and their cost falls on waved surfaces alone.
- **Far away**: a wave shorter than a pixel fades from the normal into the roughness, which takes over the
  variance of its slope. The glitter of a far lake keeps its width and does not sparkle.
- **Motion**: they follow `FrameDesc::time`, the simulation time, so a film shows the same water each time.
  Position and time wrap after 1024 m and 1024 s, which hold whole numbers of waves and swings.
- **History**: a turn of the normal by a small angle moves what the water reflects by twice that angle, many
  pixels per frame and by another amount in each pixel, so no motion vector leads back to it. With the
  history of still water, the reflections of moving water were a blur (`gallery_petals`). `resolve` therefore writes the RMS way
  in pixels that the waves have moved a reflection since the previous frame (`FrameDesc::timeStep`), up to 1,
  into `reactive`. `dn_temporal` keeps at most `0.5 / reactive` frames of the specular signal, and the
  upscaler favors the new frame as for any reactive pixel. This fades out up to roughness 0.3, whose wide
  lobe averages the waves and whose noise needs the history. Still water keeps its full history.
- **Cost**: 0.96 ms in `gallery_petals` without petals, whose water fills about 40 % of the image: 6.08 ms
  with still water, 7.04 ms with waves (1080p, High, RX 7900 XT, RADV).
- **Limits**: the outline of the water is still, and nothing makes rings in it. The caustics that waves throw
  on the bottom of a pond are not sampled (§9.5), and a `Mirror` throws light as if it were flat.

## 10. HDR Completion (Charter §11)

### 10.1 Outputs

**scRGB**: `DisplayEncoding` gains `Scrgb`, which is `R16G16B16A16_SFLOAT` with
`VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT`. `encode` converts linear Rec.2020 to linear Rec.709,
allowing negative values, and scales by `1/80` per nit. Selection order: HDR10, then scRGB, then
SDR, starting from `SwapchainDesc::preferredEncoding`; `forceEncoding` takes only that encoding
or fails with `Unsupported`. Offscreen scRGB targets read back as RGBA16F (two words per pixel).

**DRT output space**: `hudless` is always in the encoding's space:
- Rec.2020 linear for HDR10 and scRGB;
- Rec.709 for SDR.

**Dither** (2026-12-27): `encode` adds at most half a step of interleaved gradient noise to 8-bit sRGB and to
10-bit PQ, fixed on the screen and shifted per channel. Without it, dark gradients had tinted contours, as
each channel steps elsewhere. Values that are exact in the encoding, like those of the UI, do not change, and
scRGB has no dither.

The ACES 2.0 output transform clamps in its limiting primaries. A new
`AcesParams.limitToEncoding` matrix (for example P3-D65 → Rec.2020) then converts into the
encoding primaries.

### 10.2 Peak luminance

`platform` adds `DisplayColorInfo { peakNits, minNits, referenceNits, primaries, source }` and a
`DisplayColorChanged` event.

**Wayland** (`wp_color_manager_v1`, bound at `min(advertised, 2)`):
1. Call `get_surface_feedback(surface)`.
2. Call `get_preferred_parametric` when `feature.parametric` is advertised, else `get_preferred`.
   An ICC-only description yields no luminance; keep the default.
3. Wait for `ready2` (v2) or `ready` (v1). Handle `failed`.
4. Only then call `get_information`. Calling it earlier is the fatal `not_ready` error.
5. Collect `target_max_cll`, `target_luminance`, `target_primaries` and `luminances` until `done`.

The peak is `target_max_cll` if it is > 0, else `target_luminance.max_lum`.
`luminances.max_lum` is used only for non-PQ transfer functions; for PQ it is the 10000-nit
container swing. `min_lum` values are ×10000.

`preferred_changed2` (v2) or `preferred_changed` (v1) triggers a re-query.

The platform never calls `get_surface` or `set_image_description`. Once the swapchain uses an HDR
color space, Mesa's Vulkan WSI owns the surface's description, and a second `get_surface` is the
`surface_exists` protocol error.

**Windows**: `IDXGIOutput6::GetDesc1` for the output that contains the window. `MaxLuminance` is
used only when `ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`; otherwise the defaults
stay. The window asks again when it moves to another monitor and on `WM_DISPLAYCHANGE`. Checked
under Proton with DXVK in gamescope: a peak of 1499 nits and the primaries with HDR on, the
defaults with HDR off. Not checked on Windows.

The renderer feeds `peakNits` into the DRT parameters. The applications pass the active transform's
peak and limiting primaries on to `VK_EXT_hdr_metadata`, which is outbound only
(`renderer::hdrMetadata`, `Device::setHdrMetadata`). The swapchain keeps them across rebuilds.

### 10.3 DRT presets and looks

The ACES 2.0 output transforms come from `aces-core` (Apache-2.0, Charter §11.2). The DRT preset
(peak, limiting primaries) is separate from the encoding (sRGB, PQ, scRGB).

| Preset | Peak | Limiting primaries | Encodings |
| :--- | ---: | :--- | :--- |
| SDR | 100 nits | Rec.709 | sRGB |
| HDR 500 / 1000 / 2000 / 4000 | as named | P3-D65 | PQ, scRGB |
| HDR 1000 Rec.2020 | 1000 nits | Rec.2020 | PQ, scRGB. The default when `FrameTarget::displayTransform` is unset |
| Matched | the queried peak, clamped to [400, 4000] nits | the display's `target_primaries` if reported, else P3-D65 | PQ, scRGB |

`renderer::drtPreset(preset, look, displayPeakNits, displayPrimaries)` builds a
`DisplayTransform { peakNits, limiting, look }` for `FrameTarget::displayTransform`. An SDR target
accepts only the SDR transform; HDR peaks must lie in [203, 10000] nits. The renderer creates one
host-visible `AcesParams` buffer per (peak, limiting primaries, SDR/HDR) on first use
(`display.cpp`). `kagami_mirror0` takes `--drt` (HDR windows, with Matched fed from
`Window::displayColorInfo()`) and `--look aces|agx`.

Each P3-D65 preset is checked against PyOpenColorIO 2.6.0 at 5 test colors within one 10-bit PQ
code (`renderer_color_test.cpp`).

**AgX and AgX-HDR** (§17 Q2) are selectable looks, implemented in-house from the published
construction:
- inset/outset 3×3 matrices derived in `core/color`;
- a log2 shaper;
- a sigmoid;
- for AgX-HDR, a parametric shoulder that converges asymptotically to `peakNits`.
  The CPU foundation preserves the SDR toe and its slope at mid-grey; +6.5 stops is
  the SDR white point, not an HDR peak anchor. M8 must calibrate exposure and the shoulder
  against images at 400/1000/4000 nits before selecting a shipping look.

No third-party AgX code or configuration is copied. Of the candidate references, `sobotka/AgX` and
`EaryChow/AgX` carry no license, and Blender's is GPL. A CPU test checks monotonicity, neutral-axis
neutrality and convergence to the peak without exceeding it. The initial independent
primary inset/outset parameters adopted in PR #35 remain subject to M8 image calibration.

The `drt` pass ports both looks to `shaders/common/agx.slang`, taking the matrices and the
mid-grey tangent from `AcesParams`. SDR AgX scales its [0, 1] output to 100 nits and clips to
Rec.709; AgX-HDR outputs Rec.2020 nits with 203-nit paper white. A GPU test matches the CPU
functions within one code in 8-bit sRGB and 10-bit PQ. AgX ignores the limiting primaries.

`PaperWhiteNits` stays at 203 for Phase 8.

### 10.4 HDR gates

- **Wayland protocol test**: an in-process mock compositor built on `libwayland-server` (a system
  library). It runs the §10.2 sequence for v1 and v2, `failed`, an ICC-only description, and
  `preferred_changed2`, and checks that the client never sends `get_surface`. CPU-only. Hosted CI gets
  the protocol per §17 Q6.
- **scRGB encode** (always runs, offscreen, no surface needed): the 100/203/400/1000-nit pattern,
  plus a wide-gamut Rec.2020 color that must produce negative Rec.709 values, read back from an
  FP16 target within 0.5 %.
- **scRGB swapchain**: created where the surface exposes the color space; otherwise skipped with
  the reason.
- **Unverified in 7a**: physical HDR display output (deferred to Phase 11 sign-off, per the
  roadmap), KDE and GNOME Wayland HDR, and Windows `IDXGIOutput6` (added in Phase 10a, §10.2).

## 11. Linear Post-Processing (Stage 6, Charter §10.1)

Every effect runs at native resolution, in linear Rec.2020, before the DRT. Every effect is off by
default except exposure, and every effect is quality-gated.

| Effect | Design |
| :--- | :--- |
| Auto-exposure | `CameraDesc::exposure = ExposureMode::Auto` (`Manual`, the default, keeps `ev100` and adds no pass). `exposure_histogram` (`exposure.slang`, after post-processing, before `drt`) meters a sparse sample of the native radiance: each 4×4 block contributes one pixel, at an offset that cycles through all 16 over 16 frames (reading every RGBA32F pixel made the pass bandwidth-bound on integrated GPUs, #79). It bins that pixel's Rec.2020 luminance as EV100 = log2(L · 100 / K), with the reflected-light meter constant K = 12.5 (ISO 2720), into 128 bins over [−8, +20] EV. Pixels are weighted `lerp(1, 0.25, r²/2)` by their NDC distance r from the center (corners count a quarter). The counts are 1/16 fixed point, accumulated in groupshared memory per 16×16 thread group (a 64×64 pixel area), then copied to the frame slot's host-readable buffer. When the slot comes around (`kFramesInFlight` frames later), the CPU (`exposure.cpp`) takes the mean EV of the bin centers between 50 % and 98 % of the cumulative weight, and adapts toward it over `FrameDesc::deltaSeconds` with time constants 0.3 s (brightening, EV falling) and 1.0 s (darkening). After `resetHistory` it ignores in-flight histograms and snaps to the first new one; until then the frame keeps the previous EV, or `ev100` before the first histogram. `GpuStats::ev100` reports the frame's EV. About 0.018 ms at 1080p, against 0.040 ms when every pixel was read (RX 7900 XT, uniform view: worst-case bin contention) |
| Bloom | `FrameDesc::bloom` (0 off; about 0.04 typical). Six levels in the format of the radiance (f32, or f16 with a lighting grid, §6.4) from half resolution down, each the previous halved and rounded up with a 4×4 `[1 3 3 1]` tent; averaged back up on the exact 2× grid, `up_i` being the mean of `down_i` and the smaller levels in `up_{i+1}`, which stays within the range of the format; composited as `lerp(scene, bilinear(up_0), intensity)` into the native radiance. `drt` does that itself where no other pass reads the result (manual exposure, no radiance readback; 2026-12-28): `bloom_composite` took 0.37 ms at 4K, `drt` none more. Each filter keeps the mean, so the composite conserves energy except what the coarsest levels smear past the border (measurable only on images far below 480×270). Storage loads, no sampler: 6 down, 5 up and at most 1 composite pass (`post.cpp`), about 0.16 ms at 1440p (RX 7900 XT, `kagami_mirror0 --perf`) |
| Glare | `FrameDesc::glare` (0 off; 0.02–0.1 reads as a lens starburst). Each blade edge diffracts perpendicular to itself, so `bladeCount` N gives N spike lines when N is odd and N / 2 when even; a round iris (0 blades) has none. Each line is a Kawase-style chain of three `glare_streak` passes over bloom level 1 (quarter resolution): 7 taps along the line, spacing 1, 4 and 16 texels, weights `0.86^distance`, normalized per pass, so the chain reaches 252 native pixels either side and tapers out before it ends. The last pass adds the line, divided by the line count, into a starburst target, and `glare_composite` sets `lerp(scene, starburst, intensity)`, which conserves energy like bloom (spikes running off screen lose theirs). Runs before `bloom_up`; about 0.2 ms at 1440p for 3 lines (RX 7900 XT) |
| Flare | `FrameDesc::flare` (0 off; callers enable it on High and Ultra only). Four ghosts through the native center at scales −2, −1, −0.5 and 0.6: ghost k at p shows bloom level 1 at `c + (p − c) / s_k`, divided by `s_k²` so each keeps its energy, and `lerp(scene, mean(ghosts), intensity)` takes that energy from the image. Light whose ghost lands off screen is lost, and so is light from the outer 10 % of each axis, which fades out smoothly: otherwise the shrinking ghosts (|s| < 1) show the frame as a hard-edged rectangle. One `flare` pass before `bloom_up`; flare alone builds only bloom levels 0 and 1, about 0.15 ms at 1440p (RX 7900 XT, `kagami_mirror0 --perf`) |
| Vignette | `FrameDesc::vignette` (0 off): the scene radiance times `cos^(4·vignette)` of the angle between the pixel's ray and the view axis, so 1 is the natural `cos⁴` falloff of the field of view; applied in `drt` before the tone scale |
| DoF / tilt-shift | `Camera` `fNumber` > 0 (0, the default, is a pinhole). Thin-lens CoC radius `cocScale · (1 − z_f / z) / (z_f − f)` in native pixels from focal length, f-number, focus distance and `verticalFov` (sensor height), with `z_f` where the pixel's ray meets the focus plane, tilted by `tiltShift`; sky at infinity. Four passes (`dof.slang`, `post.cpp`) before flare and bloom: `dof_prepare` (half resolution; CoC from the internal position, the far field eroded by one pixel against edge halos, radiance of the chosen layer only), `dof_tiles` (8×8 max \|CoC\|), `dof_gather` (48-sample golden spiral over the 3×3-tile radius, at most 16 half pixels; far samples weighted by their CoC capped at the center's, near samples scattered by area into a premultiplied coverage layer) and `dof_composite` (native; bilateral far upsample, sharp below 1 px CoC, near over by coverage). About 0.6 ms at 1440p, f/1.4 (RX 7900 XT, `kagami_mirror0 --perf`) |
| Motion blur | `Camera` `shutterAngle` > 0 (radians of the frame period; 0, the default, disables it). Four passes (`motion_blur.slang`, `post.cpp`) after DoF: `motion_prepare` (native blur vector = internal motion × `shutterAngle / 2π`, at most 40 px, the sky reprojecting its view direction; Rgba16Float with the inverse distance), `motion_tiles` (longest vector per 20 px tile, one workgroup each), `motion_blur` (mean of 8 dithered samples along the longest vector of the 3×3 tiles: a sample in front whose motion sweeps over the pixel, or behind and uncovered by the pixel's motion, shows its color, otherwise the pixel's own, which is an energy-preserving box filter for moving objects over a still background) and `motion_resolve` (copies the result back). Both skip pixels whose neighborhood moves under half a pixel, so a static scene is bit-identical. About 0.15 ms at 1440p on a static frame and 0.5 ms when everything moves (RX 7900 XT, `kagami_mirror0 --perf`) |

`Camera` (schema v8) and `CameraDesc` carry `focalLength` (meters; with `verticalFov` it sets the
sensor height), `fNumber` (0 is a pinhole), `focusDistance` (meters; with an `fNumber` at least
1.01 `focalLength`, where camera blends and `lens` keys stop), `shutterAngle` (radians of the
frame period, 0..2π), `bladeCount` (0 round, or 3..16) and `tiltShift` (focus-plane pitch and yaw,
radians). Their defaults disable DoF and motion blur. The Mirror-0 fly camera moves the view
and takes the lens and shutter from the scene.

**Gates**:
- bloom and flare energy conserved within 1 % (`renderer_post_test.cpp`, 480×270);
- glare energy conserved within 1 % (960×540, 6 blades), a pixel on a spike line is more than 4× one between lines, and 0 blades leaves the image bit-identical (`renderer_post_test.cpp`);
- an in-focus plane under DoF has FLIP ≤ 0.01 against the no-DoF image, and an in-focus emitter keeps its neighborhood within 1 % while far and near emitters blur (`renderer_post_test.cpp`);
- a static scene under motion blur is unchanged (bit-identical), and a moving emitter smears along its motion only, keeping its energy within 1 % (`renderer_post_test.cpp`);
- a vignetted corner pixel matches the same scene with its emission scaled by `cos⁴` within one PQ code (`renderer_color_test.cpp`);
- auto-exposure converges to within 0.25 EV of the histogram target in 3 time constants (plus the readback latency) for a brightening and a darkening step, and `resetHistory` snaps to the target after the readback latency (`renderer_exposure_test.cpp`, `gpu-smoke`); the trimmed mean and the adaptation are unit-tested on synthetic bins (`renderer.unit`);
- everything else is covered by the gallery (§15).

**Schema**: each new field, component or resource bumps `kSchemaVersion` by one with a no-op
migration and a round-trip test (docs/data_model.md): `ParticleEmitter` v6, `Fog` v7, the `Camera`
lens and shutter v8, `Decal` v9 (§14), Light `camera` v10.

## 12. Budgets (High, RX 7900 XT, A4 scene, 1080p internal → 1440p)

| Stage | Budget *(calibrate)* |
| :--- | ---: |
| ReSTIR DI (4 passes) | 1.5 ms |
| GI trace and shade | 2.0 ms |
| Specular trace | 1.0 ms |
| Radiance cache update + resolve | 0.6 ms |
| Denoiser, both signals (3×3 À-Trous) | 2.0 ms |
| Sky LUTs (amortized) + translucent | 0.4 ms |
| **7a lighting total** | **≤ 7.5 ms**, against the RFC 0001 line of ≤ 8.0 ms |
| TAAU + exposure + bloom + DRT + encode, at 1440p | ≤ 1.3 ms. RFC 0001 allows ≤ 1.5 ms including Phase 8 UI |
| Froxel fog, when enabled | +1.0 ms, outside the reference budget |

The per-stage budgets are reported from GPU timestamps (`kagami_mirror0 --perf`), not asserted
one by one: the planned `renderer.gpu.budget` test was replaced by the frame-level gates
`apps.mirror0.perf` (A4 frame and memory budget) and `runtime.gpu.perf` (the §7.3 controller).
Both gate every GPU: dynamic resolution holds the frame time, and a GPU that was measured also has a
floor for the A4 render scale (geometry.md §9).

If M2 or M3 measures over budget, these knobs apply in order:
1. the §5.3 roughness cutoff;
2. cache training density;
3. dropping `M_bsdf` in `restir_di_initial` for rough pixels;
4. dynamic resolution.

**M3 measurement (2026-12-10)**: knob 1 (roughness cutoff 0.6 → 0.3) and GI spatial reuse with
K = 2 neighbours brought the A4 frame span to 9.83 ms (GI trace 2.4, GI reuse 1.95, cache 0.74,
specular 0.2). Knob 2 (8×8 training tiles) fails the A4 R-GI gate. Until knob 4 lands in M5 the
A4 frame gate is relaxed to 10.5 ms (`apps/mirror0/perf.cpp`); M5 restores 8.0 ms, including the
M4 denoiser.

**M4 measurement (2026-12-10)**: the denoiser costs 2.15 ms for both signals (dn_temporal 0.78 with
the prepass fused in, dn_atrous 4 × 0.25, dn_stabilize 0.37 with remodulation fused in), and the
A4 frame span is 10.88 ms. The interim gate moves to 11.5 ms until M5.

**M4b measurement (2026-12-10)**: an external audit (agy Gemini 4 Neon) proposed 12 findings for
the M2–M4 lighting passes. Each was measured on A4 before adoption (400-frame medians, ms):

| Stage | M4 | M4b |
| :--- | ---: | ---: |
| di_candidates + di_reuse | 1.23 + 1.25 | 1.24 + 1.25 |
| gi_trace + gi_reuse | 2.42 + 1.97 | 2.34 + 1.24 |
| cache_update + cache_resolve | 0.64 + 0.10 | 0.65 + 0.10 |
| spec_trace | 0.22 | 0.22 |
| dn_temporal + dn_atrous + dn_stabilize | 0.78 + 4 × 0.25 + 0.37 | unchanged |
| **A4 frame span** | **10.86** | **10.08** (p95 10.25) |

- Adopted: GI spatial reuse at 1 neighbor (−0.73 ms; R-GI unchanged within noise), and
  `cacheLookup` storing `lastUsed` only when it differs from the frame index (−0.07 ms).
- Rejected on measurement:
  - Wave32 compute (`RADV_PERFTEST=cswave32`): 0.
  - Slang `-O3`, a uniform TLAS index, `[loop]` on DI candidates, one-decode neighbor reuse,
    a prepass LDS tile: 0 each.
  - Virtual-motion cutoff (−0.01) and À-Trous geometry bandwidth (≤ 0.01 per iteration).
  - DI light candidates 8 → 4 (−0.32), not worth the variance.
- Rejected on quality:
  - Dropping the secondary specular bounce in GI paths (−0.66): Cornell R-GI error 1.2 % → 2.3 %
    and D-c trails 30 and 50 px, because metal-reflected room light is lost.
  - Cache training at 2 or 3 bounces instead of 4 (−0.27): 3 bounces fails A4 R-GI FLIP
    (0.070 > 0.06).
  - DI spatial reuse at 1 neighbor (−0.39): unbiased, but the M1 emissive-triangle real-time
    block check reached 6–8 % against its 5 % bound.
  - Dropping the GI canonical visibility rays (−0.91): a bias, outside §17 Q1.
- Deferred: spot IES and gobo evaluation through a hardware sampler (≤ 0.16 in di_candidates;
  needs an ABI or IES layout change), a compact previous-surface history for reprojection taps
  (0.18; about +58 MiB at 1080p as built), and ray sorting.

The interim gate returns to 10.5 ms until M5.

**Follow-up measurement (2026-12-10)**: two changes from a separate optimization branch, each
re-measured here against an M4b build in the same session (A4 span 10.06–10.11 → 9.57–9.61 ms):
- Radiance cache: 8×8 training tiles with the two-level fallback (§5.1). `cache_update` 0.65 →
  0.31; `gi_trace` +0.1 for the fallback lookups. R-GI A4: mean 0.50 % → 0.84 %, p95 0.179 →
  0.186, FLIP 0.045 → 0.048 (gates 0.20 and 0.06).
- À-Trous: three iterations, the last two on a 5-tap cross (§6.2). `dn_atrous` 4 × 0.25 →
  3 × 0.22. D-a 0.053, D-b 0.003 / 0.031 / 0.067, D-c trails 13 and 27 px: unchanged within noise.
- Not taken: tile-correlated GI ray directions (−0.1 in `gi_trace`, but neighbouring pixels
  share noise across 4×4 blocks) and rewrites of the reuse similarity test (no measurable gain).

**M5 measurement (2026-12-10)**: A4 now renders at its §12 definition, 2560×1440 output through
TAAU from at most 1920×1080 internal. At the fixed 0.75 scale the span is 9.88 ms (lighting
passes ≈ 8.5, `taau` 0.27, `drt` 0.22 at 1440p). With dynamic resolution and a 6.5 ms lighting
budget (§7.3) it is 7.30 ms median, 7.42 ms p95, and the 8.0 ms A4 gate is restored
(`apps/mirror0/perf.cpp`). Internal target memory stays at the nominal 1080p allocation.

**M6 indirect transport (#58)**: a separate diffuse miss ray measured 8.179 ms on A4
(gi_trace 3.430). Sharing the glossy ray instead measured 7.169 ms (gi_trace 2.449), with
R-GI p95 0.185 and FLIP 0.047. A4 has no glass; it selects the opaque GI entry point and
never needs the interface loop. These are 400-frame runs with dynamic resolution (§7.3).

**Glass-heavy line (M6, 2026-12-11)**: A4 has no glass, so translucency has its own line. In
the §9.2 glass view at 1080p internal (TAAU at scale 1), the translucent passes, composite
excluded, are budgeted at ≤ 6.0 ms *(calibrate)*. Measured: 9.5 ms with one forward pass (8
interfaces), 6.1 ms with the prepass and compute resolve, 5.5 ms with half-rate rough glass and
the denoise passes, 5.8 ms with the firefly clamp and separate reflection (§9.2). Not gated in `ctest`, whose GPU suites share the GPU across two lanes; a
glass-heavy scene beside A4 would carry it.

### 12.1 Quality tiers

Output resolution is native in every tier (RFC 0002 §5.1); the tiers trade per-signal sampling
rates, ray budgets and features. `FrameDesc` keeps each setting as its own field, so tests and
tools can set one alone; `renderer::QualityTier` names the tiers, and an application applies a
tier's choices (`qualityGiRate`, `kagami_mirror0 --quality`). The §12 budgets and the A4 gate are
defined at High. Every tier passes the same quality gates with the same bounds; a setting whose
gate fails is not offered.

| Setting | Low | Medium | High | Ultra | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| GI rate (§5.2.1) | Quarter | Checkerboard | Full | Full | Built (`qualityGiRate`) |
| Lighting grid (§6.4), only games that set `lighting_rows` | As High | As High | That many rows, GI `Quarter` | Twice as many, GI `Checkerboard` | Built (`FrameDesc::lightingDivisor`) |
| Froxel fog grid (§4.5) | 80×45×64 | 80×45×64 | 160×90×64 | 320×180×64 | Built (`qualityFogGrid`); Low uses the Medium grid until fog switch-off is implemented |
| Alpha-blended specular (§9.1) | Cache lookup | Cache lookup | One reflection ray | One reflection ray | High path built; no tier switch |
| Refraction interfaces (§9.2) | 2 | 2 | 8, then a terminal ray | 8, then a terminal ray | High path built; no tier switch |
| Rough transmission paths (§9.2) | 1 | 1 | 1 | 4 | Built (`FrameDesc::ultraTransmission`) |
| Dispersion (§9.2) | — | — | — | 3 paths | Built (`FrameDesc::ultraTransmission`) |
| Subsurface scattering (§14) | Lambert | Lambert | On | On | Built (`FrameDesc::subsurface`) |
| Lens flare (§10) | — | — | Up to 4 ghosts | Up to 4 ghosts | High path built (#89); no tier switch |

The GI rate, the fog grid, rough transmission, dispersion and subsurface scattering follow the tier (`kagami_mirror0 --quality`). The other rows record the targets their sections set
and become switches when their Medium or Ultra paths are built; where a section names only
Medium, Low takes the Medium value. Measured GI-rate costs are in
§5.2.1.

## 13. Milestones

Each milestone ends green on:
- the full CPU matrix;
- the GPU suites, dev and asan, run serially with `DISABLE_LSFGVK=1` and only when no other GPU
  compute is running;
- both validation passes.

| M | Content | Gates closed |
| :--- | :--- | :--- |
| M0 | Deferred Phase 6 GPU re-run. FLIP harness: PR #7's in-house LDR-FLIP (`tests/support/ldr_flip.cpp`) replaced the fetched NVlabs header (merged 3f0c19d). RHI prerequisites (§8.3) and async pipelines (#4). Material ABI v2, cooker, `bsdf.slang` with all compensation LUTs. `reference_pt` | Furnace: dielectric, conductor and rough glass at every roughness, within 2 %. Analytic sphere, rect and directional lights within 2 % |
| M1 | Emissive triangles, sphere radius, IES, gobos, light selection, physical sky and sun, aerial perspective | IES candela within 2 % at 16 angles. IES and gobo FLIP views ≤ 0.04. Sky radiance within 3 % of a ray-marched integration. Aerial perspective on distant geometry within 3 % |
| M2 | ReSTIR DI | R-DI |
| M3 | Radiance cache, ReSTIR GI, specular trace | R-GI |
| M4 | Denoiser | D-a, D-b, D-c |
| M4b | Performance audit of the M2–M4 lighting passes (external review), then the fixes it finds, before dynamic resolution. Also the M4 quality follow-ups: moving-occluder lag (D-b moved, D-c ghost trails, §6.3) | §12 per-stage budgets re-measured; R-DI, R-GI, D-a, D-b, D-c still pass, D-b and D-c bounds tightened toward the LLD targets |
| M5 | Jitter, TAAU, dynamic resolution, pick by ray | T; D-b re-run with TAAU |
| M6 | Extended BRDFs, double-sided, alpha cutout, translucency, refraction, particles, SSS, decals | Extended-BRDF furnace. FLIP ≤ 0.05 against the reference for each extended-BRDF view (clearcoat, sheen, anisotropy, iridescence, backlit foliage). §8.2, §9.4, §14 gates |
| M7 | Froxel fog | Fog FLIP ≤ 0.03 against the reference (0.06 until 2026-12-22) |
| M8 | scRGB, peak-luminance query, DRT presets, AgX, post-processing | §10.4, §10.3 AgX test, §11 gates |
| M9 | Optical gallery, VLM gate, external audit, docs | VLM gate. §12 budgets via `apps.mirror0.perf` and `runtime.gpu.perf` |

**Running renderer tests** (the labels include the renderer and runtime groups):
`ctest --preset dev -L '^gpu-smoke$' --output-on-failure` selects depth/visibility readback and a cooked-room frame smoke test;
`ctest --preset dev -L '^gpu-quality$' --output-on-failure` selects the remaining cases, including
reference lighting, IES/gobo and ReSTIR. Smoke runs under Sync and GPU-AV, quality under Sync only
(the coverage smoke case dispatches every renderer pass); the runtime tests retain their
cooked-asset fixture. Set `KAGAMI_REQUIRE_GPU=1` when a real GPU pass is required.
`ctest --preset dev -L '^gpu$'` and the unchanged default presets still run both groups,
along with their other GPU tests.

**Gate resolution**: Converge references render at 480×270 (4096 frames takes about 10–20 s per
view) and are cached in `build/<preset>/reference-cache/`, keyed by the engine libraries, compiled
shaders, calling test source, frame parameters and driver (`tests/support/reference_cache.hpp`). Committed goldens under `tests/data/goldens/` stay ≤ 960×540 and are used only
for regression.

## 14. Quality-Gated SSS and Decals

### SSS (High and Ultra)

Ray-traced disk-projection sampling of a Burley normalized-diffusion profile
(`shaders/common/subsurface.slang`, shared by the reference and the real-time pass).
- **Material**: `MaterialDesc::subsurfaceRadius`, the mean free path per channel in meters
  (`MaterialExtension::subsurfaceRadius`). Nonzero on an opaque, non-blended material sets
  `kMaterialSubsurface`, and the instance gets TLAS mask bit 3 (`kTlasMaskSubsurface`) on top of
  `Opaque`. Burley's `d` per channel is the mean free path over the searchlight fit
  `s = 1.85 − A + 7|A − 0.8|³`, with A the base color. Cooked models set it through the meta's
  `"subsurface"` override (docs/data_model.md), which defaults to
  `attenuationDistance · attenuationColor`; procmesh recipes set the material's
  `"subsurfaceRadius"` directly.
- **Sampling**:
  - Pick an axis: the shading normal with probability 1/2, each tangent with 1/4.
  - Pick a channel uniformly, then sample the radius exactly from the profile: a quarter of it
    decays over `d`, the rest over `3d`.
  - The probe is a segment through the disk around x_o along the axis, out to 20 `d` of the widest
    channel. That radius keeps all but 0.1 % of the profile.
  - The probe is traced with mask `kTlasMaskSubsurface` and `RAY_FLAG_FORCE_NON_OPAQUE`, and never
    commits, so every candidate enters the loop. Candidates on other instances are skipped, and
    one of the N remaining hits is kept uniformly.
  - The exit point's weight is `N · R(|x_i − x_o|) / pdf`. The pdf sums the area pdf of every
    axis and channel that could have produced x_i, each times `|n_g · axis|`.
- **Exit**: light leaves x_i through a unit-albedo Lambert lobe. The diffuse albedo of x_o, the
  lobe SSS replaces, scales the result.
- **Reference**: at an SSS vertex the diffuse lobe is chosen with its share of the lobe mixture
  (`probDiffuse`). The surface BSDF keeps the other lobes (`MaterialSample::diffuseLobeOff`), and
  their pdfs and weights scale by the remaining share. The SSS branch takes NEE at x_i with MIS
  against cosine sampling, then continues the path from x_i. Its exit NEE counts as direct light,
  so it runs even when the path ends at x_o.
- **Real time**: the `subsurface` pass runs after `spec_trace` on pixels whose material has
  `kMaterialSubsurface`.
  - It reads x_o from the G-buffer and the untextured mean free path from the extension, so it
    needs no material evaluation.
  - It takes 1 probe per pixel. Each exit gets one §4.1 NEE sample with its interpolated normal,
    plus the radiance cache divided by x_o's diffuse albedo.
  - The result replaces the diffuse signal of the pixel, so whatever DI and GI added through the
    Lambert lobe is discarded. The specular signal stays.
  - Cost: about two rays per pixel. With 2 probes it was 0.87 ms at 1080p with every pixel
    subsurface (RX 7900 XT; `gi_trace` 1.22 ms on the same frame). On the A4 scene (`kagami_mirror0
    --perf`, 720p internal) the pass takes 0.075 ms with 1 probe against 0.115 ms with 2.
  - Two probes used to be needed because the denoiser darkened the noisy one-probe signal by 20 %
    (#58). Since the heavy-tail fix in `dn_temporal` (#147), the gate below reads the denoised
    Temporal result within 0.7 % (backlit) and 2.7 % (front) of the reference with 1 probe.
- **Limits**: cache training, GI secondary hits and the translucent pass still shade subsurface
  materials as Lambert. Diffuse transmission on a subsurface material is dropped in real time.
- **Lower tiers**: `FrameDesc::subsurface` off (Medium and Low) keeps the Lambert lobe.

**Gate** ("M6 subsurface gate"): a 1 cm slab with a red-heavy mean free path (3 / 1.5 / 0.8 cm),
lit by the sun from behind and then from the front. The real-time mean luminance must be within
5 % of the reference's. On the RX 7900 XT with 1 probe, lit from behind: 1.250 against 1.258
(−0.7 %), and 0.015 without SSS. Lit from the front: 1.851 against 1.903 (−2.7 %).

### Ray-visible decals

A `Decal` component (schema v9): an oriented-box projector, a material and an angle fade.
- **Box**: the entity's Transform scales the unit cube [−0.5, 0.5]³ (`renderer::DecalDesc`
  takes the same `Placement`). The decal projects along local −Z onto the surfaces inside the
  box, with u along local +X and v along local −Y. `DecalRecord` stores three rows mapping a
  camera-relative point into [−1, 1]³.
- **Material**: an ordinary `MaterialRecord`. The frame builder creates one per decal entity and
  updates it in place, from the component's color, opacity, roughness, metallic, texture and
  normal texture. Base color, metallic, roughness, the normal map and emission blend over the
  surface by the decal's base-color alpha times the angle fade. The extended lobes are ignored.
- **Angle fade**: full opacity up to `angleFade` radians between the surface normal and the
  projection axis, then linear in cosine down to 0 at 90°. Surfaces facing away are untouched.
- **Where**: `applyDecals` at the end of `evaluateMaterial` (`common/material.slang`), so the
  VisBuffer resolve, every ray hit (GI, specular, translucent, fog) and the reference all see
  decals. Ray hits sample at their `lod`. A VisBuffer pixel takes its decal gradients from its
  footprint: distance × pixel angle / slant.
- **List**: flat, at most 64 per frame (`gpu::kMaxDecals`; the runtime rejects a 65th), tested in
  order against every shaded point. Spatial binning is a Phase 7b item.

**Gate** (`renderer_decal_test.cpp`):
- The decal seen directly: FLIP ≤ 0.05 against the reference. Measured 0.038.
- The decal in a mirror: over the pixels the decal changes in the reference, the radiance ratio
  with/without the decal matches the reference within 5 %. Measured 3.8–4.3 %.
- The whole mirror view is not gated. It reads about 0.07–0.09 FLIP with or without the decal,
  because the real-time mirror shows the reflected scene with the #58 bias.

## 15. Optical Gallery and VLM Gate

The gallery lives in `tests/renderer/gallery/` as scene JSON plus camera paths. It has 18 views:
1. mirror and rough metals;
2. a glass prism with TIR;
3. a glass of water (volume absorption);
4. clearcoat car paint;
5. sheen fabric;
6. brushed anisotropic metal;
7. iridescent film;
8. backlit foliage cutout;
9. sunset atmosphere with aerial perspective;
10. fog with god rays;
11. a night scene with 1000 emitters;
12. the A4 field;
13. IES and gobo spotlights;
14. SSS and decals;
15. particles over glass;
16. post-processing: DoF, tilt-shift, motion blur, bloom, glare, flare, vignette;
17. an environment map with a small sun;
18. petals over moving water.

Every view is also rendered under SDR, ACES HDR 1000, Matched, AgX and AgX-HDR.

**Captures per view**:
- Converge at 4096 frames;
- Temporal mode at frame 64 after a camera cut;
- false-color luminance.

**Scenes and capture**: each view is a cooked scene `gallery_<view>` (target `kagami_gallery_assets`,
cooked into `build/<preset>/assets/gallery`). `kagami_mirror0 --assets <dir> --scene gallery_<view>
--capture <out>` writes both captures, their false-color images and luminance telemetry at
1920 × 1080; the Temporal capture uses TAA at native scale. Scenes with transmissive materials
need `--memory 12gb` until switching between Converge and Temporal stops holding both modes'
transient targets at once. A capture never streams, so it raises the budgets for geometry, textures
and acceleration structures above the tier's; Stress-7b needs that.

The first batch covers views 1, 3–9 and the DoF part of 16:
- The outdoor views share a 1 km floor, the Atmosphere sky and a 100 klx sun at EV100 13.5.
- Clearcoat and sheen use procedural spheres, because ClearCoatCarPaint and SheenChair need
  `KHR_texture_transform`.
- The iridescence view uses a near-black dielectric under an n = 1.8 film and a titanium-like
  metal under an n = 2.2 film. A silver base or a soap bubble in daylight shows almost no
  interference color: the base reflectance, or the light transmitted through the bubble,
  swamps it.

The second batch covers views 2, 10, 11, 13 and the bloom, flare and tilt-shift parts of 16:
- The prisms (procmesh `prism`, flint glass with n = 1.62 and dispersion 1.0) stand in front
  of a checkerboard wall.
- The fog view is a sunbeam through the window of a closed room, with exponential-height fog
  (density 0.02 /m, falloff 0.3 /m, g = 0.6). Homogeneous fog (falloff 0) extinguishes the sun
  and the sky at infinity, so the reference renders black.
- The night view has 1000 low-poly emissive spheres, not analytic lights: camera and mirror
  rays see emissive geometry, and DI samples its triangles. Each sphere's radiance matches a
  30 cd point light of the same 3 cm radius.
- The spotlight view shows, 3 m apart, a plain cone, a synthetic IES profile (a 7° core and a
  ring at 28°) and a four-pane gobo that also falls on a sphere.
- `kagami_mirror0 --bloom X --flare X --glare X` sets the bloom, flare and glare intensities (default 0, off);
  `gallery_post_bloom` is captured with `--bloom 0.04 --flare 0.002`, and again with
  `--bloom 0.04 --glare 0.05 --vignette 1` for glare (six blades: three spike lines) and
  vignette.
- `--animate` runs one simulation tick before each Temporal capture frame; Converge frames
  always see a frozen world. `gallery_particles` (view 15: embers behind and smoke in front of
  the glass spheres, at dusk) needs it, and its Converge reference has no particles, because
  Converge frames do not draw them. Particles behind glass vanish rather than refract, because
  refraction rays do not see particles.
- `gallery_animation` is the view of Phase 9a: two foxes, one running and one walking, in front of a
  mirror under the sun. It needs `--animate`. With that option Converge comes after the Temporal
  frames, so both show the same pose.
  Converge shows white dots on the floor to the right of the mirror, and a line of them to its left.
  They are not self-hits: the sun lies behind the mirror, and all 46 dots of a 1024-frame reference lie
  where its back and its side face reflect sunlight onto the floor. A path finds this caustic only when
  a diffuse bounce meets the mirror in the direction of the sun, so few pixels do (#317).
- `gallery_environment` (view 17): five spheres on a floor (a mirror, gold with r = 0.15, red paint, iron and
  aluminium) under `environment_sky.hdr`, a computed 512 × 256 sky with clouds and a sun a few texels
  wide. Against the 4096-frame reference, Temporal64 has a mean FLIP of 0.035 and an RMSE of 16×16 block
  means of 1.69 SDR levels (NVIDIA L4, 2026-12-26). Before the MIS of §4.3 these were 0.037 and 2.14, and the
  sun's highlight on the gold sphere was a ragged patch with stray sparks. The white dots of the reference,
  most of the remaining FLIP, are the caustics of the spheres: a diffuse bounce finds the sun in one of them
  by chance alone, and Temporal leaves them out (§9.5).
- `gallery_petals` (view 18): 200 petals with diffuse transmission fall in a low sun onto a dark pool with
  waves, between two posts (§9.6, §9.7). It needs `--animate`. Temporal64 against 1024 Converge frames on an
  NVIDIA L4: mean FLIP 0.032, on the water 0.044. With the history of still water it was 0.054 and 0.094.
- View 12 is the default Mirror-0 scene (`kagami_mirror0 --capture <out>`).
- View 14 (`gallery_sss_decals`) puts three procmesh subsurface objects (`"subsurfaceRadius"`)
  in front of a white wall under a low sun from behind and to the right: a wax pillar candle
  (10 / 7 / 4 mm) with an emissive flame, a flattened green jade pebble (3 / 10 / 5 mm) and a
  white marble sphere (6 / 5 / 4 mm). Three decals: a glossy dark puddle on the floor that
  reflects the flame, a matte red paint patch, and a textured poster on the wall. The Temporal
  capture's p50 reads 0.991 of the Converge reference; the denoiser leaves visible blotches on
  the candle and the marble sphere.
- `--pan X` yaws the camera about +Y at X rad/s over the Temporal frames (60 per second). The path
  ends at the scene camera, so the last Temporal frame shares the Converge view while it still
  moves. `gallery_post_motion` (the bloom scene with a 180° shutter) is captured with
  `--pan 1 --bloom 0.04` for the motion-blur part of view 16. The Converge reference is the still
  view, without blur.
- The pan turns only the rendered view (`Session::setViewTurn`). Moving the camera with a world
  edit (`SetCamera`) bumps `World::revision()`, which restarts every renderer history, so each
  panned frame would start from scratch. Under a 1 rad/s pan, the frame-64 RMSE against Converge
  (SDR gray) is 13.81 on `gallery_post_bloom` and 6.17 on Mirror-0, against 12.63 and 5.71 for
  the still view.

**VLM gate** (Charter §22): a multimodal model checks each set against a fixed checklist:
- fireflies, ghosting, light leaks, banding;
- wrong refraction or TIR;
- denoiser blotches, texture blur;
- HDR clipping, tone-mapping hue shifts.

Any defect fails the milestone. The transcript and verdicts are recorded in the roadmap outcome.

**Known limitations accepted at the Phase 7a close** (owner decision 2026-12-16). The gate does
not fail on these. They stay open as issues:
- View 14 (`gallery_sss_decals`): denoiser blotches on the candle and the marble sphere.
- #58: in the M6 glass view, opaque surfaces read 4–9 % under Converge. Most of the gap is
  indirect light in the glass shadows. It is a luminance offset, not a visible defect.
- #184, resolved by the three-signal denoiser (measured 2026-12-23): short bright dashes along
  Mirror-0's ceiling–wall creases. A smooth +1.5 % offset remains on the crease rows.
- #219: the mottling on the anisotropic spheres (view 6) and the blotches at mirror hits
  (`gallery_sunset`) are gone. Mirror hits near the floor contact read up to 9 SDR levels under
  Converge because the paths lost the sky that mirrors reflect; since 2026-12-26 they are within 1.4 (§5.1).
- #163, #154: NVIDIA-only (Converge darker than on RADV; GPU-AV hang on the task/mesh pipeline).
  These belong to Phase 10a hardware parity.
  Rays that left a ray hit on a large triangle could meet it again on NVIDIA: a mirror showed the 1 km
  floor of the outdoor views with 88 % of its sunlight, in stripes. Such rays now start past the
  rounding of the triangle's vertices in real time too (`offsetRayOrigin`, 2026-12-26).
- HDR presets: offscreen capture is SDR only, so the HDR DRT presets are checked by the §10 tests
  but not by the VLM gate. Physical HDR sign-off is in Phase 11.

## 16. Risks

| Risk | Mitigation |
| :--- | :--- |
| About 7.5 rays/pixel plus cache training exceed the budget | The §12 knob order. M2 and M3 measure before M4 starts |
| Spatial-reuse bias at contact shadows | DI: visibility-aware pairwise MIS (§4.2). GI: no reuse (§5.2) |
| Cache leaks at thin walls | Normal-keyed cells, front-face lookups, one GI ray per pixel with no reuse, and the R-GI wall check |
| Reprojection under large-world rebasing | `prevOriginDelta` everywhere (§7.1), and a 100 km gallery variant of view 12 |
| RDNA 2 cost of non-opaque traversal | Only masked and SSS-probe rays enter non-opaque loops; measured in M6 |
| 3×3 À-Trous too weak for 1-spp GI noise | A fifth iteration (step 16) costs about +0.3 ms *(calibrate in M4)* |
| PR #7 (FLIP) stalls | M0 takes it over on 2026-12-16 |

## 17. Owner Decisions (2026-12-09)

- **Q1 — ReSTIR bias**: accepted. Temporal mode uses pairwise MIS without visibility in spatial
  reuse, bounded by the R-DI and R-GI gates, including their p95 checks. Converge stays unbiased.
  - Amended in M2: DI spatial reuse traces one visibility ray per neighbor for the canonical
    sample (§4.2 step 4).
  - M6 (#58): DI temporal reuse also tests the current winner at the previous receiver (§4.2).
  - M2 also cut the neighbor count from 4 to 2 to meet the A4 frame gate. 2 neighbors measured the
    same quality as 4.
  - The R-DI gate on the 1000-triangle scene measured mean error 17.8 % without these rays.
  - With the rays, at 2 neighbors:

    | Scene | Mean | p95 | FLIP |
    | :--- | ---: | ---: | ---: |
    | 1000-triangle scene | 0.23 % | 6.7 % | 0.013 |
    | A4 room | 0.12 % | 8.2 % | 0.018 |

  - R-GI decides its own spatial visibility in M3.
  - M4b: GI spatial reuse runs at 1 neighbor; DI stays at 2 (§12). Measured R-DI: 0.30 % / 6.8 % /
    0.013 (1000 triangles) and 0.09 % / 8.2 % / 0.018 (A4). R-GI: 1.17 % / 8.0 % / 0.017 (Cornell)
    and 0.52 % / 17.9 % / 0.045 (A4).
- **Q2 — AgX**: AgX and AgX-HDR are implemented in-house from the published construction (§10.3).
  No third-party AgX code or configuration is copied.
- **Q3 — Particles**: the CPU billboard emitter (§9.3) is the 7a scope. GPU particles are deferred
  and not scheduled.
- **Q4 — Thin-walled translucency**: sourced from `KHR_materials_diffuse_transmission`, which is
  still a release candidate. It is optional at ingest, so assets without it still load, and its
  parameters are isolated in `MaterialExtension`.
- **Q5 — Render settings over MCP**: since Phase 10b, `render_settings` reads and sets the quality tier,
  the render scale and the frame rate of a session ([mcp.md §2](./mcp.md#2-tool-catalog)). The DRT preset
  and the feature toggles stay in `RendererDesc` and command-line options, as do tests and gallery captures.
- **Q6 — `color-management-v1.xml` in hosted CI**: Option A. Ubuntu 24.04 ships
  wayland-protocols 1.34; the protocol first appears in 1.41, and its v2 events require 1.47.
  CMake therefore fetches a pinned
  wayland-protocols release (MIT) with a SHA-256 check, and uses it only when the system copy is
  older than 1.47. The pin follows the two-week rule and is recorded in
  `cmake/KagamiDependencies.cmake`, `README.md`, and the license notices.

## 18. Review Disposition (agy Gemini 4 Neon, 2026-12-09)

The first draft was rated "rework". It had 35 findings: 9 critical, 13 high, 8 medium, 3 low and 2
nit. All were checked against the code, the protocol XML and the papers. Four were re-verified
independently: F02 (`MaterialRecord` is fully packed), F04 (`V` points toward the camera), F08
(protocol v3, `ready` deprecated, Ubuntu 24.04 has 1.34) and F09 (Hillaire defaults: Mie extinction
4.440·10⁻⁶).

| Findings | Disposition |
| :--- | :--- |
| F01, F21 (transmissive surfaces in stages 3–4; reference blind to glass and fog) | Applied: §3.1, §9, §3.3 |
| F02 (`MaterialRecord` has no padding) | Applied: 72-byte record, no 16-bit features (§3.2) |
| F03, F22 (demodulation formats; energy compensation) | Applied: §6.1, §3.1 |
| F04, F05, F26 (virtual motion sign; firefly clamp; denoiser math and gates) | Applied: §6 |
| F06 (double counting; mirrors) | Applied: §4.1 ownership rule, §4.3 |
| F07 (mask packing) | Applied: separate `history_reset` and `reactive` targets |
| F08, F29 (Wayland sequence; HDR test scope) | Applied: §10.2, §10.4. The CI protocol source is Q6 |
| F09, F12 (sky coefficients; importance map) | Applied: §4.4 |
| F10, F11 (hit distance; G-buffer) | Applied: §6.1, §2.1, §3.1 |
| F13, F14 (cache keying and atomics; ReSTIR GI) | Applied: §5.1, §5.2 |
| F15, F18 (refraction ends and dispersion; SSS tracing) | Applied: §9.2, §8.3, §14 |
| F16, F17, F30 (RHI prerequisites; DRT limiting primaries; async pipelines and gallery) | Applied: §8.3, §10.3, §13, §15 |
| F19, F20 (budgets and ray count; memory) | Applied: §12, §5.3, §2.1 |
| F23, F24 (TAAU details; jitter consistency) | Applied: §7 |
| F25, F27, F28 (photometry; GRIS confidence; schema and particles) | Applied: §3.4, §3.5, §4.2, §9.3, §11 |
| F31–F35 (wording, citations, minor omissions) | Applied |
| Reviewer's answer to Q5 (add an MCP `render_settings` tool now) | Not adopted. The owner decision stands, and tests use `RendererDesc` instead |
| Reviewer's Q2 alternative (port from Filament or three.js) | Not adopted. The owner chose in-house |
