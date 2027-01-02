# Rendering — Low-Level Design (Phase 7a)

Status: **final (owner sign-off 2026-12-09)**, revision 2 after external review · 2026-12-09 · Charter §6.3, §9–§13, §21.2, §22 ·
Roadmap Phase 7a

This document fixes how Phase 7a replaces the Mirror-0 lighting stand-ins (prototype §6) with the
production lighting path, neural reconstruction and full HDR output. It also fixes the
quantitative thresholds that the roadmap defers to "the Phase 7a LLD".

Until 2027-01-01 the engine reused light samples between pixels and frames (ReSTIR) and denoised with filters of its
own; both are gone, and the history of this file in Git describes them.

## 1. Scope and Starting Point

**In scope**: what the sections below describe.

**Out of scope**:
- Phase 7b: Hi-Z culling, cluster LOD, TLAS residency and refit, streaming.
- Phase 8: UI and the 2D compositor.
- Phase 10a: vendor libraries. DLSS Ray Reconstruction (§7.5) and FSR frame generation (§7.7) have landed since.
- GPU particle simulation (§17 Q3).
- Caustics (§9.5).

**Starting point**: Mirror-0, measured in RFC 0001 §3 on the A4 scene at native 1080p, at 3.96 ms
per frame.

| Today | Replaced by |
| :--- | :--- |
| `direct`: one shadow ray per light; directional, spot/point and rect lights only | Resampled direct light of all emitters, including emissive meshes, sun and sky (§4) |
| `indirect`: one cosine-sampled diffuse bounce; a miss returns a uniform environment | GI rays for blocks of pixels and specular rays, terminated in a world-space radiance cache (§5) |
| `accumulate` + `spatial`: fixed 16-sample history and a 5×5 bilateral filter | A neural network that denoises and upscales (§6, §7.4) |
| Native-resolution rendering, no jitter | Jittered internal resolution and dynamic resolution (§7) |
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
| 3 | `visbuffer` | internal | `visibility`, `depth`. Opaque and masked materials only (§8) |
| 3 | `resolve`, `resolve_mirrors` | internal | Guide buffers and `emission` (§2.1); what flat mirrors show takes their place (§5.3) |
| 3 | `visbuffer` once more, `native_surface`, `native_mirrors`, `native_edges` (`NativeSurfaces`, §7.8) | native | Tint, normal, motion and distance of every native pixel |
| 4 | `di_presample`, `direct_light` | internal | Direct light, demodulated (§4.2) |
| 4 | `gi_quick`, `gi_shade`, `gi_trace` | one ray per block of 1, 4 or 16 pixels | Indirect diffuse, and rough indirect specular (§5.2) |
| 4 | `spec_quick`, `spec_shade`, `spec_trace` | internal | Glossy and mirror indirect specular (§5.3) |
| 4 | `toon_visibility`, `toon_temporal`, `toon_shade` (with a toon surface in view, §4.6) | internal | Key light of toon surfaces, added to `emission` |
| 4 | `cache_update` | sparse | Accumulates training paths into the cache's staging buffer (§5.1) |
| 4 | `cache_resolve` | table | EMA, eviction and probe-window maintenance (§5.1) |
| 4 | `fog_inject`, `fog_integrate` (when `Fog` is active) | froxel | In-scattering and transmittance volume, after `cache_resolve` and before GI; before `cache_update` in the first frame after a reset (§4.5) |
| 5a | `shaft_maps` (with local fog alone, §4.5) | 1024², 256² per mirror image | Where directional lights reach the fog, read by `spec_trace` and `light_compose` |
| 5a | `light_compose` | internal | Noisy linear Rec.2020 radiance (§6.1) |
| 5a | `translucent_prepass`, `translucent_quick`, `translucent_shade`, `translucent_resolve`, `glass_fill`, `glass_image`, `translucent`, `translucent_composite` (§9) | internal | Alpha-blended, refractive and particle surfaces, composited over the opaque radiance. Write `reactive` |
| 5b | `light_ways` | one entry per 8×8 pixels | Where the light comes from, over 32 frames (§6.2) |
| 5b | `network_inputs`, `network_guides` | internal | What the network reads: light by the tint, surfaces, depth and motion (§6.2) |
| 5b | `tint_upscale` | internal → native | The tint (§7.2) |
| 5b | `network`, `network_steady`, `network_output` | internal → 2/3 native → native | Native linear Rec.2020 radiance (§7.4) |
| 5b | `native_compose`, `taa` (`NativeSurfaces`, in place of `network_output`) | 2/3 native → native | The light within the surfaces, times their tint, antialiased (§7.8) |
| 6 | `exposure`, `bloom` (incl. glare and flare), `dof`, `motion_blur`, `drt` (incl. vignette) | native | `hudless` (§10, §11) |
| 8 | `encode` | native | Swapchain image (sRGB, PQ or scRGB) |

**Converge mode** replaces stages 3–5 with `reference_pt` (§3.3). That pass traces its own jittered
primary rays against the TLAS, so it sees glass, alpha-blended panels and fog. Converge still runs
the unjittered `visbuffer` only when a pick or visibility readback is requested.

### 2.1 Targets and memory

Internal targets are allocated at the quality tier's maximum internal resolution, which is the
nominal scale (0.5 of native unless the caller sets another). Dynamic resolution only lowers the scale from there (§7.2).

| Target | Format | Notes |
| :--- | :--- | :--- |
| `visibility`, `depth` | Rg32Uint, D32F | Of the Visibility Buffer |
| `motion` | Rgba32F | Unjittered pixels and, in z, the change of the distance along the view (§7.1), objects included |
| `reactive` | R8Unorm | `ReactiveMask`. `resolve` writes how fast waves turn a reflection (§9.7), 0 elsewhere; `translucent` raises it (MAX blend). Read by the tint accumulation (§7.2) |
| `position` | Rgba32F | Camera-relative. Kept (Charter §6.3); depth reconstruction is a 7b memory item |
| `normal_roughness` | Rgba16F | World-space shading normal in RGB, roughness in A: guides of the network. For a coated material the roughness is the smoother of base and coat, kept at or above `kMirrorRoughness` unless the base is a mirror. Lighting evaluates coated (extended) materials again from the VisBuffer, so it keeps the base roughness. The stored normal is up to 5e-4 too long or short, and lighting normalizes it (`loadGBuffer`): the peak of a GGX lobe depends on `1 − (n·h)²` at the scale of `α²`, so at roughness 0.2 single pixels of a highlight were off by up to 57 % of its peak. |
| `emission` | Rgba16F | Added after the albedos |
| `diff_albedo`, `spec_albedo` | Rgba16F each | What the light is divided and multiplied by (§6.1) |
| `direct_radiance`, `spec_radiance` | Rgba16F | Demodulated RGB |
| Block lights | Buffer, 20 B per block | Indirect light, its pixel and how far it came (§5.2) |
| `mirror_image` | Rgba16F | Motion and distance of what a mirror shows (§6.2) |
| Toon key visibility (§4.6) | Rg16F history ping-pong (mean, length); transient R16F sample and Rg16F filtered value (mean, error) | Allocated by the first frame with a toon surface in view; 14 B/px internal |
| Network inputs | Rgba16F color, guides and tint, R32F depth, Rgba16F motion | Internal extent; the network's own history is the library's |
| Tint | Native Rgba16F history ping-pong | — |
| Radiance cache | 48 MiB table + 32 MiB accumulation staging (§5.1) | — |

At 1440p in the A4 room (RX 7900 XT, 2027-01-01), the transient targets take 749 MiB, all categories 859 MiB, and the
driver reports 1410 MiB.

The targets belong to the `TransientTargets` category (1536 MiB). The 12 GB memory tier
(`rhi::k12GbMemoryBudgets`, `kagami_mirror0 --memory 12gb`) raises
`TransientTargets` to 5632 MiB and leaves the other categories at the baseline.
Phase 7b enforces the 8 GB total under VMA caps. The Mirror-0 Rgba32F `direct`, `incident` and
`history` targets are removed.

Persistent sets (accumulation history, tint, the memory of the network, fog
volumes, sky LUTs, radiance cache) are allocated all or nothing (#96 A13). When the native or the
allocated internal extent changes, the renderer first retires everything of the old extents, the
graph's transient blocks included, and drains the device once (`releaseExtentTargets`, #278). A
resize then needs one extent's targets inside the category budget, not the new histories next to
the old blocks. A failed allocation retires the partial set, so the next frame allocates again at
any extent, including the previous one.

An accumulation mode switch needs one mode's targets, like a resize (#119). A Temporal frame
releases the Mean/Converge history, and a Mean or Converge frame releases the tint;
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

**Lighting variants**. At instance gather, OR the material flags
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
- **NEE**: through the §4.1 light sampling, with no reuse. Finite-solid-angle emitters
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
- **Excluded**: the radiance cache, the network and particles. Particles are cosmetic and
  have no reference (§9.3).

It shares `bsdf.slang` and the samplers with the real-time path. Any difference a gate finds is
therefore a cache, denoise or upscale error, not a shading mismatch.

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

**Ownership rule**: `direct_light` (§4.2) owns every emitter for the diffuse lobe, and for the specular lobe
on non-mirror pixels. That means lights, emissive triangles, sun and sky. Indirect paths (§5)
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
- **Rejected**: skipping the shadow rays of groups that bring a cell little light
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
  - direct light area-samples every triangle (§4.2);
- sky: the importance map from §4.4;
- sun: cone sampling.

### 4.2 Direct light (`direct_light`)

Each pixel resamples (Talbot 2005) candidates of all lights and traces shadow rays to the winners. It
takes nothing from other pixels or frames: the network that denoises (§7.4) takes noise that neighbours
share for light.

1. **Finite emitters**: 4 light candidates (8 on metal), each the best of 4 entries of a light tile
   by its light at the receiver without the BSDF. Smooth surfaces also follow rays of their own lobe to the
   reflections of lamps, 1 below a roughness of 0.5 and 2 on metal below 0.8, with balance-heuristic MIS weights.
   - `di_presample` draws 128 tiles × 1024 entries per frame from the §4.1 alias table. Every candidate takes
     a tile of its own, so that neighbours do not share their choice.
   - The light of one sample is bounded by `min(π, L / reflected)` over its solid angle (`boundedWeight`):
     where an emitter touches the receiver, `1/d²` of an area sample has no bound, and single frames sparked.
     An NEE sample of an emissive triangle at a ray hit stands for at most 16π sr (`kMaxSampleSolidAngle`).
2. **Directional lights** and their images in flat mirrors (§4.7): all of them are streamed by the light
   that they bring. Their disk is sampled by `diskImportance`.
3. **Sky**: 4 candidates by the radiance of the sky (§4.4).
4. **Rays**: the three winners stand for unshadowed light, so the brightest may well be hidden. It takes the first
   shadow ray. Each weaker one then follows with the probability `brought / (0.5 · (arrived + brought + unseen))`
   (`rayChance`), where `arrived` is the light that got through so far and `unseen` is 0.03 in exposed light; what
   it brings is divided by that. In the shade of the sun the lamps and the sky thus get a ray each, in its light
   few pixels take a second one. One ray for all had been drawn by unshadowed light until 2027-01-01: a lamp in
   the shade of a sun a thousand times as strong got one ray in a thousand, and the p95 error of the A4 room was
   0.46 after 1024 frames instead of 0.03. It costs 0.6 to 0.8 ms at 1080p. Translucent surfaces and particles do the same with two groups, the
   directional lights and the rest.

Smooth and extended materials run in a kernel of their own (`directLightSmoothMain`): the second ray query
and the lobes cost every thread registers.

Rejected: lighting a quarter of the pixels with four times the light doubled the error of the image. A light
tree or grid in place of the alias table lowered the error by 10 to 15 % on the best views, and was not
built.

**Gate R-DI** (`renderer_lighting_test.cpp`): 32 rectangular, disk, sphere and spot lights, 1,000 emissive
triangles and the sky at 480×270 against Converge with 4096 frames. Mean luminance error ≤ 5 %, p95 ≤ 20 %, mean
LDR-FLIP ≤ 0.05.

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

**Forward-shaded fragments** (§9) run RIS with `M = 4` over §4.1, once for the directional lights and once for the
rest, with up to one shadow ray each (§4.2).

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

Aerial perspective is applied in `light_compose`, `translucent` and, in Converge, `accumulate` to surfaces;
sky pixels already include it. Its 32 depth slices follow a cubic distribution (`t = maxDist · s³`) with a
first-slice fade-in, and each slice queries the TLAS for sun and sky visibility so indoor cameras do not
receive unoccluded outdoor aerial in-scattering (`atmosphere.cpp`, `sky.slang`).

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
  transmittance at each slice's far end. `light_compose` applies it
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
  - `light_compose` integrates along the view ray of each pixel, in steps of 0.3 m (0.15 m without jitter) and at
    most 64 per light. No ray and no random number of a froxel is left in a shaft.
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
    large. The maps and their integration cost 1.4 ms, most of it in `light_compose`.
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
(`evaluateSample`). The model's radiance is
added to `emission`, after lighting and before the network. `light_compose` adds `emission` unchanged, so no composition knows about toon pixels.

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
- Mirror lobes are left out, as in `direct_light` (§4.3): `spec_trace` shows the light in them.
- The light is a point in the evaluation. Its disk of angular radius `r` and the pixel's footprint
  widen the lobes: `α² += r² / 8 + min((|dN/dx|² + |dN/dy|²) / π, 0.18)`. A lobe keeps its energy, so a
  highlight thinner than a pixel gets dimmer instead of flickering.
- `specularToony` hardens the edge of the base lobe. With `d` the GGX distribution relative to its
  peak, the lobe is scaled by `ramp(d) / d`, a ramp from `toony / 2` to `1 − toony / 2`: the peak keeps
  its height and the slope becomes an edge at half of it.

**Outlines and the depth rim** (`shaders/common/toon_edges.slang`, `ToonDesc::outline` and `depthRim`)
are lines on the edges of a surface, found in the distances around a pixel. Both lie on the nearer
surface, inside its silhouette. There the G-buffer has the material that colors the line, its motion
and its depth, so the network antialiases it, and motion blur, depth of field, fog and translucent surfaces
in front treat it like the surface. A pass after the network would have to reconstruct all of that. Widths are
in pixels of a 1080-line image.
- *Outline*: the surface behind must be farther by more than 20 units per unit across the image, or
  the limb of every smooth shape would be a line several pixels wide. A sample `k` pixels from the
  nearest such surface covers `saturate(width + 1 − k)`, which gives the line its width, also below one
  pixel. The line multiplies the albedos, the emission and the key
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

**Brows and lashes through the hair** (`shaders/common/toon_through_hair.slang`,
`ToonDesc::throughHair`): a rasterizer draws them a second time over the hair. Here `toon_shade` sends a
ray on from each Hair pixel, away from the camera, over 0.1 m. It sees only the instances with a
`throughHair` above 0, which have a TLAS mask bit of their own (`kTlasMaskThroughHair`), so it
costs little where there are none.
- What it finds is a pigment on the hair. By `throughHair` it replaces the hair's base color, its
  shade color and the albedo, and dims the highlights. The hair's lighting,
  motion and depth stay, so there is nothing to shade or reproject twice.
- A second ray looks for a blocker in between: everything but Hair hides the brow. The last
  millimeter does not count, as brows lie on the skin. Back faces do not show.
- The last quarter of the reach fades out. Textures are read at mip 0, as in the other passes that
  hit a surface near the camera; the frames average them.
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
| 3 Terminator | Render scale 0.75, 64 frames: ≤ 2 toggles per pixel (45/55 % hysteresis), swing < 5 % of the band. Light turning 1° per frame: p95 against a still frame < 1 % | 0 toggles, 1.2 %; 0 |
| 3 Face, Hair | As the first half of 3, for the edge of the painted shadow and a highlight of exponent 2000 | 0 toggles, 0.9 % and 2.9 % |
| 3 Highlight | As the first half of 3, a metal of roughness 0.2 at hardness 0 and 0.9: swing < 10 % of the peak | ≤ 1 toggle, 1.9 % and 6.4 % |
| 4 Energy | Ramp = saturate(N·L), black shade color, against the physical sphere: worst < 1 % (key alone); rms < 1.5 % at 1024 frames (two lights); mean within 1 % (201 lights) | 0.5 %; 1.1 %; 0.07 % |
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
- When a lamp goes on or off, every cell keeps its light as a first guess that counts for no sample, the deposits of the
  frame before are dropped, and the cache is resolved before the rays that read it. The image of that frame takes at most one frame of history (§7.8).
- While emitters move or change, cells keep `lerp(1, 0.75, share)` of their samples per frame, randomly rounded, where
  `share` is the share of near-camera illumination (`power / distance²`) from emitters that moved or changed (1 for a
  moving directional light or sky change), decaying each frame after motion stops: a full 32-sample average would lag by
  dozens of frames, while a single distant moving emitter no longer shakes a whole static room. Until 2027-01-02 they
  faded at 0.75 while anything moved, and a fan or distant scooter left the cells of a room with few samples and boiled.
- `cache_update` starts one training path per 8×8 pixel tile, 12×12 in images beyond 1280×720 (a random pixel, per frame), or per
  4×4 tile for the first 8 frames after the cache was emptied, with up to 4 bounces; on a cache
  miss its last vertex continues with the same full-path miss continuation as `vertexIndirect`
  instead of depositing a one-bounce-deep tail. A light that steps in every frame (§6.1)
  empties the cache every frame and gets no denser training.
- Each estimate is deposited at four levels, the vertex's own `L` to `L + 3` (2026-12-22; before,
  `L` and `L + 1`). A lookup takes the fine cell once it holds 16 samples. Until then it fills up
  with the samples of the next coarser cells. After a reset a cell holds about one sample, and
  every ray that ends in it repeats that sample's error, over more pixels than a denoiser can
  average: these were the cloudy blotches of the first frames. Reading `L + 2` on a miss alone
  used to leak light in the A4 room (R-GI p95 0.224 over the 0.20 gate); a settled cell now
  stands alone, so thin walls keep their fine cells.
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

**Reset convergence (#58)**: the full-path miss continuation above keeps the first frames after a history reset
as bright as the settled image. The closed high-albedo room gate in `renderer_glass_test.cpp` checks frames 16 and 256
against Converge at 0.93–1.05.

**Leak control**: the normal axis in the key, front-face-only lookups, and ray-origin offsetting
(Charter §9.3).

### 5.2 Diffuse and rough indirect light

One path-traced ray per block of pixels (`FrameDesc::giBlock`), which ends in the radiance cache.

- **Three kernels for one kind of ray** (`common/ray_queue.slang`). A kernel that knows every material and continuation holds so
  many registers that few of its threads run at once, and each ray then costs dozens of times its trace. So `gi_quick`
  finishes the rays whose light the cache knows, `gi_shade` lights the ends with plain materials behind smooth glass at most,
  and `gi_trace` knows everything. Each queues the pixels it leaves, and an indirect dispatch takes them up with the same
  random numbers. Reflections (`spec_*`) and refraction (`translucent_*`, §9.2) work alike.
- **The rays**: a block of 1, 2×2 or 4×4 pixels traces one ray from one of its pixels, drawn in proportion to
  the albedo of the lobes it lights (`indirectTint`, `pickPixel`). Blocks that reflect little get their ray in fewer frames.
  - The ray is cosine-weighted. Where the base GGX lobe is too rough for `spec_trace` (§5.3) it is a
    visible-normal reflection of that lobe with probability
    `p = A_spec / (A_spec + A_diffuse + A_sheen)`, and the pdf is the one-sample MIS mixture.
  - The hit radiance is NEE at the hit (one §4.1 sample, and one of each directional light) plus the
    cache lookup. Its lights shine on lobes of a GGX alpha of at least 0.25 (`kIndirectLightAlpha`), as
    do those of the cache, the fog and the particles: the image of a lamp in a polished floor is a thousand
    times brighter than the floor, and one ray in hundreds that met it left a blot on a wall.
  - It includes no emission at the first hit (§4.1). A miss adds what direct light does not sample: the
    uniform environment and, below the horizon, the ground.
  - A hit nearer than 4 cache cells does not end in the cache: next to a crease the rays of many pixels end
    in the same few cells, and one bright cell showed as a spot.
  - The lamp of its NEE sample is the likeliest of 8 (`drawFiniteEmitter`), in proportion to its light there without the
    shadow. With one draw by power, a few rays caught the lamp beside them and brought it for all the lamps they might
    have drawn. Panned along the ceiling of the Bistro's bar, the picture was off by 0.29 stops of the path-traced one
    in blocks of 16 pixels, and by 0.16 with 8; 16 gained little more. They cost 0.4 ms. The further vertices of a path that
    misses the cache do the same (0.14 stops, 0.3 ms).
  - **Bound of one ray** (`common/light_bound.slang`): what a few rays find beside a lamp left sparks on mouldings and
    dark wood while the camera turned. `gi_trace` counts its rays in a histogram by how many times the usual light of
    their place they bring. `cache_resolve` puts the bound where half of the sum would be lost, but not below 4 times the
    usual: most scenes lose little.
    - The *usual light* is that of the coarsest cache cell at the place, but no more than the brighter of two around it.
      A cell jumps when a rare ray reaches it: alone, it let the next rays pass.
    - *What is lost comes back* without the noise, as a share of the usual light. 4096 hashed regions, cells of 0.4 m and steps
      of one stop, each sum what their rays lose over some 32 frames, decaying their integer sums with unbiased stochastic
      rounding (shared threshold per region in `resolveRayLightRegion`). `gi_trace` only adds to the sums, and reads the share
      that `cache_resolve` found from those of the frames before. One share for the whole image took light from the
      lit side of a wall and gave it to the shade (+36 %).
    - Two frames of the histogram count, so that the bound follows a light that comes on. The first 8 frames of an empty cache
      and images of fewer than some 1000 counted rays a frame have no bound.
    - In 24 frames of a turning camera in the Bistro, blocks of 8 pixels more than a stop above their median over time
      fell from 21 in 100,000 to 9. With no noise in the indirect light at all there are 6.
    - The box of the R-GI gate is within 0.5 % of its reference; the shade behind its wall is 7 to 9 % too bright. A room that
      one sunlit patch lights has 92 % of its light, and 89 % without the bound, as the network takes its rare rays for
      outliers; a fixed bound left it 77 %.
    - Metal has no bound: the cache does not know its light.
  - The hit's radiance is clamped at `kGiMaxRadiance`. In front of rough metal, a sample that exceeds 64
    times the mean of its subgroup is dropped.
- **Gathering** (`common/pixel_pick.slang`, in `light_compose`): the ray's light, as on a white surface, is stored
  per block. Every pixel takes that of one random block around it whose pixel lies on the same surface: 8 tries by
  normal and plane distance, the last of them its own block. Pixels at the same place in their blocks look equally far
  aside, so that each light goes to as many pixels as a block has. Left to the pixels that found it, 16 times as strong,
  the network kept the brightest light as dots for many frames.
  - **Reach**: up to 12 blocks, but at most 1/11 of the image height. Nearer together, the network takes the pixels that
    share a light for detail: in a dark room with fog and blocks of 2 the brightness of a pixel varied by 9 % over time
    (median) with a reach of 1/90 of the height, by 0.8 % with 1/11.
  - **Walls**: no farther than half the way to the nearest surface that the rays of the blocks around the group of
    pixels met, and at least 1/90 of the height. A block farther away than that surface counts as unlike. Without this the
    light of a room passed under the thin wall of the Cornell box: 0.37 instead of 0.075 on the shaded side.
  - **Lobes**: the light is divided and multiplied by the albedo of the lobes that `gi_trace` lights alone; `resolve`
    writes their share to the alpha of `spec_albedo`. With the whole albedo a mirror took the light of the rough
    metal beside it.

`giBlock` is 2 unless the caller sets it. The quality tiers use 4 (Low), 2 (Medium and High) and 1 (Ultra). With a
frame budget the controller of §7.3 changes it before the resolution.

On the A4 room (480×270, LDR-FLIP against the reference) blocks of 1, 2 and 4 give 0.025, 0.025 and 0.028, and on the
Cornell box a p95 error of 9.6, 12.1 and 13.1 %. In the Bistro at 4K, 4 instead of 2 saves about 4 ms.

### 5.3 Specular indirect and reflections

- **Flat mirrors** (`common/flat_mirror.slang`): metal without bumps, smoother than `kMirrorRoughness`, reflects each camera
  ray in one direction. `resolve_mirrors` traces it and puts the surface that it meets in the mirror's place: position,
  normal and motion of its image, and its material with the share of light that the mirror sends on. Every later pass lights it as
  if the camera saw it. So its texture is as sharp as elsewhere, and its albedo is divided out and multiplied once.
  - Up to 4 panes of thin glass may lie between. They take their share of the light, and what they reflect themselves
    goes to `emission`. Thick glass has no single surface behind it: such pixels go to `spec_trace`.
  - Mirrors that curve, and mirrors seen in mirrors, go to `spec_trace` too.
- **`spec_quick`, `spec_shade`, `spec_trace`** share the other pixels with `roughness < 0.3`, base or clearcoat (§5.2):
  - One VNDF-sampled ray (mirror pixels use the exact reflection direction).
  - The hit is shaded with full `bsdf.slang`, NEE and the cache. Glossy hits take one NEE sample.
    Mirror hits take 8 and average them (`kMirrorNeeSamples`): the network keeps what a mirror shows as sharp as a
    surface, grain included.
  - What shines in a mirror, an emitter or the sky, goes to `emission` rather than to the specular light, so that the
    tint holds it (§6.2).
  - The first hit adds no emission, except on mirror pixels; a miss adds the sky on mirror and
    glossy lobes below `roughness 0.3` only (§4.3).
  - A ray that meets glass goes on through it (`followInterfaces`), up to the interfaces of indirect paths. It stopped
    there until 2026-12-31, which left windows, bottles and the rooms behind them black in every mirror and metal. After
    a mirror, smooth interfaces also pass on the lamps they show: no light sampling owns those.
- **Rough pixels** (`roughness ≥ 0.3`): specular indirect takes the GI ray, as
  `f_spec(V, ω_i) · cos θ_i · L_i / pdf(ω_i)` (§5.2).
- **Specular occlusion only** (Charter §10.2): no standalone AO term exists. Short-range ray
  occlusion may guide a denoiser, but never multiplies lighting.

**Rays per pixel**: direct light takes 1 to 3 shadow rays (§4.2), and up to 2 rays towards
reflections of lamps on smooth surfaces. GI takes 2 rays per block, so an eighth to 2 per pixel. Reflections take 2, or 9 in a
mirror: the trace and 8 NEE samples at the hit. Cache training takes about 0.5.

**Gate R-GI**: same method as R-DI, on the A4 scene and on a Cornell box with a 5 cm dividing wall
and strong color bleed. Pass *(calibrate)* if:
- mean luminance error ≤ 5 %;
- p95 ≤ 20 %;
- mean LDR-FLIP ≤ 0.06;
- no light on the shadowed side of the wall above the reference + 2 %.

## 6. From Noisy Light to the Network (Charter §10.4)

The engine has no denoiser of its own. The lighting passes write noisy light, `light_compose` puts it
together, and a neural network (§7.4) denoises and upscales the frame. The engine's part is noise that such
a network can remove, and guides that say what is detail.

### 6.1 Signals

| Signal | Holds | Written by |
| :--- | :--- | :--- |
| `direct` | Direct light of all lobes, and light through skin (§14) | `direct_light`, `subsurface` |
| `specular` | Reflections of lobes below a roughness of 0.3 | `spec_trace` |
| `emission` | What the surface sends out, the sky, toon key light, and what shines in a mirror | `resolve`, `toon_shade`, `spec_trace` |
| Block lights | Indirect light, one entry per block (§5.2) | `gi_trace` |

- `direct` is divided by the sum of the diffuse and the specular albedo of the pixel, `specular` by the latter, and the
  block lights by the sum without the lobes that `spec_trace` lights. The albedos are at least 10⁻³ on surfaces and 0 in the sky.
- `light_compose` gathers the block lights, multiplies by the same stored albedos, and adds emission,
  aerial perspective, fog and light shafts. Its result is linear Rec.2020 radiance, as noisy as the rays left it, with
  the transmittance of aerial perspective and fog in the alpha.
- Values are pre-exposed and limited to 6·10⁴, below the f16 maximum.

**Accumulation modes.** `Temporal` frames go to the network. `Mean` frames average the same real-time light
at native resolution with weight `1/N`: this shows the bias of the estimators without the network. `Converge`
is the reference path tracer (§3.3).

### 6.2 What the network needs

- **Noise that is independent from pixel to pixel.** What neighbours share it takes for light, and keeps. It is why no
  pass reuses samples of other pixels in place (reservoirs, blue-noise masks, one light for a block), and why
  `light_compose` gathers at random.
- **No outliers it cannot average.** A pixel a thousand times as bright as its neighbours stays as a dot for many
  frames. The remedy is to share its light among pixels: tight clamps raised the error by 8 to 35 %.
- **Light without texture.** It takes a faint texture under noise for noise. `network_guides` therefore divides the
  frame by its *tint*: the sum of both albedos and what shines. `shineTint` compresses the latter: it leaves
  the network the square root of a luminance below 1 (at least 0.04), and `luminance^-0.25` (at least 0.3) of one above.
  Undivided, a lamp a thousand times as bright as the wall behind it spread over its edge, and the sky over the
  horizon. The tint has no noise, is accumulated at the native extent (§7.2), and is multiplied back. Fine texture is
  therefore native.
  - **Relief** is in the tint too: how much more or less of the light a normal gets relative to its tile's mean normal
    (`facing(way, normal) / facing(way, mean)`, 0.25 to 2), for the network smooths what normal maps add to lit surfaces.
    `light_ways` keeps the mean direction of the arriving light and the tile's mean normal per 8×8 pixels, from the
    strongest lamp of each pixel and the GI rays. The full light level instead of the relief alone doubled the flicker and
    showed the tiles. A tile stays with one surface as long as it holds 8 of its pixels: with a random one, tiles over thin
    things flickered. The relief of a new surface comes in over 3 frames where lamps light it and over 16 where GI rays do,
    whose mean direction is noise at first.
  - **Fog and what blends** over a surface, particles among them, have no albedo that a guide could tell. The tint
    counts them as 0.5 by the share that they cover, and the surface by the rest.
  - **Toon surfaces** have no noise either. On opaque toon pixels `network_inputs` normalizes the toon key light by
    the key light's exposed irradiance (`keyExposed · 0.08`, exposure-invariant and below `kTintWhite`), moves the band
    into the tint, scales diffuse and specular inputs by `0.01` to remove the band step from the network input, and
    keeps the unscaled diffuse albedo in the albedo guide so the network sees no false shadow edge. Premultiplied
    translucent veils attenuate the toon tint in proportion to `1 − opacity` before compositing. At native unjittered
    resolution `taau` bypasses tint history on toon pixels (`historyLength = 0`), removing moving-light band lag and
    exposure drift. `network_steady` clamps toon pixels to the 3×3 range of their own toon inputs so the network cannot
    darken bright toon edges against black.
- **What glass shows, not the glass.** Where smooth glass shows a pixel of the opaque image (§9.2), the guides are those
  of the surface there, its albedo by the share that the glass lets through, and the motion is that of its image:
  the motion of the glass plus the difference of both, carried back through the refraction by least squares over the
  neighbours.
- **What mirrors show.** Where every ray of a pixel goes to a mirror, `spec_trace` writes how far away the image of its hit is
  and how it moves (`reflectedImage`): by the mirror equation with the curvature of the normals around the pixel, and with
  the motion of both the mirror and what it shows. The guides take depth and motion from there, and keep the normal
  of the mirror. Stripes that slide past a mirror have 1.00 of their contrast with it (0.95 without), and at
  half scale 0.90 (0.84). The albedo of the hit in the tint gained nothing.
- **A steady exposure.** Its history holds colours in the units of its input. The engine therefore gives it the exposure
  that the history started with (`networkExposure`), and starts anew when that of the frame is 64 times as much or as little.

### 6.3 Image gates

**Setup**: against the Converge reference, 4096 frames for static views and per frame for animated ones,
at 480×270. LDR-FLIP is measured on the ACES 2.0 SDR output at fixed exposure. Every gate requires zero NaN or Inf
pixels.

| Case | Measured (half scale unless noted) |
| :--- | :--- |
| Indirect light, box with a wall (R-GI), native scale | Mean ≤ 0.5 %, p95 9 to 13 %; the shade behind the wall 7 to 9 % too bright |
| Direct light, A4 room, native scale | p95 3.0 %, FLIP 0.013 |
| Indirect light, A4 room, native scale | p95 15 % |
| Light switched off, on or moved (D-b), native scale | Error ≤ 6.2 % from the first frame on; a large surface lit up: 17 % at frame 1, 13 % at frame 3, 10 % at frame 8 |
| The same at half scale | Large surface lit up: 27 % at frame 1, 13 % at frame 3, 10 % at frame 8 |
| Roughness ladder, flicker for blocks of 1, 2 and 4 (D-c) | 0.83, 0.98, 1.83 |
| Flat mirror (D-c) | FLIP 0.046, of which 0.028 are there without the network |
| Trail behind a moving object | 5 to 11 pixels |
| Shadows that move over a still floor, native scale (D-d) | 8 % of the shadow of 16 frames earlier is left; 5 % by the network alone |
| Noise on a board that approaches, against one at rest | 0.0175 and 0.0162 |
| Smooth glass sphere, native scale | 1.11 × the energy of the reference; other glass 0.95 to 1.00 |
| Sun through glass | 1.01 × at native scale, 1.16 × at half |

The bounds in the tests lie a little above these numbers. They hold the image as it is; they are no promise that it is free of faults.

## 7. Reconstruction: Jitter, Dynamic Resolution and the Network

### 7.1 Jitter and frame constants

**Jitter**: Halton(2, 3) in internal pixels, with `phaseCount = clamp(8 · (native/internal)², 8, 32)`.

How the jittered and unjittered matrices are used:
- `visbuffer` rasterizes with the jittered projection.
- Motion is computed from the *unjittered* current and previous clip positions (`reprojectedMotion`), with the change of
  the distance along the view in z, objects that move included: the network drops the history where that fails. `resolve`
  writes it for every covered opaque pixel from the analytic surface, and zero for the background.
  The VisBuffer no longer emits opaque motion or clears the reactive mask; resolve initializes
  the latter before translucent passes write it. The refracting prepass retains rasterized motion.
  The current point comes from
  the ray-plane distance, and the previous point adds the instance's transform difference, which
  is exactly zero for a still object. The rasterizer interpolates the previous clip position
  across the triangle; on the gallery's 1000 m floor that was off by up to 0.4 px with a still
  camera, which blurred static shadow edges over 10–25 px. The analytic motion stays below 0.001 px.
- `resolve` reconstructs with the jittered `inverseViewProjection`, matching the rasterized pixels.
- The network gets the negated `jitter` and motion without it. `accumulate` (Mean and Converge) reads its history per
  pixel, without reprojection.
- `pick` no longer reads the VisBuffer. It traces an unjittered primary `RayQuery` at native
  `(u, v)`, so it also sees glass and alpha-blended surfaces.

**`FrameConstants`**:
- `jitter`;
- `extent` (internal), `prevInternalExtent`, `nativeExtent`;
- `prevOriginDelta`: `float3(prevCameraPos − cameraPos)`, computed in double on the CPU. It rebases
  every previous-frame position (Charter §6.3).

**Cross-frame UVs**: any internal-resolution history is sampled at
`uv · prevInternalExtent / allocatedExtent`, clamped to
`(prevInternalExtent − 0.5) / allocatedExtent`, so padding texels are never read.

### 7.2 Tint accumulation (`taau`, `tint_upscale`)

Temporal accumulation of an image without noise, from the internal to the native extent: the tint of §6.2,
and the frames of the editor's solid view.

1. **Current sample**: Gaussian reconstruction from the 3×3 internal samples around the output
   pixel's jittered position, with σ = 0.4 *native* pixels.
2. **History**: motion dilated to the closest-depth sample in 3×3; 5-tap Catmull-Rom history sampling. Depth and motion are
   those of the guides (§6.2): the image in a mirror lies behind the mirror's frame, which keeps its own motion.
3. **Rectification**: YCoCg variance clip, γ = 1.0, rising to 1.25 when the history length exceeds 8, intersected
   with the range of the 3×3 samples. It applies only where the image has changed or something moves or moved. At a
   scale of 0.375 the samples of one frame lie 2.7 pixels apart and do not show the detail between them, which the clip
   took out of the history. `changed()` compares five samples with the history at the same places: where detail alone makes
   them differ, they do not all differ to the same side.
4. **Blend**: each sample counts by its Gaussian weight, `α = max(w / Σw, 0.8 · reactive)`, with `Σw` up to what
   `max(16, phaseCount)` frames add on average. Until the first sample falls near a pixel, a wider Gaussian of little weight
   fills it.

Contrast of the Bistro's interior that the image keeps, of a reference with 256 paths per pixel, at 4K and a scale of
0.375 (2027-01-01):

| Size of the detail | 1–2 px | 2–4 px | 4–16 px |
| :--- | ---: | ---: | ---: |
| Every frame with the same weight, always clipped | 0.08 | 0.36 | 0.67 |
| By the weight of the samples | 0.14 | 0.39 | 0.67 |
| And clipped only where something changed | 0.20 | 0.45 | 0.69 |

All of it works on `c / (1 + c / 4)` of the image, continued above 24 by a logarithm of the same slope
(`historyFromTint`), about as a display shows it, rounded to nearest f16 before storing to `Rgba16Float` so round-toward-zero
stores do not bias bright tints down. Mixed as light or as its fourth root, a pixel with a tenth of a lamp
on it was as white as the lamp, and the outlines of lamp shades were staircases.

### 7.3 Scale, dynamic resolution and memory

- **`Upscale`** names the scale of the internal extent (0.375 to 1, 0.5 by default), the frame budget and
  the network. `NoUpscale` renders at the native extent; the network denoises there as well. `NativeSurfaces` keeps the
  surfaces native and the light at a fixed scale (§7.8): games start with it (`Settings::renderScale` 1).
- **Scale range** with a budget: [0.375, nominal] per axis, in steps that keep the internal extent a multiple of 8 px.
  Internal targets are allocated at the nominal scale, so a change of scale never reallocates (§2.1).
- **Controller** (`Upscale::frameBudgetMs`, `controlScale`):
  - Measures the time the graphics queue spends on the frame's passes, the union of their
    intervals. Frame F reads the timings of frame F − 3 (`kFramesInFlight` + 1 back).
  - Each sample counts once, and only if the controller rendered its frame at the current extent, GI block
    and operating point (nominal scale, budget, native extent). `GpuStats::scaleSampleFrames` lists the frames in
    the open window (#96 A28).
  - Averages 8 such frames before deciding.
  - **GI rays go first**: above the budget it coarsens the GI blocks up to 4 before it lowers the scale. At the nominal
    scale it refines them again when the frame plus three times the time of `gi_trace` stays within 0.95 of the
    budget. A pixel gathers the light of many blocks, but its detail comes from the internal extent alone.
  - **The extent of the network** is that of the widest input it is built for, which follows the scale in steps of 1/16: down
    when 4 decisions in a row stay below the next step, up when the whole frame would fit at it as well. A change waits for
    the GPU and starts the network without a history. At 4K and a scale of 0.375 the network takes 2.5 ms instead of 4.3 ms.
  - Holds the time inside [0.9, 1.0] × budget and aims at 0.95 × budget: PI in log-scale units, error
    `½ ln(0.95 · budget / measured)`, gains 0.8 and 0.2.
- **Fit to memory** (`FitMemory`; #278), which the Mirror-0 window uses: the highest scale whose targets fit the `TransientTargets`
  budget, from 0.5 in steps of 1/16 down to 0.375.
  - A frame that runs out of memory has submitted nothing yet; it is declared again at the next scale down.
  - The memory of Open Image Denoise counts in the same budget: a callback that `cmake/oidn3-vulkan.patch` adds reports
    each of its allocations. The network is created while its first frame is recorded; if it does not fit, that
    frame shows its own samples and the next one takes the scale below. What NGX allocates is not counted.
  - A new target extent starts at 0.5 again (#299); at the same extent the scale only falls. With `frameBudgetMs`, the controller above works below it.
  - During a compositor-reported interactive resize the standalone Mirror-0 window renders at half scale (#505).

**Gate T** (`renderer_denoise_test.cpp`): the D-a view, static at frame 32 and per frame in a 60-frame dolly, against
native Converge references.

| Scale | Static, p95 FLIP | Dolly, p95 FLIP |
| :--- | :--- | :--- |
| 1 | 0.026 | 0.048 |
| 0.75 | 0.038 | 0.057 |
| 0.67 | 0.040 | 0.061 |
| 0.5 | 0.054 | 0.074 |

**Controller gate** (`runtime.gpu.perf`): a 2000-frame camera random walk through the A4 room at 1440p, with a budget
of 70 % of the frame time at the nominal scale. At most 6 scale changes per 60 frames, and a p95 frame time ≤ 1.10 ×
budget, but for frames pinned at the lowest scale.

### 7.4 Open Image Denoise 3 (`Upscaler::Oidn`, `rhi/src/oidn.cpp`)

The default, on every GPU: a neural network that denoises and upscales over time, in standard Vulkan compute.
It needs the integer dot product of Vulkan 1.3 and nothing else. Where the driver has cooperative matrices
(`VK_KHR_cooperative_matrix`) that the library knows to be fast, it multiplies with them; the image is the same to the
bit. GPU-Assisted Validation runs without them, because the instrumented kernels give a wrong image
(layer 1.4.363, RADV 26.3.3).

**Library.** [oidn3-vulkan](https://github.com/ZDisket/oidn3-vulkan) (Apache-2.0) at
`3b14ebc78fcdcc1868d96edeb2a87dd73e4e045a`, a Vulkan backend for Intel's Open Image Denoise 3, with the pruned
temporal weights `rtvtdu_col_dsalb_nrm_rgh_z_mvzb_game_i8`. CMake fetches it, checks its SHA-256, applies
`cmake/oidn3-vulkan.patch` and links it statically. The patch lets the extent of the input change from
frame to frame and skips the weights that pruning removed.

**Kernels.** The library compiles its GLSL ahead of time into a C++ source. The kernels that the patch changes are
in `cmake/oidn3-vulkan-kernels.tar.xz`, so that building the engine needs no GLSL compiler. After a change to
the patch, in the patched source tree:

```bash
python3 devices/vulkan/compile_shaders.py   # needs glslangValidator
python3 compare_reference.py --temporal-weights weights/rtvtdu_col_dsalb_nrm_rgh_z_mvzb_game_i8.tza
```

The second command checks the Vulkan backend against the reference. Without the option it compares the
pruned network with the full one, and fails.

**Extents**, for a native image of 3840×2160:

| Step | Share of native | Extent |
| :--- | :--- | :--- |
| Input (`renderScale`) | 0.5; the controller goes down to 0.375 | 1920×1080 to 1440×810 |
| Output of the network, light alone | 2/3, or the input if larger | 2560×1440 |
| Tint and the product of both | 1 | 3840×2160 |

The network itself runs at the extent of the input (§7.3). At the native extent it took four times as long for the same
image of the light alone.

**Steady light** (`network_steady`): the network's result wavers by some percent, and by far more beside glass, metal and
lamps, where it seems to boil. A history of 16 to 48 frames takes that out, longer where the light has wavered more. It
is limited to what the 3×3 pixels around show, ±15 %, and gives way where nearby light has changed by 6 to 18 %,
as a shadow or a lamp does. Both limits grow with the wavering. Four bilinear taps at ±0.625 pixels include the centre
row and column on matte surfaces. Near reflections they stay at ±1.5 pixels to average over a wider area.
- *Wavering or change*: each pixel keeps the mean of the differences from its history, with their sign, and that of their
  sizes. Wavering goes both ways; light that moves stays on one side, and the history shrinks to 2 frames. Size alone
  cannot tell them apart: wider limits without this made shadows trail by twice as many frames. When a directional light
  turns (`glidingLights`), the steady target interpolates from still to glide by the one-sidedness so unlit shade stays
  quiet. Blocker-departure overrides run only on dynamic frames (`!staticScene`), keeping dark-room fog quiet at rest.
- Where the `reactive` mask says that a pixel shows something else, as in waves, the history is 2 frames long.
- Glass, metal and lamps waver for longer on one side, and hardly show shadows. There the sign counts only while the image
  moves, and curved glass protects its specular history under pure camera rotation while yielding to translation parallax,
  glass motion and motion of surfaces seen through the glass.
- At 4K and scale 0.375 in the Bistro at rest, the displayed values vary over 12 frames by 0.19 % on the glasses of a
  table (0.45 % with a fixed history of 16 frames), 0.27 % on the bottles of the bar (0.67 %), 0.28 % around a near
  lamp (0.40 %) and 0.49 % around far ones (0.91 %). The tint helps on rims: at rest its history is twice as long.
- The longer history and the wide limits are for surfaces that shine: those whose light is mostly specular. Elsewhere at most
  8 % of wavering counts, so that shadows on a wall do not trail. Dark stone is rough and reflects much, yet its light is steady:
  it counts as a wall.
- The price is a faint trail of light that moves slowly, some 7 frames (§6.3).

**Inputs** (`network_inputs`, `network_guides`): the frame's light, normal and roughness, both albedos by the tint, reversed
depth, and motion with its change of depth. The network keeps its own history.

**Cost and quality.**

| RX 7900 XT, release, 2027-01-01 | 1440p, A4 room, scale 0.54 | 4K, scale 0.5 |
| :--- | ---: | ---: |
| `network` | 4.1 ms | 4.3 ms; at scale 0.375 2.5 ms |
| `network_inputs`, `network_guides`, `network_output` | 0.33 ms | 0.8 ms |
| `tint_upscale` | 0.2 ms | 0.5 ms |
| `light_ways`, `network_steady` | 0.2 ms | 0.6 ms |

The image gates of §6.3 tell the quality.

**Limits.**
- An output of 4K is reconstructed from an input of 1080p or less. Texture is native; the edges of shadows and
  what reflections show are not.
- Bottles and the surroundings of far lamps still waver, 1.5 to 2.5 times as much as a wall.
- In dense scenes at 4K the scale is at its floor of 0.375 on the RX 7900 XT: Bistro Nights runs at 60 fps there.
- The edges of fast objects are jagged where they uncover something.
- The outline between two surfaces far brighter than white, a lamp before a bright sky, comes out too bright.
- While the camera turns, a few faint spots still come and go on dark glossy wood near lamps.
- A large surface that lights up takes some ten frames to light its surroundings in full (§6.3).

### 7.5 DLSS Ray Reconstruction (`Upscaler::DlssRr`, `rhi/src/dlss.cpp`)

NVIDIA's network through NGX, on NVIDIA GPUs, in place of Open Image Denoise. It is optional: the repository holds no
NVIDIA file, and a build without the SDK has no DLSS.

**Build.** Download the [DLSS SDK](https://github.com/NVIDIA/DLSS), accept its license, and configure
with `-DKAGAMI_NGX_ROOT=<SDK>`. Linux x86-64 only for now. The model library (`nvngx_dlssd`) is loaded at run time
from `KAGAMI_NGX_FEATURE_DIR`, by default the SDK's `rel` directory, and in shipping builds from the
directory of the executable. Packages contain it only on request ([shipping.md](./shipping.md) §7). Whoever ships a
game with it has to follow NVIDIA's license.

**The SDK must suit the driver.** NGX checks the signature of the model library, and a driver rejects
libraries it does not know. Driver 580.82.07 runs 310.4.0. It rejects the signatures of 310.5.3,
310.7.0, 310.9.1 and 310.9.16, and does not run 310.6.0 either. `libnvidia-ngx.so.1` of the driver must be on the
library path.

**Interface.** `CommandList::tryReconstruct()` takes the network and what every one reads; the shared
part of extents and failures is in `upscalers.cpp`. The network gets the lit frame rather than the light
alone, with `diff_albedo`, `spec_albedo`, `normal_roughness` and the matrices of the unjittered camera, and writes the native
extent.
- NGX wants the offset of the image, the negated `jitter` of §7.1.
- NGX clears its output image, which therefore needs the transfer-destination usage.
- It copies the network's weights again whenever the internal extent changes, which dynamic
  resolution does. Its own barriers do not order these copies after those of earlier frames, so `dlss.cpp` does.

**Fallback.** `Renderer::upscalerAvailable()` tells whether the build, GPU and driver have it; menus
and `render_settings` offer it only then. Otherwise `Upscaler::DlssRr` renders with Open Image Denoise. So do
orthographic views and an extent at which it fails, until the extent changes. A frame whose evaluation fails shows its noisy
light.

**Tests** cover it where it is available; `KAGAMI_REQUIRE_DLSS=1` fails a run without it. Hosted CI has no NVIDIA
GPU. Since the engine's own denoiser went (2027-01-01) it has not run on NVIDIA hardware: its earlier results
(gate T 0.020 to 0.032 static on an L4) were measured with the light of ReSTIR.

### 7.6 Input latency (`rhi::Device::waitForInput()`)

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

### 7.7 FSR frame generation (`rhi/src/fsr_frame_generation.cpp`)

AMD's frame generation puts one generated frame before each rendered one. It works with every upscaler
and is off by default. `SwapchainDesc::frameGeneration` asks for it, `SwapchainInfo::frameGeneration`
tells the outcome, and without it the swapchain is an ordinary one. Players find it in the settings of
the diorama, where `Device::frameGenerationAvailable()` holds; the Mirror-0 viewer takes
`--frame-generation`.

**Build.** Get the [FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), accept its
license, and configure a Windows target (MSVC or MinGW-w64) with `-DKAGAMI_FSR_SDK_ROOT=<SDK>`. The
library, `amd_fidelityfx_framegeneration_vk.dll`, is loaded at run time from the directory of the
executable, else from `KAGAMI_FSR_RUNTIME_DIR`, by default the SDK's `signedbin`. Shipping builds look only
next to the executable and in the system directory. Builds with the SDK enable what its shaders use: 8-bit
integers, integer dot products, linear compute derivatives and `robustBufferAccess`. The device needs two
queues that the engine leaves free (`detail::selectPresentQueues()`): one presents, the other signals acquired images.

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
rate rendered. SDR, 1920×1080, the engine's former upscaler, 60 and 30 rendered frames per second. RMSE in 8-bit steps; two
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
- Not reviewed: HDR10, and generation from the output of the network.

**Validation.** No hazard, and nothing from the shaders of the engine. These remain, all outside it:
- `OpImageWrite-08795`, as in §7.7.
- `vkDestroyDevice-05137`: the library leaks one semaphore per image of each swapchain. A minimal
  program without the engine shows the same.
- `presentMode-02839` and messages about extensions, from Wine and gamescope.
- GPU-assisted validation cannot instrument the shaders of the library: RADV crashes on the result.
  The run therefore selected the modules of the engine (`gpuav_select_instrumented_shaders`, with
  `VkValidationFeaturesEXT` in a local change of `pipelines.cpp`).

### 7.8 Native surfaces under sparse light (`NativeSurfaces`, `native.cpp`, `taa`)

Geometry, materials, textures and outlines of every pixel of the output, and plain temporal anti-aliasing. Only the light is
sparse: rays and the network run at `lightScale` (0.5) per axis. This is what a render scale of 1 means with the default network.
Dynamic resolution (§7.3) remains for higher frame rates.

1. The internal frame runs as ever at `lightScale`, up to the network and `network_steady`. The light comes without materials (§6.1).
2. `visbuffer` draws the scene again at the native extent, with a jitter of 8 places. `native_surface` evaluates the
   materials and writes the tint, the vertex normal, the motion and the distance. `native_mirrors` puts what flat mirrors
   show in their place (§5.3). `native_edges` marks the pixels around which a texel of the light belongs to one surface alone.
3. `native_compose` spreads the light within the surfaces: of the 2×2 texels around a pixel, or 4×4 beside an edge, those on
   the same plane with a like normal count. Across an edge, the light of a bright wall drew thin lines on
   whatever stood before it. Then it multiplies by the tint.
4. `taa` accumulates the image over 16 frames, 32 at rest. Its history is rejected where the distance of the frame before does
   not match (`native_distance`), so that nothing trails where a fan blade has uncovered something. In the frame in which a lamp goes
   on or off, one frame of history at most remains.

**Where everything joins the image**

| What | Where | Sharpness |
| :--- | :--- | :--- |
| Emission, the sky, lamps in mirrors, toon key light | In the tint, which both extents compute alike. What only one of them adds darkens or brightens the surface | Native; toon as the internal tint |
| Fog, aerial perspective | Its light in `light_compose`, what it lets through in the native tint | Native edges |
| Flat mirrors | The surface they show replaces them in both extents | Native |
| Curved mirrors, toon surfaces | The internal tint, accumulated by `tint_upscale` | §7.2 |
| Glass, blended surfaces, particles | `glass_image`, `translucent` and `translucent_composite` at the internal extent; the outline of glass is native | §7.2 |
| Bloom, depth of field, motion blur, UI | After `taa` | Native |

**Measured** with `kagami_bench` ([bench.md](./bench.md)) on an RX 7900 XT, 4K, High, 2027-01-02 (`scale 1` / `--scale auto`):

| Test | `scale 1` fps | `scale 1` p95 | `auto` fps | `auto` p95 | | Test | `scale 1` fps | `scale 1` p95 | `auto` fps | `auto` p95 |
| :--- | ---: | ---: | ---: | ---: | :--- | :--- | ---: | ---: | ---: | ---: |
| `bucket` | 36.9 | 29.4 ms | 77.1 | 14.6 ms | | `plants` | 37.8 | 27.5 ms | 78.2 | 13.6 ms |
| `glasses` | 29.3 | 36.5 ms | 49.3 | 21.5 ms | | `lamps` | 32.4 | 33.7 ms | 62.1 | 18.0 ms |
| `mirror` | 29.8 | 36.5 ms | 60.9 | 17.1 ms | | `walk` | 34.9 | 30.9 ms | 64.2 | 18.3 ms |
| `fans` | 38.4 | 27.9 ms | 79.8 | 14.5 ms | | `turn` | 34.1 | 31.5 ms | 61.9 | 17.5 ms |
| `bar` | 30.4 | 35.1 ms | 54.3 | 19.7 ms | | `street` | 33.1 | 33.0 ms | 64.8 | 17.2 ms |
| `door` | 34.7 | 31.0 ms | 59.0 | 18.5 ms | | `morning` | 31.8 | 33.5 ms | 62.3 | 17.1 ms |
| `scooter` | 33.5 | 31.7 ms | 62.6 | 18.4 ms | | | | | | |

It takes 7.06 GiB of device memory (`scale 1`), 6.17 GiB with dynamic resolution (`--scale auto`). In `glasses` the
largest passes are `translucent_quick` 11.05 ms, `network` 4.61 ms, `gi_shade` 3.52 ms, `direct_light` 3.26 ms,
`build_tlas` 1.21 ms and `native_surface` 1.20 ms. Static boiling across all 13 tests stays well below the frozen 0.8
limit (`bucket` 0.08–0.26, `mirror` floor 0.11 / room 0.54, `glasses` front 0.44 / rear 0.43 / table 0.12, `bar`
hanging glasses 0.47, `door` 0.12–0.16, `morning` 0.14); `fans` trail is 2.88 (limit 3.35).

**Limits**
- `Upscaler::Oidn` alone. DLSS Ray Reconstruction at a scale of 1 denoises the native extent (§7.5).
- At `scale 1`, `glasses` (29.3 fps, p95 36.5 ms) and `mirror` (29.8 fps, p95 36.5 ms) sit slightly below 30 fps, and
  5 of 13 shots exceed p95 33.3 ms by 0.2–3.2 ms; `--scale auto` runs all 13 shots at 49.3–79.8 fps (p95 13.6–21.5 ms).
- The light of glossy surfaces has the detail of half the extent: reflections on door handles and metal poles are softer than
  the surface, and fast sideways parallax across curved wine-glass rims can still show fine rim aliasing and reduced
  glint energy.
- Pretrained OIDN 3 still carries open synthetic energy, small-patch GI, moving-light/shadow lag, and static-water /
  turning-mirror gaps tracked in GitHub issues #565 and #567–#570.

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
- at internal resolution, after `light_compose`;
- depth-tested against the opaque Reverse-Z depth, with no depth writes;
- composited premultiplied into the opaque radiance before the network.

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

The network denoises glass with the rest of the frame. What it needs from here:

- *Steady path*: the refracted path goes through every smooth interface at its share, instead of a random branch, up
  to 16 interfaces (`kMaxRefractionInterfaces`). Fewer left dark dots in stacked glasses. Where it ends on a surface
  that the opaque image of the frame shows (`seenInFrame`), the pixel takes the light and the guides of that pixel (§6.2). A
  surface with a mirror's share of specular light has to be seen from about the same direction for that.
- *Glint*: one of the interfaces on that path, picked by the light it sends on, reflects a ray. The mirror chain
  of the first surface likewise goes on through other glass. Both go through every further smooth interface and
  take what it reflects to be as bright as what lies behind.
- *Highlights*: a pixel of curved glass holds many normals (`Surface.normalTurn`), and an exact reflection
  finds a lamp in one frame of hundreds. Curved glass picks stochastically by Fresnel between its primary and interior
  interfaces and merges redundant RIS light selection. From a GGX alpha of 0.02 on, the lamps' reflection is that of the
  rough surface which these normals make up (Tokuyoshi and Kaplanyan 2019), lit by light sampling with 16 candidates.
  The mirror and glint rays then leave lamps out.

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
  - FLIP against the particle-free reference is within the D-c bound.

### 9.5 Caustics rule

Caustics are out of scope in 7a. Since 2026-12-26 directional light over flat mirrors is the exception
(§4.7).

In **both** the real-time path and the reference:
- shadow rays treat transmissive occluders as straight-line attenuators, using transmission,
  `(1 − F)` and Beer–Lambert. The real-time path reads only the factors and textures that this takes
  (`interfaceTransmittance`, 2026-12-30), not normal maps, waves or decals: evaluating the whole material at
  every pane took a quarter of the direct lighting in the Bistro;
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

**As built (M6, part 3: translucency and refraction; noise left to the network since 2027-01-01)**:
- **Routing**: in Temporal and Mean frames, `alphaMode = Blend` and transmissive instances skip the
  VisBuffer buckets. Each becomes one indirect mesh draw over its own task range and draw slot
  (docs/geometry.md §4.1), sorted back to front by the camera distance of its bounds center. Converge frames keep them
  in the VisBuffer, which keeps readbacks the same for every material; the reference traces them itself.
- **Passes**: a Rgba16Float transient target holds premultiplied exposed radiance.
  - `translucent_prepass` draws the refracting (transmissive, not blended) instances front to back
    with the VisBuffer task and mesh stages. It writes their visibility into `translucent_visibility`
    and their depth into `depth`, so it keeps only the nearest refracting surface of each pixel.
  - `translucent_quick`, `translucent_shade` and `translucent_resolve` (compute, §5.2) shade that surface.
    `glassQuickMain` follows the refraction through smooth interfaces to what the opaque image of the frame shows, `glassShadeMain`
    lights the ends that it does not show, and `glassRefractionMain` takes rough or coated glass and the rest.
    `glassReflectionMain` traces the reflections and glints of one pixel per 3×3 block, whose light the pixels of the same glass
    gather. Where these end on a surface they take its light from the radiance cache: with light samples of their own
    they boiled three times as much. `translucentUltraMain` traces every path of every pixel for the Ultra tier.
  - With `NativeSurfaces` every other pixel follows its refraction, in turns, and `glass_fill` gives the rest what their
    neighbours show of the same image.
    Panes mirror lamps as sharply as they show what is behind them, so every pixel traces its own ray for these
    (`mirroredLamps`). A lamp that a second pane behind the first mirrors comes from the block and is softer.
  - `glass_image` adds the finished opaque image where the glass shows it, and the reflections.
  - `translucent` draws blended instances and particles back to front over it with its own
    fragment stage (`ColorBlend::PremultipliedOver`, `reactive` by `ColorBlend::Max`), testing
    the opaque and refracting depth read-only.
  - `translucent_composite` is a compute pass, since blending into Rgba32Float is not mandatory. It
    lays the target over `radiance` before the network.
  - Single-sided transmissive instances cull back faces, so a closed mesh shows its front interface
    and the path traces the back ones. Real-time `depth` therefore includes refracting surfaces, as
    in Converge, where they are in the VisBuffer.
- **Shading**: emission; RIS direct light over 4 candidates with one shadow ray (also at the path's
  terminal hits); the cache plus `vertexIndirect` for the glossy lobes. A mirror base lobe traces
  its exact reflection, which collects emitters by hitting them. Mirror and glossy lobes split at
  the threshold of §4.3 (0.035).
- **Refraction**: `sampleRefraction` takes the first interface, weighted by `1 − F`, since the
  reflection is shaded separately. Deeper rough interfaces use `sampleBsdf` (Fresnel pick, TIR reflects
  with weight 1). Each interface with roughness ≥ `kMirrorRoughness` takes one emitter sample
  (`interfaceDirect`): through the rough refraction lobe where the path leaves a volume, through
  reflection where it meets one from outside. Its shadow ray stops at transmissive surfaces, so
  light through further glass stays the BSDF path's. Each segment adds `mirrorEmission` (emitters
  and environment), power-heuristic weighted against that sample, as in the reference; mirror-smooth
  interfaces, emissive triangles and the thin-walled direction keep weight 1. Thin-walled surfaces
  continue along `−v`. A non-transmissive hit ends the path.
- **Path length**: roulette on the throughput starts at the third rough interface. After the last interface one terminal ray
  skips transmissive instances and shades its hit like any terminal hit. It keeps the light that rough
  interfaces trap by internal reflection, at the cost of the remaining bends, Fresnel terms and
  absorption. Rejected: 4 interfaces plus the terminal ray leaks through total internal reflection (1.5·10⁻³ in the
  TIR gate), and a refraction about the macro normal before that ray reflects totally inside rough spheres.
- **Shadows (§9.5)**: `shadowTransmittance` tests opaque occluders with one any-hit ray. When the frame has
  transmissive instances (`kFrameTransmissive`), it then walks
  up to 4 transmissive hits, applying `baseColor · transmission · (1 − metallic) · (1 − F)` and
  Beer–Lambert on exit, tracing `tlasTransmissive` (§8.3). The opaque ray and the walk share one `TraceRayInline` in
  a single loop: RADV inlines a whole traversal loop at every call site, so two per inlined use cost occupancy.
- **Rejected**: path regularization (NEE behind rough interfaces through a lobe widened by the
  α² crossed) blurred the sun: −11 % at roughness 0.5 in the sun-through-glass gate.
- **Not built yet**: the Medium setting.
- **Gates** (`renderer_translucency_test.cpp`, `renderer_glass_test.cpp`, `renderer_dispersion_test.cpp`):
  - White furnace: glass spheres send out within 1 % of what they take in, sampled by light and by lobe.
  - Beer–Lambert slabs of 1, 2 and 4 cm within 1 %, and nothing passes a prism beyond the critical angle.
  - Light through glass against the reference: direct within 3 %, the sun through rough glass within 5 %.
  - The objects of a glass view keep their energy within 5 %, smooth ones within 15 %. With a still and a moving camera
    the energies agree within 6 %.
  - Bright dots in the reference do not grow in number with the samples.
  - Glass and blended surfaces together: FLIP ≤ 0.065 (measured 0.059), particles ≤ 0.10.
  - Dispersion: FLIP ≤ 0.05 at Ultra (measured 0.034), with less than 0.6 of the error of High.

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
  into `reactive`, which the tint accumulation (§7.2) follows. This fades out up to roughness 0.3, whose wide
  lobe averages the waves. The network sees the turning normals.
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
| Bloom | `FrameDesc::bloom` (0 off; about 0.04 typical). Six levels of Rgba32Float from half resolution down, each the previous halved and rounded up with a 4×4 `[1 3 3 1]` tent; averaged back up on the exact 2× grid, `up_i` being the mean of `down_i` and the smaller levels in `up_{i+1}`, which stays within the range of the format; composited as `lerp(scene, bilinear(up_0), intensity)` into the native radiance. `drt` does that itself where no other pass reads the result (manual exposure, no radiance readback; 2026-12-28): `bloom_composite` took 0.37 ms at 4K, `drt` none more. Each filter keeps the mean, so the composite conserves energy except what the coarsest levels smear past the border (measurable only on images far below 480×270). Storage loads, no sampler: 6 down, 5 up and at most 1 composite pass (`post.cpp`), about 0.16 ms at 1440p (RX 7900 XT, `kagami_mirror0 --perf`) |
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

## 12. Budgets

The frame budget is 8.0 ms at 2560×1440 (A4 scene, High, RX 7900 XT) and 16.7 ms at 3840×2160 in a dense scene.
The controller of §7.3 holds it. With native surfaces (§7.8) the budget is 33.3 ms at 3840×2160. What the stages cost is in §7.4; GPU timestamps report it
(`kagami_mirror0 --perf`), and frame-level gates check it: `apps.mirror0.perf` (A4 frame and memory budget) and
`runtime.gpu.perf` (the §7.3 controller). Both gate every GPU: dynamic resolution holds the frame time, and a GPU that
was measured also has a floor for the A4 render scale (geometry.md §9). Froxel fog takes about 1 ms more.

| A4 room, 1440p, scale 0.54 (RX 7900 XT, 2027-01-01) | p50 |
| :--- | ---: |
| `network` with its inputs and output | 4.4 ms |
| `direct_light` | 0.9 ms |
| `cache_update`, `cache_resolve` | 0.8 ms |
| `gi_*`, `light_compose` | 0.45 ms |
| `build_tlas` | 0.23 ms |
| `drt`, `resolve`, `tint_upscale`, `visbuffer` | 0.6 ms |
| Frame | 7.3 ms |

What was measured and kept out (A4, RX 7900 XT, 2026-12):
- 0 ms each: Wave32 compute (`RADV_PERFTEST=cswave32`), Slang `-O3`, a uniform TLAS index, `[loop]` on light
  candidates.
- Without the secondary specular bounce in GI paths (−0.66 ms) light that metal reflects is lost.
- Cache training at 2 or 3 bounces instead of 4 (−0.27 ms): 3 bounces fail the A4 R-GI FLIP gate.
- One direction of GI rays for a tile of pixels (−0.1 ms): neighbours would share their noise (§6.2).

### 12.1 Quality tiers

Output resolution is native in every tier; the tiers trade per-signal sampling
rates, ray budgets and features. `FrameDesc` keeps each setting as its own field, so tests and
tools can set one alone; `renderer::QualityTier` names the tiers, and an application applies a
tier's choices (`qualityGiBlock`, `kagami_mirror0 --quality`). The §12 budgets and the A4 gate are
defined at High. Every tier passes the same quality gates with the same bounds; a setting whose
gate fails is not offered.

| Setting | Low | Medium | High | Ultra | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| Pixels per indirect ray (§5.2) | 16 | 4 | 4 | 1 | Built (`qualityGiBlock`) |
| Froxel fog grid (§4.5) | 80×45×64 | 80×45×64 | 160×90×64 | 320×180×64 | Built (`qualityFogGrid`); Low uses the Medium grid until fog switch-off is implemented |
| Alpha-blended specular (§9.1) | Cache lookup | Cache lookup | One reflection ray | One reflection ray | High path built; no tier switch |
| Refraction interfaces (§9.2) | 2 | 2 | 8, then a terminal ray | 8, then a terminal ray | High path built; no tier switch |
| Rough transmission paths (§9.2) | 1 | 1 | 1 | 4 | Built (`FrameDesc::ultraTransmission`) |
| Dispersion (§9.2) | — | — | — | 3 paths | Built (`FrameDesc::ultraTransmission`) |
| Subsurface scattering (§14) | Lambert | Lambert | On | On | Built (`FrameDesc::subsurface`) |
| Lens flare (§10) | — | — | Up to 4 ghosts | Up to 4 ghosts | High path built (#89); no tier switch |

The indirect rays, the fog grid, rough transmission, dispersion and subsurface scattering follow the tier (`kagami_mirror0 --quality`). The other rows record the targets their sections set
and become switches when their Medium or Ultra paths are built; where a section names only
Medium, Low takes the Medium value.

## 13. Running the Tests

**Running renderer tests** (the labels include the renderer and runtime groups):
`ctest --preset dev -L '^gpu-smoke$' --output-on-failure` selects depth/visibility readback and a cooked-room frame smoke test;
`ctest --preset dev -L '^gpu-quality$' --output-on-failure` selects the remaining cases, including
reference lighting, IES/gobo and the image gates. Smoke runs under Sync and GPU-AV, quality under Sync only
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
  - The result replaces the diffuse signal of the pixel, so whatever direct light and GI added through the
    Lambert lobe is discarded. The specular signal stays.
  - Cost: about two rays per pixel. With 2 probes it was 0.87 ms at 1080p with every pixel
    subsurface (RX 7900 XT; `gi_trace` 1.22 ms on the same frame). On the A4 scene (`kagami_mirror0
    --perf`, 720p internal) the pass takes 0.075 ms with 1 probe against 0.115 ms with 2.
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
1920 × 1080; the Temporal capture uses the network at half of the native width and height. Scenes with transmissive materials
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
  capture's p50 reads 0.991 of the Converge reference.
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
- blotches, texture blur;
- HDR clipping, tone-mapping hue shifts.

Any defect fails the milestone. The transcript and verdicts are recorded in the roadmap outcome.

**Known limitations**:
- What the network leaves in still images: soft blotches in dim indirect light, §6.3.
- Rays that left a ray hit on a large triangle could meet it again on NVIDIA: a mirror showed the 1 km
  floor of the outdoor views with 88 % of its sunlight, in stripes. Such rays start past the
  rounding of the triangle's vertices (`offsetRayOrigin`, 2026-12-26).
- HDR presets: offscreen capture is SDR only, so the HDR DRT presets are checked by the §10 tests
  but not by the VLM gate. Physical HDR sign-off is in Phase 11.

## 16. Risks

| Risk | Mitigation |
| :--- | :--- |
| Rays and cache training exceed the budget | The controller coarsens the GI blocks, then lowers the render scale (§7.3) |
| Cache leaks at thin walls | Normal-keyed cells, front-face lookups, one GI ray per pixel with no reuse, and the R-GI wall check |
| Reprojection under large-world rebasing | `prevOriginDelta` everywhere (§7.1), and a 100 km gallery variant of view 12 |
| RDNA 2 cost of non-opaque traversal | Only masked and SSS-probe rays enter non-opaque loops; measured in M6 |
| The network blurs or invents detail | Its input keeps the materials out (§7.2); the gates of §6.3 compare with the reference |

## 17. Owner Decisions (2026-12-09)

- **Q1 — bias**: accepted in Temporal mode, bounded by the R-DI and R-GI gates; Converge stays unbiased. The reuse of
  samples that it was about went with the engine's own denoiser (2027-01-01).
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
