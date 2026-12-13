# RFC 0003 — Stylized Lighting on the Ray-Traced Path

Status: Accepted (D1–D4 as recommended, 2026-12-13) · After Phase 7a M8
([rendering.md](../rendering.md) §10–§11)

The owner asked whether a ray-traced engine can carry a strong art style, anime (cel-shaded)
looks in particular, and how Kagami would do it. This RFC answers that question and sets a staged
plan; the owner accepted the recommended decisions of §6. Nothing here changes code, schema or
gates yet. A read-only review (GPT-6.3 Astra, 2026-12-13) checked the first draft against the code; its
findings are folded in and listed in §7.

The short answer is yes. Arnold ships a toon shader and RenderMan ships Stylized Looks, both on
path tracing. A stylized look remaps ray-traced lighting rather than replacing it: visibility,
shadows, reflections and GI stay ray traced (Charter §10.1). The remap must not leak into the
physical reference path or the unbiased verification exit of Charter §10.4.

## 1. Where a look comes from

| Layer | Examples | Physical consistency | Kagami status |
| :--- | :--- | :--- | :--- |
| L1 Content | Light placement, color temperature, IES, gobos, area sizes, fog, emissives | Kept | Available |
| L2 Development | Exposure, DRT, grading (CDL, 3D LUT), bloom, flare, DoF, motion blur | Kept (image space, Charter §10.1 b) | Bloom, flare, DoF, motion blur done in M8; DRT presets and looks wait on #80 |
| L3 Art-directed lights | Light linking, shadow-caster exclusion, per-light multipliers | Bent, reproducible in the reference | Not started |
| L4 Non-photorealistic shading | Cel ramps, tinted shadows, outlines, stylized highlights | Departs from physics | Not started |

L1 and L2 already separate one game's look from another's. Anime looks need L3 and L4.

## 2. Anime look: elements and their ray-traced counterparts

| Element | Raster practice | Proposed here |
| :--- | :--- | :--- |
| Two- or three-tone cel shading | Ramp on N·L in the forward shader | Ramp on the denoised diffuse lighting (§3.2); shadows stay ray traced |
| Tinted shadows | Ramp texture | Ramp carries a shade color (MToon's `shadeColorFactor`) |
| Clean faces | Edited normals, SDF face-shadow maps | Art normal for shading; caster exclusion (§3.4.2), a separate design |
| Outlines | Inverted hull | Post pass from the VisBuffer (§3.3) |
| Hair highlight ring, rim light | Extra textures or passes | Rim term in the toon remap (MToon `rim*`); rim lights through light linking |
| Painterly background | Hand-painted textures | Unchanged physical path; RT backgrounds with toon characters is a strength of this design |

## 3. Proposed design

### 3.1 Toon material flag and data

The lighting pipelines are not per material class: `renderer_impl.hpp` holds `base` and
`extended` lighting variants plus a few glass specializations, and `scene.cpp` picks one family
for the whole TLAS. A toon look therefore does **not** add a pipeline family. It adds:

- a `kMaterialToon` flag and an index into a toon parameter table, both through the generated
  ABI (Charter §19.2);
- toon parameters: shade color, shading shift and toony factor (band position and width), rim
  color, rim power and lift, `indirectWeight` (0..1), outline width and color. These follow the
  [VRMC_materials_mtoon 1.0](https://github.com/vrm-c/vrm-specification/blob/master/specification/VRMC_materials_mtoon-1.0/README.md)
  vocabulary, so the cooker can import an MToon subset; Kagami does not promise MToon's full
  runtime semantics.

Scope of the first version: **primary-view opaque surfaces only**. Reflections, refraction and
indirect hits keep the physical material, so a toon character seen in a mirror is physically
shaded. That difference is a stated limitation, not undefined behavior.

Source (**D1**): a manifest-side material override keyed by a stable material GUID (recommended),
plus an optional MToon import in the cooker. No private glTF extension.

### 3.2 The remap

**Input.** The diffuse signal is pre-exposed, demodulated RGB radiance (`signals.slang`), shaped by
light intensity, color, distance and every light at once. It is not N·L. The remap reads a scalar:

    l = Y(diffuse / exposure) / keyReference

with Y the Rec.2020 luminance and `keyReference` a per-scene (or per-material) luminance that
maps to the band center. The output keeps the lit chroma, multiplies by the albedo as remodulation
does today, and blends toward the shade color below the band:

    toon = lerp(shadeColor · albedo, diffuse · albedo, smoothstep(shift − w, shift + w, l))

with toon colors converted Rec.709 → Rec.2020 like other material colors. Because `l` depends on
light intensity, the band moves when lights dim; a band fixed to geometry needs the analytic key
light (option C below).

**Where.** Temporal frames remap in `denoise_filter.slang` after stabilization, at the existing
`remodulate` call. The verification paths must stay unbiased: `accumulate.slang` remodulates
*before* averaging, and `E[ramp(X)] ≠ ramp(E[X])`, so ramping there is wrong. Mean frames
accumulate the unramped components and apply the remap where they are composed
(`spatial.slang`); Converge keeps the physical reference untouched.

**Direct versus indirect.** The diffuse signal holds DI and GI together. Options (**D2**):

- **(A) Remap the sum.** No new memory. GI gradients get banded as well.
- **(A′) Weight GI at write time.** For toon pixels, multiply GI by `indirectWeight` where it is
  written (`gi_trace.slang` misses, `gi_reuse.slang` full and sparse paths), then remap the sum.
  Cheap and keeps one denoised signal; what is left of GI is still banded.
- **(B) Split direct diffuse into its own signal.** Split at the DI write (`di_reuse.slang`),
  never by subtraction. The full denoiser state for one more RGB signal is large: input, double-
  buffered slow and stable histories, two à-trous scratch targets, fast and moments, about
  **197 MiB at 1440p and 443 MiB at 4K** before aliasing (Rgba16Float is 28.1 / 63.3 MiB per
  target). `DenoiseTemporalParams` is at 120 of 128 push-constant bytes, so the ABI needs a new
  layout. A material mask does not save allocated memory, and filtering across the mask mixes
  signals, so it needs validity masks and neighbor rejection.
- **(C) Analytic key light.** For one directional key light, evaluate the ramp on N·L times a
  denoised single-channel visibility, and exclude that light from ordinary DI so it is not counted
  twice. Bands follow geometry, not intensity. Costs a key-light visibility ray and signal.

Recommendation after review: start with **A** to validate the look and its stability, measure
**A′** and **C** against it, and treat **B** as a later option only after RFC 0002's denoiser work
fixes the budget. A shading flag alone (A, A′) costs nothing when no toon material is on screen.

**Stability.** A hard band on a noisy input flickers at the terminator. The remap reads the
stabilized signal; the band width `w` has a floor derived from the local signal noise, and the
terminator gates of §3.5 decide whether that suffices. TAAU is not assumed to fix it.

### 3.3 Outlines

A native-resolution pass after TAAU and before DoF (`frame.cpp` order). The VisBuffer is internal
and jittered, so the instance-id lookup that the debug view uses does not give a stable edge.
The pass needs:

- edge reconstruction from instance-id, normal and depth discontinuities, de-jittered (with the
  frame's jitter) and resolved to native-pixel coverage;
- a width in native pixels with a stated minimum of one internal pixel, and a dilation radius
  that grows with the width rather than a fixed 3×3;
- an occlusion rule for translucency: translucent composition is already done at that point, so
  outlines either stop at translucent fronts (by depth) or are drawn before composition;
- for HD-2D sprites, the flipbook reset masks and shadow proxies of Charter §14.2 still apply.

### 3.4 Art-directed lights (L3)

#### 3.4.1 Light linking (**D3**)

Per light, an include or exclude set over receiver groups. Filtering candidate generation alone is
wrong: ReSTIR DI re-evaluates the target function on the current, temporal and spatial receivers,
and its packed receivers carry no link identity, so neighbors re-introduce forbidden lights; BSDF
candidates and `reference_pt`'s BSDF-hit path also reach the light. The design therefore defines
one eligibility predicate `eligible(receiver group, light)` and applies it to candidate weights,
target functions, temporal and spatial reuse (rejecting reuse across link groups, or storing the
group in history), final shading and the reference's MIS. A first version keeps the global
proposal PDFs and zeroes ineligible contributions. Linking affects direct light only; bounce light
may carry a linked-off light's color (recommended). A link change invalidates DI history for the
affected groups.

#### 3.4.2 Shadow-caster exclusion (separate design)

"A character does not shadow its own face from light X" cannot be one TLAS mask bit. Masks are
already used for opaque, transmissive and alpha-blend routing (`scene.cpp`), and the Vulkan test
is `(instanceMask & rayMask) != 0`, an inclusion test: an instance that keeps its opaque bit is
still hit. Eight bits also cannot express arbitrary caster relations. Options: a small set of
mutually exclusive caster groups on spare mask bits (fast path), or a query variant that rejects
candidate hits by caster id (general path). Primary, GI and reflection queries keep their
visibility; the reference implements the same rule. This is its own RFC section when S4 starts.

#### 3.4.3 Per-light multipliers

Diffuse, specular and indirect scales per light, applied where the light's contribution is
accumulated in DI and when a GI path hits the light, and in the reference.

### 3.5 Gates

Each stage ships its gates. Physical scenes (no toon material, no L3 control) keep every existing
gate and golden unchanged; byte-identity is required only where output is deterministic. Toon
gates fix the scene, exposure, seeds, warm-up frames, sample counts and a toon region of interest,
and are measured before and after the denoiser and after TAAU, reusing the protocols of
`rendering.md` (R-DI, D-a/D-b, T):

1. **Unbiased exit**: Mean with the remap applied to accumulated components agrees with
   Temporal within a FLIP bound set at S1; Converge stays physical.
2. **Terminator**: a static toon sphere at a critical light level does not flicker (band toggles
   per pixel over N frames ≤ a bound); under a moving sun, the band edge tracks an analytic or
   high-sample edge with p95 position residual and lag bounds, and no repeated crossings.
3. **Exposure**: an exposure sweep does not move the band in scene space; SDR and HDR10 DRT
   outputs keep the bands distinguishable.
4. **No bleed**: with `indirectWeight` 0, a white toon object beside a saturated wall keeps the
   chroma of its linear diffuse within a bound (specular excluded).
5. **Outlines**: width error under a TAAU scale sweep, diagonal lines, thin hair, camera motion
   and disocclusion; no outline drawn through translucency.
6. **Light linking**: Converge and the real-time DI agree (R-DI statistics with the denoiser and
   TAAU off), including at link-group borders and after a link change.

## 4. Plan

| Stage | Content | Depends on | Size |
| :--- | :--- | :--- | :--- |
| S0 | DRT presets and looks (CDL + 3D LUT before the DRT) | #80 | Small; already planned in §10.3 |
| S1 | Toon flag and parameters (manifest override, MToon import), remap option A in Temporal and Mean, test character (§4.1), gates 1–3 | D1 | Medium |
| S2 | Measure A′ and C against A; adopt one; gate 4 | S1, D2 | Medium |
| S3 | Outline pass, gate 5 | S1 | Small–medium |
| S4 | Light linking and per-light multipliers in both paths, gate 6; caster exclusion designed separately | D3 | Medium–large |
| S5 | Sample scene (toon character on a physical background), docs | S1–S4 | Small |

Option B is not scheduled; it is reconsidered after RFC 0002's denoiser restructuring.

### 4.1 Test character

Toon gates and the S5 scene use VRoid Project's sample avatars, released by pixiv under CC0-1.0
([VRoid FAQ](https://vroid.pixiv.help/hc/en-us/articles/4402614652569), "CC0 license models":
AvatarSample_D–G, base and hair samples). The files come from the old-beta exports mirrored on
[OpenGameArt](https://opengameart.org/content/vroid-studio-cc0-models) (VRM 0.x, `VRM/MToon`
materials, `KHR_materials_unlit` fallback). Their embedded `meta` uses VRoid Hub's
all-permissions license URL (redistribution, modification and commercial use allowed, no credit
required); the FAQ's CC0 statement is the license of record.

| Model | File SHA-256 (`.vrm`) | Size | Triangles | Materials |
| :--- | :--- | :--- | :--- | :--- |
| AvatarSample_E (primary) | `aea824cc43a95dd022a57d460ed901534a45fc2ac195f26ffc4d0d5beb0d7911` | 17.9 MB | 26 706 | 16 |
| AvatarSample_D (second) | `9adf1b44e959d2688d62c2dd558e74315d6aa40e3bf8d281390b7a85dc0df9b7` | 16.9 MB | 34 395 | 17 |

Both exceed the 5 MB in-tree limit, so, like the Mirror-0 glTF samples, they are not committed:
`cmake/KagamiDependencies.cmake` fetches them by SHA-256 into `build/<preset>/_deps/`, and
`assets/LICENSES.md` records the source. The first version renders the bind pose (skinning is
Phase 9a); morph targets are ignored. The cooker reads VRM 0.x `materialProperties` for the MToon
subset of §3.1, which also exercises the D1 import path.

## 5. Cost

All numbers here are hypotheses to measure, not commitments. The 1440p baseline spends 2.652 ms in
the temporal pass and three à-trous iterations (RFC 0002 §3.1); a +15–25 % denoiser load for
option B would add about 0.40–0.66 ms there alone, and native 4K has 701.4 MiB of transient
headroom left (RFC 0002 §3.3), less than B's 443 MiB plus its scratch. Outlines are guessed at
0.1–0.2 ms at 1440p. Each stage measures no toon, a few characters and a full-screen toon at
1080p, 1440p and 4K (median, p95, per pass, peak memory). With no toon material on screen, no
resource is allocated and no pass is dispatched.

## 6. Decisions (accepted 2026-12-13)

- **D1**: toon material source is a manifest override plus an optional MToon import; no Kagami
  glTF extension.
- **D2**: remap input starts with A; A′ or C is picked by measurement in S2; B is deferred.
- **D3**: light linking affects direct light only, bounce light is unaffected; caster exclusion
  gets a separate design.
- **D4**: a Charter note under §10.1 stating that art-directed remaps of ray-traced lighting are
  allowed, provided they do not replace RT visibility, do not enter the physical reference path,
  and keep the unbiased verification exit of §10.4. No relaxation of §10.1 itself.
- **Priority**: S0 follows #80 at once; S1–S5 after M8, and in any case behind RFC 0002's
  native-performance work where they compete for the denoiser.

## 7. Review record (2026-12-13)

Read-only review of the first draft against the code; claims spot-checked by the maintainer
(`accumulate.slang` order, `scene.cpp` mask routing, `reference_pt.slang` mask `0xFF`,
`renderer_impl.hpp` pipeline families, target sizes). Changes made:

- Blockers: the Mean path ramped after averaging (§3.2 now remaps accumulated components); a TLAS
  mask bit cannot exclude a caster (§3.4.2); light linking must cover ReSTIR reuse, BSDF
  candidates and the reference's MIS (§3.4.1).
- Important: option B's memory was understated (28.1 MiB per 1440p target, not 15; full denoiser
  state about 197 / 443 MiB) and its ABI did not fit; the ramp input is not N·L and needed an
  exposure and color contract; there is no per-material lighting pipeline class; outlines needed
  a de-jittered edge, coverage and translucency rule; costs are hypotheses; gates need a
  reproducible protocol per stage.
- Minor: MToon exists as an ecosystem toon material for glTF/VRM; option C has no ready
  visibility signal.
