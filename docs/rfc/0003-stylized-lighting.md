# RFC 0003 — Stylized Lighting on the Ray-Traced Path

Status: Accepted, revised 2026-12-13 (D2 changed after the reference study, §7) · S1, S2, S2b, S5 and S7
implemented 2026-12-23 ([rendering.md §4.6](../rendering.md#46-key-light-of-toon-surfaces))

> Since 2027-01-01 a network denoises and upscales in one step (rendering.md §7.4). Where this RFC says ReSTIR, denoiser
> or TAAU, read direct light (§4.2 there) and the network. Toon shading still runs before it.

The owner asked whether a ray-traced engine can carry a strong art style, anime (cel-shaded)
looks in particular, and how Kagami would do it. This RFC answers that question and sets a staged
plan. A read-only review (GPT-6.3 Astra,
2026-12-13) checked the first draft against the code; a study of a production anime pipeline
(§2) then replaced the first draft's central mechanism. Both are recorded in §7.

The short answer is yes. Arnold ships a toon shader and RenderMan ships Stylized Looks, both on
path tracing. Ray tracing even removes the hardest raster problems of anime rendering: character
self-shadowing and contact shadows need no shadow maps, bias or cascades. A stylized look changes
how lighting is *shaded*, not how it is *transported*: visibility, shadows, reflections and GI stay
ray traced (Charter §10.1). Stylized shading must not leak into the physical reference path or the
unbiased verification exit of Charter §10.4.

## 1. Scope and boundary

Kagami is an engine, not a game. It ships **mechanisms and contracts**; a game ships the **look**
(ramps, SDFs, LUTs, parameters and, later, its own shading functions). Concretely:

- **Engine core** (cannot be a plug-in, because it lives inside ray tracing and denoising): the
  key-light visibility signal, light groups and linking inside ReSTIR, the character ambient
  probe, per-instance reference frames, VisBuffer ids for post passes.
- **Shading-model slot**: a closed, engine-compiled set of toon shading models behind one input
  contract (§3.2). The set is extended by adding a Slang module to the engine build, not at
  runtime (Charter: one shader language, no runtime material graphs).
- **Reference look**: one complete look implemented in the engine (§3.3), so the contract has real
  users and gates. It is not a promise to reproduce any particular game.

| Layer | Examples | Physical consistency | Kagami status |
| :--- | :--- | :--- | :--- |
| L1 Content | Light placement, color temperature, IES, area sizes, fog, emissives | Kept | Available |
| L2 Development | Exposure, DRT, grading (CDL, 3D LUT), bloom, flare, DoF, motion blur | Kept (image space, Charter §10.1 b) | Bloom, flare, DoF, motion blur done; DRT presets and looks wait on #80 |
| L3 Art-directed lights | Light linking, per-light response types and multipliers | Bent, reproducible in the reference | Not started |
| L4 Non-photorealistic shading | Ramps, SDF face shadows, skin LUTs, hair lobes, outlines, rims | Departs from physics | Not started |

## 2. What a production anime pipeline needs

The reference study is a public course that rebuilds a current production anime character
pipeline (an Endfield-style renderer) element by element and compares it side by side with a full
implementation; a second write-up covers its anti-aliasing. The findings that shape this RFC:

| Element | How it is computed | Inputs it needs |
| :--- | :--- | :--- |
| Cel diffuse | Half-Lambert `u = N·L·0.5 + 0.5` looks up a 256×1 ramp; ramp alpha sets the hard edge, ramp RGB tints near it; `lit = min(painted shadow, ramp alpha, shadow)` | **Analytic key-light direction**, a visibility term, painted-shadow mask |
| Shadow color | Same hue, higher saturation, lower value (not a gray multiply); two dark levels | Base color, parameters |
| Skin | Shadow color from a 3D color LUT | LUT texture |
| Face | SDF threshold against the light direction *in the head frame*; mirrored for the other side; mask blends to Half-Lambert at ears and neck | **Head basis** (right, forward, up), SDF, mask |
| Hair | Dual Kajiya-Kay lobes on a shifted tangent, highlight height driven by the light rather than the camera | Tangent, head basis |
| Cloth specular | GGX with a specular ramp, metal removes diffuse | Metallic, roughness |
| Character lights | About 10 lights that affect only the character; two response types: *fill* `lerp(dark·0.5, bright, saturate(N·L))` and *rim* (edge term toward the light's screen direction) | **Light linking**, a per-light response type |
| Self-shadow | A character-only shadow map (bangs on the forehead, arms on the body); the face takes only a weakened external shadow | Character-only visibility |
| Ambient | L1 spherical harmonics with the vertical normal component flattened, so ambient varies only horizontally | **A per-character ambient probe** |
| Depth rim | Post pass: step along the light's screen direction, lit edge where the depth behind is 10–20 cm farther; character pixels only | Depth, character mask |
| Outlines | Inverted hull with smoothed normals | Mesh data (raster) |
| Main-light saturation | Brighter parts pushed up to +25 % saturation | — |
| Stability | Ramp edges box-filtered by the pixel footprint; lobes widened by footprint variance; rim sampled at four points | Screen-space derivatives |

Three consequences for Kagami:

1. **The look is driven by an analytic key light, not by total incoming radiance.** Every term
   above needs a light *direction*. The first draft's remap of denoised diffuse radiance has no
   direction, cannot drive a face SDF or hair lobes, and moves its band when lights dim. It is
   dropped as the main mechanism.
2. **Shading differs per surface type** (cloth, skin, face, hair, eyes). A single ramp-on-diffuse
   knob cannot express it; a small set of shading models can.
3. **Ray tracing replaces the weakest raster pieces**: the character-only shadow map becomes a
   shadow ray, and the hand-tuned SH becomes a ray-traced probe. The rest maps one to one.

## 3. Design

### 3.1 Toon materials

The lighting pipelines are not per material class (`renderer_impl.hpp` holds `base` and
`extended` variants plus glass specializations, chosen once per TLAS), so toon adds no pipeline
family. It adds a `kMaterialToon` flag, a shading-model id and an index into a toon parameter
table, through the generated ABI (Charter §19.2). Toon textures (ramps, SDF, LUTs, masks) are
ordinary bindless textures referenced from the table.

Source (**D1**): a manifest-side material override keyed by a stable material GUID, plus an
optional import of the
[VRMC_materials_mtoon 1.0](https://github.com/vrm-c/vrm-specification/blob/master/specification/VRMC_materials_mtoon-1.0/README.md)
subset into the generic model. No private glTF extension.

*Data side (2026-12-13):* the override sits in the model's own meta and is keyed by the glTF
material name, which must be unique among the model's materials; a derived material GUID is
added only when something outside the model needs to reference a material. The format is in
[data_model.md §4](../data_model.md#4-cooker-toolscooker-and-manifest).

Scope of the first version: **primary-view opaque surfaces**. Reflections, refraction and indirect
hits keep the physical material, so a toon character seen in a mirror is physically shaded; this is
a stated limitation.

### 3.2 Toon resolve and its input contract

A compute pass after the denoiser composes toon pixels; physical pixels pass through untouched,
and with no toon pixel on screen the pass is not dispatched. It replaces the physical
remodulation for toon pixels with a shading-model function `shade(ToonInputs) -> radiance` whose
inputs are fixed:

| Input | Source | New in the engine |
| :--- | :--- | :--- |
| Surface: position, shading and geometric normal, tangent, UV, base color | VisBuffer reconstruction (as the lighting passes do) | No |
| Material: model id, parameter block, toon textures | Toon parameter table | Yes (§3.1) |
| Instance frame: head (or root) right, forward, up | Runtime: a node of the instance designated as its frame; written per instance per frame | Yes |
| Key light: direction, color, intensity | One directional or punctual light marked as the toon key per light group | Yes (§3.4) |
| Key visibility: 0..1, denoised | One shadow ray toward the key light per toon pixel, denoised as a single channel | Yes |
| Group lights: position, color, range, cone, response type (fill, rim, physical) | Light linking (§3.4) | Yes |
| Ambient: L1 SH (12 floats) | Character ambient probe (§3.5) | Yes |
| Specular environment | The existing ray-traced specular signal for that pixel | No |
| Footprint: screen-space derivatives of `u` and of normals | Ray-cone or VisBuffer differentials | Partly |

Rules:

- **Key-light energy is not counted twice.** The key light is excluded from ReSTIR DI for pixels
  in its toon group; it is shaded only by the toon model. Non-toon pixels see it as an ordinary
  light.
- **Indirect diffuse of toon pixels** is replaced by the ambient probe term; the per-pixel GI
  signal is not used for them (it is still traced, because neighbors and the cache need it).
- **Verification paths**: Mean accumulates the unmodified inputs and runs the same `shade` at
  composition; Converge stays physical. Because `shade` is non-linear, Mean's toon output is
  compared with Temporal's, not with Converge.
- **Stability** is part of the contract: models filter ramp lookups by the pixel footprint and
  widen lobes by footprint variance; the resolve reads denoised visibility, never a raw ray.

The model set is a Slang `switch` over the model id, compiled with the engine. Adding a model means
adding a module that implements `shade` against the same inputs.

*As built in S1 (2026-12-23):* the resolve runs before the denoiser, not after it. It adds only the
key-light term, to the emission signal, so every composition path (baseline denoiser, ray
reconstruction, Mean) carries it without a toon branch. All other light keeps the physical
remodulation until S3 (group lights) and S4 (ambient probe) replace those terms. The model id and
its `switch` arrive with the second model in S2. The key light is a per-light flag until S3 adds
groups.

*As built in S2 (2026-12-23):* the instance frame is the instance's own axes, read from its
transform; no node is designated yet. The cooker flattens a model's nodes into its parts, so until
skinning exists no part of an instance turns by itself, and at rest the head's frame is that of the
model. Phase 9a replaces it with the head bone's transform relative to its bind pose, behind the same
shader function (`toonFrame`). The Hair model takes its strands from vertex tangents, which few
character files carry; the cooker derives missing ones from the texture coordinates.

*As built in Phase 9a (2026-12-23):* the model's meta names the head joint (`"head"`), and the frame
is the instance's turned by that joint against its bind pose ([animation.md §3](../animation.md#3-cooked-data)).

### 3.3 Reference shading models

Implemented in order; each is a real user of the contract.

1. **Generic** (also the MToon import target): Half-Lambert ramp with shading shift and toony
   factor, shade color, rim, painted-shadow mask, Half-Lambert fill response for group lights.
2. **Face**: SDF threshold in the instance frame, mirroring, mask blend to Generic, weakened
   external shadow (key visibility blended toward 1 by a parameter).
3. **Hair**: Generic diffuse plus dual Kajiya-Kay lobes on a shifted tangent, footprint-widened.
4. **Skin**: Generic with a 3D-LUT shadow color.

Cloth specular (GGX with a ramp) and main-light saturation are parameters of Generic.

*As built in S2b (2026-12-23):* the specular term is the material's own BSDF, evaluated towards the
key light, for Generic and Face. The ramp is a hardness of the highlight's edge, 0 by default, not a
texture. Main-light saturation is still open.

**Brows and lashes through the hair** (S7, added 2026-12-23): anime characters show them faintly
through the bangs. Raster engines do this with stencil-ordered overlays. The first draft excluded it
for that reason, but a ray-traced frame needs no draw order: from a Hair pixel, a ray continues away
from the camera and looks for a surface marked as see-through-hair on the same instance within a few
centimeters.

*As built in S7 (2026-12-23):* the found surface becomes a pigment on the hair, so nothing is
shaded or denoised twice, and the hair's motion and depth stay. The rays look for marked instances
on a TLAS mask bit of their own, and a second one tests for blockers other than hair where the first
hits. "The same instance" became a reach of 0.1 m, because a character has many instances.

### 3.4 Light groups and linking (**D3**)

Lights get an optional group set and a response type (physical, toon key, fill, rim). Receivers
(instances) get a group. One predicate `eligible(receiverGroup, light)` is applied everywhere a
light reaches a receiver: ReSTIR DI candidate weights, target functions, temporal and spatial reuse
(reuse across groups is rejected, or the group is stored in history), BSDF candidates, final
shading, and the reference path tracer's MIS. A first version keeps the global proposal PDFs and
zeroes ineligible contributions. Linking affects direct light only; bounce light may carry a
linked-off light's color. A link change invalidates DI history for the affected groups.

Fill and rim responses are toon-only: they are evaluated in `shade` for toon receivers (few
lights, no shadow rays by default) and never enter ReSTIR. Per-light diffuse, specular and indirect
multipliers apply to physical responses in DI, in GI hits of the light, and in the reference.

**Caster exclusion** ("the hat does not shadow the face from the key light") is a separate design.
TLAS masks cannot express it: masks already route opaque, transmissive and alpha-blend geometry
(`scene.cpp`), and `(instanceMask & rayMask) != 0` is an inclusion test. The toon key-light ray is
the only ray that needs it first, so the likely form is a caster-group test in that ray's any-hit
or candidate loop.

### 3.5 Character ambient probe

Per toon instance (or per group), trace 64–256 rays from a point inside the bounding box per frame,
end them in the radiance cache, project to L1 SH and blend temporally. This is an RT-updated
world-space cache (Charter §10.1 a). The flattening of the vertical normal component is a
shading-model parameter, not a probe property.

### 3.6 Screen-space passes

Native-resolution passes after TAAU and before DoF (`frame.cpp` order), restricted to toon pixels
by the VisBuffer instance id and material flag (no stencil needed):

- **Depth rim**: step along the key light's screen direction, lit edge where the depth behind is
  10–20 cm farther, four-tap blend; replaces the N·V rim as the main rim.
- **Outlines**: inverted hulls are raster geometry and do not exist here. Outlines come from
  instance-id, normal and depth discontinuities, de-jittered with the frame's jitter and resolved
  to native-pixel coverage; width in native pixels with a minimum of one internal pixel; the
  dilation radius grows with the width. Outlines stop at translucent fronts by depth. HD-2D sprite
  rules of Charter §14.2 still apply.

*As built in S5 (2026-12-23):* there is no pass of its own. `toon_shade` finds both lines at the
internal resolution, before the denoiser's compose, and puts them on the nearer surface, inside its
silhouette. The surface's motion and depth are then the line's, so TAAU, motion blur, depth of field, fog
and translucent fronts need no extra rule, and there is nothing to de-jitter. Outlines come from depth
alone: instance ids and normals would draw a line around every part of a character. Creases, and
a minimum width of one internal pixel, are left out. Widths are in pixels of a 1080-line image. The
rim is an addition to the N·V rim, which stays for the MToon import.

### 3.7 Gates

Physical scenes (no toon material, no group lights) keep every existing gate and golden unchanged;
byte-identity where output is deterministic. Toon gates use procedural scenes (spheres, a
head-shaped proxy with an analytic SDF, planes), fixed seeds, warm-up and sample counts, measured
before and after the denoiser and after TAAU, reusing the protocols of `rendering.md` (R-DI,
D-a/D-b, T):

1. **Model correctness**: with visibility forced to 1 and no ambient, `shade` matches a CPU
   evaluation of the same model per pixel (Generic, Face with a mirrored light, Hair).
2. **Key visibility**: the denoised key visibility agrees with a converged per-pixel reference
   within a bound; shadow edges from a thin occluder stay put under camera motion.
3. **Terminator stability**: a static toon sphere with the key light at the band shows ≤ N band
   toggles per pixel over M frames; under a moving light the edge tracks the analytic edge with
   bounded p95 residual and lag.
4. **Energy bookkeeping**: with toon materials but the ramp `saturate(N·L)` (`shadingToony` 0.5,
   `shadingShift` −0.5) and a black shade color, a toon sphere matches the physical sphere lit by
   the key light alone within a bound (no double count), and still does with other lights added.
5. **Exposure**: an exposure sweep does not move the band in scene space.
6. **Light linking**: Converge and real-time DI agree (R-DI statistics, denoiser and TAAU off),
   including at group borders and after a link change.
7. **Screen-space passes**: outline width error under a TAAU scale sweep, thin lines, motion and
   disocclusion; no outline through translucency; rim only on outer silhouettes.

## 4. Plan

| Stage | Content | Depends on | Size |
| :--- | :--- | :--- | :--- |
| S0 | DRT presets and looks (CDL + 3D LUT before the DRT) | #80 | Small; already planned in §10.3 |
| S1 (done) | Toon flag, parameter table, manifest override; toon key light, key-visibility signal and its denoise; toon resolve with the Generic model; Mean path; gates 1–5 | D1 | Medium–large |
| S2 (done) | Instance frames; Face and Hair models; footprint filtering | S1 | Medium |
| S2b (done) | Specular response to the key light; gates 1, 3 and 4 for it | S1 | Small |
| S3 | Light groups and linking in both paths, fill and rim responses; gate 6 | D3 | Medium–large |
| S4 | Character ambient probe; Skin model; MToon import | S1 | Medium |
| S5 (done) | Depth rim and outlines; gate 7 | S1 | Small–medium |
| S6 | Caster exclusion design and implementation | S3 | Medium |
| S7 (done) | Brows and lashes through the hair (§3.3) | S2 | Small–medium |

**Test content.** No committed character asset: the repository accepts only CC0 or CC-BY-4.0
content, and no current anime character of that quality and license was found. Gates use
procedural scenes; the maintainer checks the look on a locally held character model that is never
committed, fetched in CI or published in renders. A suitable CC0 or CC-BY-4.0 character can be
added later through the same SHA-256 fetch as the Mirror-0 glTF samples.

**Order** (2026-12-23): S1, S2, S2b, S5, S7, then Phase 9a; S3, S4 and S6 follow 9a. S2 to S7 complete the
look of a single character, while group lights and the ambient probe pay off with animated
characters in lit scenes.

## 5. Cost

All numbers are hypotheses to measure. Per toon pixel: one shadow ray, one shading evaluation and
a few group lights. The key-visibility signal is single channel: about 7 MiB per 1440p R16F target,
with history and scratch on the order of 30–40 MiB, far below a full RGB signal (about 197 MiB at
1440p). Probes: 64–256 rays per toon instance per frame. Screen-space passes: guessed at
0.1–0.2 ms each at 1440p. Each stage measures no toon, a few characters and a full-screen toon at
1080p, 1440p and 4K (median, p95, per pass, peak memory). With no toon pixel on screen, no toon
resource is allocated and no toon pass is dispatched.

## 6. Decisions

- **D1** (accepted): manifest override plus optional MToon import; no Kagami glTF extension.
- **D2** (revised 2026-12-13): toon lighting is shaded from an analytic key light with a ray-traced,
  denoised visibility signal, a ray-traced ambient probe and group lights, through a closed set of
  shading models (§3.2–§3.3). The first draft's ramp on denoised diffuse radiance (options A, A′,
  B) is dropped: it has no light direction, so it cannot drive SDF faces or hair lobes, and its
  band moves with light intensity.
- **D3** (accepted): light linking affects direct light only; caster exclusion is a separate
  design.
- **D4** (accepted): a Charter note under §10.1 stating that stylized shading of ray-traced
  lighting is allowed, provided it does not replace RT visibility, does not enter the physical
  reference path, and keeps the unbiased verification exit of §10.4. No relaxation of §10.1.
- **Priority**: S0 follows #80; S1 onward after M8, behind RFC 0002 where they compete for the
  denoiser.

## 7. Review record

**Code review of the first draft** (GPT-6.3 Astra, 2026-12-13; claims spot-checked by the
maintainer). Blockers: the Mean path ramped after averaging; a TLAS mask bit cannot exclude a
caster; light linking must cover ReSTIR reuse, BSDF candidates and the reference's MIS. Important:
option B's memory was understated; the ramp input was not N·L; there is no per-material lighting
pipeline class; outlines needed a de-jittered edge, coverage and a translucency rule; costs are
hypotheses; gates need a reproducible protocol. All still apply to this revision where relevant.

**Reference study** (2026-12-13): a public 16-lesson course rebuilding an Endfield-style character
pipeline (blog.merci.wiki, "endfield-toon" series) and a write-up of an Endfield-style renderer's
anti-aliasing (ronaldburns.dev). It showed that production anime shading is per surface type and
driven by an analytic key light in a character frame (§2), which replaced the first draft's
mechanism (D2). No code was taken from either source.
