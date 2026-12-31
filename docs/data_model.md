# Data Model LLD — Schema, ECS, Cooker, Physics & Replay (Phases 5a–5b)

Low-level design for Charter §19 (scene data, schema) and §20 (assets). The roadmap entry is
[Phase 5a](./roadmap.md#phase-5a--schema-ecs--cooker); §6 covers
[Phase 5b](./roadmap.md#phase-5b--tier-1-physics--deterministic-replay) (Charter §4, §15).

## 1. Schema and generator

**Source.** Types are declared once, in JSON files that live next to the module owning them:

| Schema | Emits |
| :--- | :--- |
| `engine/shader_lib/schema/{scene,passes,aces}.json` | `engine/shader_lib/include/kagami/shader_lib/<name>.hpp` + `.slang` |
| `engine/runtime/schema/components.json` | `engine/runtime/include/kagami/runtime/components.hpp`, `engine/runtime/schema/scene.schema.json` |
| `engine/runtime/schema/cooked.json` | `engine/runtime/include/kagami/runtime/cooked.hpp` |

**Generator.** `tools/schemac` (C++23, yyjson). Generated files are committed, start with a
"generated, do not edit" banner, and are checked by the `schema.drift` test, which regenerates
into a temporary directory and compares bytes. Cross and MSVC builds therefore never run a host
tool. Regenerate with `cmake --build build/dev --target kagami_schema`.

**Types.** Scalars `float double int32 uint32 uint64`; vectors `float2..4 double3 uint2..4`;
`quat` (x, y, z, w); matrices `float3x3 float3x4 float4x4` (row-major); `address` (with an
optional pointee: Slang `T*`, C++ `DeviceAddress`); `guid`; `entity`; `string64` (CPU only); enum
and struct names; fixed arrays (`"count"`).

**Hints for the editor.** Optional keys of a field say how the inspector shows it. They go into
`reflect::FieldHints` and change neither the layout nor what a world accepts.

| Key | Meaning |
| :--- | :--- |
| `"use"` | `radians` (shown in degrees), `flag` (0 or 1), `bits` (a set such as "0-3, 7"), `color` (linear Rec.2020), `color709`, `radiance` (RGB without an upper limit), `state` (of the simulation; not shown) |
| `"min"`, `"max"` | The range of each number; `"pi"` is a value too. For `bits`, the highest bit |
| `"unit"` | Shown beside the number |
| `"asset"` | On a `guid` or `string64`: the types of assets it can name, `"Sound\|SoundCue"` |
| `"when"` | `{"kind": ["Spot"]}`: the field matters only with these values of an enum of the struct |

**Layout (RFC 0001 §4.4).** Offsets follow Vulkan scalar layout: every member is aligned to its
scalar alignment, and a struct's alignment is the largest member alignment. The generator emits
every gap as an explicit `paddingN` field: interior gaps, a tail gap up to the struct's alignment,
and a tail gap up to `"stride"` when one is declared. C++ `sizeof` therefore equals the Slang size
and the array stride. Each struct gets `static_assert`s on `sizeof`, `alignof` and the `offsetof`
of every field. The shader_lib ABI test walks the generated reflection tables, so it covers every
field of every GPU struct against Slang reflection.

**Struct flags.** `gpu` emits the Slang mirror and restricts fields to GPU types. `component`
or `resource` registers the type with the ECS and emits its binary serializer and JSON Schema
entry.

**Reflection.** `kagami/core/reflection.hpp` defines `TypeInfo` and `FieldInfo` (name, kind,
offset, size, count, nested type). The generator emits one `constexpr TypeInfo` per struct.
Scene JSON reading and writing is a generic walk over these tables (`runtime/src/scene_json.cpp`
reads, `runtime/src/scene_json_writer.cpp` writes).

**Binary serializer.** For component and resource types the generator emits `write(BinaryWriter&,
const T&)` and `read(BinaryReader&, T&)`: field-wise, little-endian, padding skipped. They define
the cooked scene format and the canonical byte stream behind the ECS state hash.

## 2. ECS (`engine/runtime`)

- **Entities.** `Entity` is a generational `Handle` (32-bit index, 32-bit generation). Freed
  indices are reused LIFO, so allocation order is deterministic.
- **Storage.** Archetypes are keyed by a component bitmask (≤ 64 schema components). Each
  archetype owns 16 KiB chunks laid out SoA: an entity column, then one column per component.
  Removal swaps the last row into the hole. Iteration order is archetype creation order, then
  chunk, then row. This order is part of the state, so snapshots preserve it.
- **Resources.** Singletons such as `Camera` and `Environment` are schema `resource` types,
  stored in one tuple on the world.
- **Systems.** `Schedule::add({name, reads, writes, run})`. A system lands in the earliest batch
  after every earlier system it conflicts with (write/write or read/write overlap on components or
  resources). Systems in one batch run in parallel on `core::JobSystem`, and each may
  `parallelFor` over chunks. Systems make no structural changes; those are world commands,
  applied between schedule runs. The result equals serial execution in registration order.
- **Snapshot / rollback.** A snapshot is a deep copy of the storage (entity table, free list,
  archetypes, chunk bytes, resources). Rollback swaps it back, and the result is byte-identical.
- **State hash.** XXH3-64 over the canonical stream: resources in schema order, then entities
  sorted by id, each serialized with the generated writer. The hash does not depend on chunk
  placement.

## 3. Scenes

- **Source.** JSON `*.scene.json` with `"schema_version"`, `"resources"` and `"entities"`
  (`{"id", "components": {"Transform": {...}}}`).
- **Groups and prefab instances** (`runtime/src/scene_prefabs.cpp`). Two optional arrays, for sources only:
  - `"groups"`: `{"id", "name", "parent", "members"}`. They order the outliner of the editor and are not cooked.
  - `"prefabs"`: `{"id", "name", "prefab", "position", "rotation", "scale", "group", "overrides"}`. `prefab` is the GUID of a scene,
    and `overrides` maps an entity id in it to components: an object with the fields that differ, or `null` to remove one. The
    cooker expands an instance into entities, first with the overrides in the space of the prefab, then with the placement.
    Prefabs may contain others, up to 8 deep and without cycles. A scene without these arrays cooks to the same bytes as before.
- **Migrations.** `runtime/src/scene_migrations.cpp` holds a chain of JSON-DOM rewrites, one per
  version step. v1 is the Mirror-0 flat shape: entity-level `name`, `transform`, `light`
  (`type`: `directional|spot|rect`, snake_case keys), `spin`, `asset` (a library name), and
  top-level `camera` and `environment`. v2 moves entity members under `components`, the camera
  and environment into `resources`, and maps an asset name `n` to `deriveGuid(null GUID, n)`.
  v3 adds optional component fields (`Light.radius`, docs/rendering.md §3.4), so its step only
  rewrites the version. v4 likewise adds only optional fields and enumerators: `Light.angularRadius`,
  the `Sun` light kind (at most one per world) and `Environment.mode` (`Uniform`/`Atmosphere`,
  docs/rendering.md §4.4). v5 adds `Light.ies` and `Light.gobo` (spot lights only, GUIDs of a
  cooked IES profile and texture, docs/rendering.md §3.4). v6 adds the `ParticleEmitter`
  component (docs/rendering.md §9.3); its texture is a scene dependency like a gobo. v7 adds the
  `Fog` resource (density, height falloff, albedo, `g`; docs/rendering.md §3.3, §4.5), which the
  scene reader validates; density 0, the default, disables it. v8 adds the `Camera` lens and
  shutter fields (`focalLength`, `fNumber`, `focusDistance`, `shutterAngle`, `bladeCount`,
  `tiltShift`; docs/rendering.md §11). The scene reader and `SetCamera` validate the whole camera;
  the defaults (`fNumber` 0, a pinhole, and `shutterAngle` 0) disable depth of field and motion blur.
  v9 adds the `Decal` component (color, opacity, roughness, metallic, `angleFade`, `texture`,
  `normalTexture`; docs/rendering.md §14), at most 64 per world. v10 adds Light `camera`
  (`Visible`, the default, or `Hidden`): a hidden rect light gets no proxy quad, so primary rays
  see through it while reflections, indirect rays and direct lighting keep the analytic light
  (docs/rendering.md §3.4). v11 adds the `RigidBody` and `Character` options of
  [physics.md §2](./physics.md#2-bodies); their defaults keep the behavior of v10. v12 adds the
  `RigidBody` members `material`, `collider` and `shapeScale` and the shape `Collider`
  ([physics.md §3](./physics.md#3-cooked-collision)). v13 adds `RigidBody` `reportContacts`
  ([physics.md §4](./physics.md#4-contact-events)). v14 adds `Character` `reportContacts` and
  `CharacterInput` `facing` and `halfHeight` ([physics.md §5](./physics.md#5-characters)). v15 adds
  the `Joint` component ([physics.md §6](./physics.md#6-joints)), whose `a` and `b` are scene ids. v16
  adds `Light` `response`: `ToonKey` marks the key light of toon materials
  ([rendering.md §4.6](./rendering.md#46-key-light-of-toon-surfaces)). v17 adds the `Animator`
  component ([animation.md §5](./animation.md#5-runtime-a2)). v18 adds the `AudioSource` component
  ([audio.md §6](./audio.md#6-runtime-scripting-and-mcp-p2)). v19 adds `PreviousTransform.teleports`
  ([gameplay.md §4](./gameplay.md#4-prefabs-removal-and-teleports-g0)). v20 adds the `Persistent`
  component and the `Level` resource ([gameplay.md §5](./gameplay.md#5-levels-and-saved-state-g1)); the
  cooker resets `Level`, which names the scene a world was loaded from. v21 adds `Animator.rootMotion` and
  the `AnimationGraph` component, v22 the `IkTarget` and `FootIk` components
  ([gameplay.md §6](./gameplay.md#6-animation-g2)), v23 the `VirtualCamera` and `CameraRig` components and the
  resources `PreviousCamera` and `CameraView`, which loading sets, v24 the `Sequence` component
  ([gameplay.md §7](./gameplay.md#7-cameras-and-sequences-g3)), v25 `AudioSource.bus` and the resources
  `AudioMix` and `Music` ([gameplay.md §8](./gameplay.md#8-gameplay-audio-g4)), v26 the `NavBlocker` and
  `NavAgent` components and the `Navigation` resource ([gameplay.md §9.1](./gameplay.md#91-navigation-g6)),
  v27 `orthographicHeight` in `Camera` and `VirtualCamera` ([orthographic.md](./orthographic.md)), v28 the
  `Mirror` component ([rendering.md §4.7](./rendering.md#47-directional-light-over-flat-mirrors)), at most
  16 per world, v29 the `Map` mode of `Environment` with its `map`, `strength` and `rotation`
  ([rendering.md §4.4](./rendering.md#44-physical-sky-and-aerial-perspective)), v30 the `FogVolume` component, a
  local medium with the fields of `Fog` in a box or an ellipsoid, at most 32 per world
  ([rendering.md §4.5](./rendering.md#45-froxel-volumetric-fog-quality-gated)), v31 the `Flurry` component
  ([rendering.md §9.6](./rendering.md#96-petals-leaves-and-snow)), v32 Model `camera`
  ([rendering.md §8.3](./rendering.md#83-tlas-instance-masks-and-rhi-prerequisites)), v33 the `MaterialOverride`
  component, which gives one part of a `Model`, or all, a material asset.
- **Cooked.** A `.kscene` file: magic `KSCN`, the schema version, then the registry's canonical
  stream (§2), so loading restores entity handles, generations and the free list exactly. A
  version mismatch is an error that asks for a re-cook. The runtime loads cooked scenes only.

## 4. Cooker (`tools/cooker`) and manifest

- **Sources.** Every asset is a sidecar `<name>.meta.json` holding its `"guid"`, optionally a
  `"source"` file name and import settings (`"role"`: `color|data|hdr` for textures, or `environment` for an `.hdr` that lights scenes,
  `"sound"`: `{"format": "pcm"|"opus"}` for `.wav`, `"preload"`: a list of GUIDs for `.scene.json`,
  [gameplay.md §5](./gameplay.md#5-levels-and-saved-state-g1)). Without
  `"source"` the meta describes the file `<name>` beside it; with it, the file is looked up beside
  the meta and then on the `--search-path` directories (content too large to commit, such as
  the Mirror-0 sample models). Kinds by extension: `.glb` or `.vrm` (embedded buffers and images),
  `.procmesh.json` (a recipe: `shape` = `room|box|sphere|plane|panel|prism` with its parameters and a
  `material` of `cooked::Material` factors, no textures, each checked against its glTF range;
  generated by the procedural builders), `.physmat.json` (a physics material: `friction`,
  `restitution` and `surface`), `.png|.jpg|.hdr`, `.ktsnc`, `.ies`, `.wav`,
  `.luau`, `.ttf|.otf`, `.animgraph.json`, `.sequence.json`, `.sound.json`, `.music.json`,
  `.fontset.json` ([gameplay.md](./gameplay.md) describes these five), `.ui.json` ([ui.md](./ui.md)),
  `.stress7b.json` and `.scene.json`. A meta without a valid GUID is an error whose message suggests a fresh UUIDv4;
  unknown keys and wrongly typed values in metas and recipes are errors too (absent ones take
  their defaults). The cooker never writes into the source tree.
- **Dense procmesh shapes.** `rock`, `column`, `arch`, and `terrain` take an integer
  `seed` (0–16,777,215, default 1) and `density`. For `rock`, density is the number of
  icosphere subdivisions (0–7, default 4). Each subdivision quadruples the triangle count and
  shares edge midpoints across adjacent faces. For the other three, density is the number of
  cells per grid axis (4–547, default 32), with two triangles per cell.
- **Stress-7b.** A `.stress7b.json` source and GUID meta expand a courtyard from an unsigned
  32-bit `seed` and `scale` (`full` or `small`). The full target is
  `cmake --build --preset release --target kagami_stress7b_assets` and writes the bundle to
  `build/release/assets/stress7b`. The cooker uses the same mesh encoding and BC7 mip chain
  as regular assets. The periodic procedural maps use sRGB for base color and linear UNORM
  for tangent-space normals and the packed occlusion, roughness, and metalness channels.
  `stress7b.cameras.json` stores scene-camera records with world position and quaternion
  rotation. Replay `walk` in array order and wrap to the first frame, replay each of the
  three `spin` arrays separately, and apply each `teleport` record as a camera cut.
- **Material assets.** A `.material.json` has the members of `cooked::Material`, textures by GUID as `baseColorTexture`,
  `normalTexture` and so on, `alphaMode` (`opaque|mask|blend`), `doubleSided`, `acoustic` and a `"toon"` object. It may
  alternatively bind a cooked `.ktsnc` neural texture set via `"neuralTextureSet"` (manifest GUID) and `"neuralMaps"` (1–4
  distinct slot names from `baseColor|normal|metalRough|emissive`, matching the `.ktsnc` map table and never duplicating an
  individual texture GUID for the same slot; cooked schema v20). It cooks to a `.kmat`: `MaterialHeader`, the `Material`,
  and the `ToonMaterial` if there is one. A `MaterialOverride` uses it.
- **Toon materials** (RFC 0003 §3.1). A model's material may carry toon parameters
  (`cooked::ToonMaterial`, schema v11): shade color, shading shift and toony factor, ambient
  equalization, parametric rim, cast-shadow strength, strength and edge hardness of the specular
  highlight, width and color of the outline and of the depth rim (`"outlineWidth"` up to 4,
  `"depthRimWidth"` up to 16, in pixels of a 1080-line image; 0, the default, is none), how much it shows through hair in front of it
  (`"throughHair"`, for brows and lashes), and shade, shift, rim and painted-shadow textures. `"model"` is `generic` (the default), `face` with a `"faceTexture"`, or `hair` with
  `"primaryColor"`, `"primaryShift"`, `"primaryExponent"`, the same for `"secondary…"`, and a
  `"highlightShiftTexture"`. The face and shift textures have the role `data`. The parameters come
  from a `VRMC_materials_mtoon` 1.0 extension on the glTF material (matcap, outline and UV
  animation are not imported, and the specular strength is 0, as MToon has no specular term) and
  from the `"toon"` object of the model's meta, which maps a glTF material name to the members to
  set, for example
  `"toon": {"Body": {"shadeColor": [0.6, 0.4, 0.4], "shadowMaskTexture": "<texture GUID>"}}`.
  Members not given keep the imported value or the default; textures named in a meta
  are standalone texture assets. The name must match exactly one material that a primitive uses,
  and out-of-range values fail the cook. `"toon"` in any other meta is an error. A toon material
  answers the scene's key light, the first `Light` with `"response": "ToonKey"`, and is physical
  without one ([rendering.md §4.6](./rendering.md#46-key-light-of-toon-surfaces)).
- **Subsurface materials** (docs/rendering.md §14). The `"subsurface"` object of a model's meta
  maps a glTF material name to its Burley mean free path in meters (`cooked::Material::
  subsurfaceRadius`, cooked schema v5), for example
  `"subsurface": {"Skin": {"meanFreePath": [0.004, 0.002, 0.001]}}`. Without `"meanFreePath"` it
  is the material's `KHR_materials_volume` `attenuationDistance · attenuationColor`. A negative,
  non-finite or all-zero path fails the cook, as do the same name rules as `"toon"`.
  `"subsurface"` in any other meta is an error. A procmesh recipe sets the path directly with the
  material's `"subsurfaceRadius"` (meters, each channel finite and >= 0; zero, the default,
  disables subsurface scattering).
- **Waves** ([rendering.md §9.7](./rendering.md#97-waves)). The material of a procmesh recipe takes
  `"waveSlope"` (the RMS slope, in [0, 1]; 0, the default, disables them) and `"waveLength"` (of the longest
  wave, 0.01 to 100 m, 0.5 by default); cooked schema v18.
- **Acoustic materials** ([audio.md §7](./audio.md#7-ray-traced-acoustics-p3)). The `"acoustic"` of a
  model's meta names the preset of all its materials, `"acoustic": "brick"`, or of single ones by glTF
  material name, `"acoustic": {"Wall": "brick"}` (`cooked::Material::acoustic`, cooked schema v15).
  Presets: `auto`, `plaster`, `brick`, `concrete`, `wood`, `glass`, `metal`, `stone`, `ceramic`,
  `carpet`, `fabric`, `gravel`, `foliage`. In any other meta it is an error. The material of a
  procmesh recipe takes it as a member.
- **Collision** ([physics.md §3](./physics.md#3-cooked-collision)). The `"collision"` object of a
  model's or procmesh's meta adds a collider sub-asset, for example `"collision": {"mode":
  "compound", "nodes": "COL_", "materials": {"Wood": "<physics material GUID>"}}`. `"mode"` is
  `mesh`, `hull` or `compound`. The nodes whose name starts with `"nodes"` make the collider and
  are not rendered. The cooker logs the collider's GUID, which `RigidBody.collider` names.
  `"collision"` in any other meta is an error, as are `"nodes"` and `"materials"` on a procmesh.
- **Animation** ([animation.md §3](./animation.md#3-cooked-data)). The skins and clips of a glTF
  file become an animation sub-asset. `"animation": false` in the model's meta ignores them: every
  part is then rigid at its rest transform and keeps its LODs. `"head"` names the joint that
  carries the head of a toon character. `"ik"` names limbs ([gameplay.md §6.3](./gameplay.md#63-inverse-kinematics)), `"clips"` gives clips their events and root motion
  ([gameplay.md §6.1](./gameplay.md#61-clip-events-and-root-motion)). Any of these keys in another meta is an error.
- **Identity.** Sub-assets get GUIDs derived as XXH3-128 of the parent GUID and the sub-asset
  path (`part/<i>`, `image/<i>/<srgb|linear|hdr>`, `image` of an environment, `collision`, `animation`), so they are stable across re-cooks. Each
  manifest entry also carries a debug name: the meta's file stem, `<stem>/<sub-path>` for
  sub-assets.
- **Cache key.** XXH3-128 over `kCookerVersion`, the schema versions, the meta bytes and the source
  bytes, and for sources with `"collision"` the version of the physics engine. Cooked
  artifacts are stored content-addressed in `<out>/data/<hash>.<ext>`, so unchanged outputs of a
  changed source are not rewritten. `<out>/cookdb.bin` maps each meta to its key and outputs; a
  missing, older or corrupt database only costs a full re-cook. A re-cook hashes every source
  and skips those whose key is unchanged and whose outputs exist with their manifest size
  (`--verify` also checks their hashes). An existing artifact file is reused only when it holds
  the freshly cooked bytes, so a re-cook repairs damage. `CookStats` counts hits,
  misses, removed sources, failures and written files. A source that fails keeps its previous
  outputs in the manifest. Two sources producing one GUID abort the publish. Files in `data/`
  that the new manifest no longer references are deleted.
- **Outputs.**
  - `.kmesh` (docs/geometry.md §3): vertices and the LOD0 index list (vertex cache and fetch
    optimized); the cluster LOD hierarchy (meshoptimizer `clusterlod.h`), one `cooked::Cluster`
    (own and parent bounds and error) and one `gpu::Meshlet` (≤ 64 vertices, ≤ 124 triangles,
    culling sphere and normal cone) per cluster, sorted by level with `levelBegin` ranges; BLAS
    LOD1–LOD3 index sets at ½, ¼ and ⅛ triangles with absolute errors. The streams split into a
    coarse page (coarse levels, terminal clusters, BLAS LOD2–LOD3, and the vertices they use,
    first) and a fine page; the header records each page's byte range. Meshes of emissive
    materials keep everything but the LOD0 index list in the coarse page. Until cluster LOD
    selection (geometry.md §4.3) the renderer draws the level-0 clusters. A skinned mesh has only
    level-0 clusters, no BLAS LODs, and a `gpu::SkinInfluence` per vertex after its pages.
  - `.ktx2`: BC7 (sRGB for color, UNORM otherwise) or BC6H (HDR), full mip chain built in linear
    space, encoded with CMP_Core. The KTX2 container is written and read in-house (no
    supercompression).
  - `.ktsnc`: TSNC neural texture set (`tools/tsnc` / `kagami_tsnc`; `AssetType::NeuralTextureSet`,
    cooked schema v20): 1–5 hardware `BC1_RGB_UNORM` latent planes, 4.16 KiB FP16 MLP weights
    (`16 -> 32 -> 32 -> 16` ReLU), and an optional v2 map table (`TsncMapDesc`). The cooker validates
    the stream and stores it content-addressed; `AssetLibrary` caches decoded sets by content hash
    and `Renderer::addNeuralTextureSet` unpacks all maps and generates their full mip chains on the
    GPU with zero CPU readback.
  - `.kmodel`: bounds, materials (texture GUIDs), parts (mesh GUID, material index and
    skin), toon records (at most one per material, sorted by material; their textures are
    dependencies of the model) and the GUID of the `.kanim`. The bounds hold for the rest pose.
  - `.kanim`: the skeleton, skins and clips of a model (`animation::AnimationSet`,
    [animation.md §3](./animation.md#3-cooked-data)).
  - `.kgraph`: an animation graph ([gameplay.md §6.2](./gameplay.md#62-animation-graphs)).
  - `.kseq`: a sequence ([gameplay.md §7.2](./gameplay.md#72-sequences)). Its sounds are its dependencies.
  - `.ktrack`: the camera track of a film, from a `*.track.json`
    ([prototype.md](./prototype.md#deterministic-camera-sequence)).
  - `.kcue`, `.kmusic`: a sound cue and music ([gameplay.md §8](./gameplay.md#8-gameplay-audio-g4)).
    Their sounds are their dependencies.
  - `.font`, `.kfontset`: an OpenType or TrueType file as it is, and the fonts of a UI with their fallback
    chains ([gameplay.md §9](./gameplay.md#9-application-ui-and-navigation-g5-g6)), which are its dependencies.
  - `.kui`: the JSON of a UI document as it is, once it parses. Its images are its dependencies.
  - `.kies`: an IES profile (IESNA LM-63, type C, `TILT=NONE`) resampled to 64 x 128 R16F
    values of candela / peak, with the peak candela and the profile's solid-angle integral
    (docs/rendering.md §3.5).
  - `.kenv`: an environment map, from an `.hdr` twice as wide as high whose role is `environment`: the
    GUID of its BC6H `.ktx2` (its dependency), the mean luminance times solid angle of 512 x 256 cells
    for light sampling, and the factor that brought the peak of the image to the largest half.
  - `.kcol`: a collider (physics.md §3.2). Its physics materials are its dependencies.
  - `.kphysmat`: the friction, restitution and surface name of a physics material.
  - `.kaudio`: a sound at 48 kHz as 16-bit PCM or Opus ([audio.md §6](./audio.md#6-runtime-scripting-and-mcp-p2)).
  - `.luau`: the source of a script, which the cooker checks by compiling it.
  - `.kscene`: see §3. Its manifest dependencies are the models, IES profiles, gobo textures, sounds, sound cues, music,
    colliders, physics materials, animation graphs, sequences and scripts its entities reference, and the `"preload"` list of its meta.
    A scene also serves as a prefab ([gameplay.md §4](./gameplay.md#4-prefabs-removal-and-teleports-g0)).
- **Manifest.** `<out>/manifest.bin` holds `ManifestEntry {guid, type, dependency range,
  contentHash, size, path, name}` sorted by GUID, then the dependency GUID list. Runtime lookup
  goes through the GUID (the name serves tools and logs). Phase 10b bundles are a filtered copy
  of the manifest plus the files it references, with no change to lookup.
- **Watching.** `kagami_cook --watch` registers a recursive `platform::FileWatcher` (inotify;
  `FindFirstChangeNotificationW` on Windows) before its first cook, polls it, waits until
  changes settle for 200 ms, re-cooks, and rewrites the manifest atomically (write temp,
  rename). The watcher fails to start when a directory cannot be watched; one created later
  that cannot be watched keeps reporting changes until it can.
- **glTF scope.** Only nodes reachable from the default scene (or the only one) are cooked;
  several scenes without a default, and textures using a UV set other than `TEXCOORD_0`, are
  rejected. A primitive without normals gets those of its triangles.

## 5. Runtime assets and hot reload

`runtime::AssetLibrary::open()` reads a cook output's manifest. `load(guid)` and `loadScene(guid)`
read artifacts by GUID, check each against its manifest size and content hash, and upload meshes
(with their cooked meshlets), BC textures (deduplicated by content hash) and materials to the
renderer. `reload()` is called at the frame boundary: when the manifest's modification time
changed it re-reads the manifest and re-uploads every resident model whose content hash, or a
dependency's, changed, and every standalone texture (gobos, particle textures) whose content
hash changed. All uploads finish before any replacement is published, so a failed reload keeps
the old manifest and bindings, and is not repeated until the manifest is written again; the frame
builder draws the new data from the next frame on, and a non-zero count invalidates temporal history. Standalone materials
are reloaded in place. IES profiles are not hot-reloaded. The engine never links the cooker.

`SimulationLibrary::reload()` does the same for cached scripts, prefabs, graphs, timelines, colliders, physics materials
and animations. It is for editors, never for a replay. A running `World` keeps its entities; the
editor reads the source of an open scene again when another program has changed it. `editMaterial()` and `editTimeline()` show values that
are not saved yet, until the next reload.

The Mirror-0 runtime glTF path and the hard-coded room setup are removed. The room and plinth
are procmesh recipes, the four sample models are metas with a `"source"` found on the search
path, and the layout is `assets/mirror0/mirror0.scene.json`. The `kagami_mirror0_assets` target
cooks them for the viewer; the `assets.mirror0.cook` ctest fixture does so for the GPU suites
(skipped without a device, so hosted CI never runs a cold cook).

## 6. Physics and replay

**Module.** `engine/physics` wraps Jolt v5.7.0 built with `DOUBLE_PRECISION` and
`CROSS_PLATFORM_DETERMINISTIC`. Jolt stays private: the public `physics::World` takes POD
descriptors (`BodyDesc`, `CharacterDesc`, `CharacterMove`, `JointDesc`) and returns `BodyId` / `CharacterId`.
Ids are chosen by the caller or as the lowest free slot, never by Jolt's allocator, and the
`CharacterVirtual` id is set explicitly instead of drawn from Jolt's process-global counter. A
`BodyId` is a slot plus an 8-bit generation that advances when the slot is freed; the generation
is Jolt's `BodyID` sequence number, so an id kept past `removeBody()` never names a later body in
the slot, in Kagami or inside Jolt. Jolt jobs run as core jobs through `CoreJobSystem` (a
`JobSystemWithBarrier`), so physics has no thread pool of its own. Jolt is compiled with
optimization even in Debug presets, and with AVX2/BMI/LZCNT/F16C (a CPU requirement; MinGW
additionally assembles unaligned vector moves). Jolt's CMake selects the MSVC instruction set
only under Visual Studio generators, so `KagamiDependencies.cmake` sets `/arch:AVX2` and the
matching `JPH_USE_*` definitions for MSVC x64 under Ninja. Sanitizer presets define
`JPH_DISABLE_TEMP_ALLOCATOR` and `JPH_DISABLE_CUSTOM_ALLOCATOR`, so Jolt allocates through
`malloc` and its temp allocator is `TempAllocatorMalloc`, which ASan can check.
`engine/physics/src/jolt.hpp` fails the build when either setting is missing.

**Components.** Declared in `components.json`:

| Component | Fields | Meaning |
| :--- | :--- | :--- |
| `RigidBody` | `motion` (`Static`/`Kinematic`/`Dynamic`), `shape` (`Box`/`Sphere`/`Capsule`/`Collider`), `halfExtents`, `radius`, `halfHeight`, `friction`, `restitution`, `density`, `offset`, `offsetRotation`, `groups`, `collidesWith`, `role` (`Solid`/`Sensor`), `sweep` (`Discrete`/`Linear`), `linearDamping`, `angularDamping`, `gravityFactor`, `lockedAxes`, `material`, `collider`, `shapeScale`, `reportContacts` | A body at the entity `Transform`; `scale` does not apply. The options are described in [physics.md §2](./physics.md#2-bodies) |
| `Character` | `radius`, `halfHeight`, `maxSlope`, `groups`, `collidesWith`, `reportContacts` | A `CharacterVirtual` capsule with a kinematic body ([physics.md §5](./physics.md#5-characters)); `Transform.position` is its feet |
| `CharacterInput` | `velocity`, `jumpSpeed`, `facing`, `halfHeight` | Control for the next ticks; a jump is consumed by one tick |
| `Joint` | `a`, `b`, `anchorA`, `anchorB`, `axisA`, `normalA`, `axisB`, `normalB`, `kind` (`Fixed`/`Hinge`/`Slider`/`Distance`), `limitMin`, `limitMax`, `motor` (`Off`/`Velocity`/`Position`), `motorTarget`, `motorLimit`, `frequency`, `damping`, `collideConnected` | Holds entity `a` to entity `b` or to the world ([physics.md §6](./physics.md#6-joints)); its physics id is its entity index |

The components are the configuration truth and the physics world holds step state only.
Physics ids do not depend on entity indices. A new body or character takes the lowest free id,
and `EntityPhysics` (`runtime/src/physics_sync.hpp`) maps entities to their ids and bodies back
to entities. The world holds at most `kMaxBodies` (16384) bodies, one of them for each character, and
`kMaxCharacters` (16384) characters, whatever the entity indices. Physics entities need a `Transform`, and an entity
carries a `RigidBody` or a `Character`, not both. Values are validated at the command and scene
boundaries: sizes in [1 mm, 10 km], density in [0.01, 1e5] kg/m³, restitution in [0, 1],
`0 < maxSlope < pi/2`, collision groups in 15 bits, only options that the motion type can use,
finite values, and a finite `Transform` whose rotation is normalized.

**Assets of the simulation.** `runtime::SimulationLibrary` loads the cooked colliders, physics
materials, prefabs and scripts, when a command, a scene or a script first names them. `World::create`
takes the library; naming an asset without one, or an asset the library cannot load, is an error
([physics.md §3.3](./physics.md#33-loading-and-lifetime),
[gameplay.md §2](./gameplay.md#2-assets-that-ticks-read-g0)).

**Tick.** `World::tick()` runs the schedule (§2), then the physics step
(`runtime/src/physics_sync.cpp`): kinematic bodies move toward their `Transform`; characters
step in id order with their `CharacterInput`; Jolt steps the bodies once at 1/60 s; dynamic
bodies and characters write their `Transform` back. `Spin` rotates only the `Transform`, so it
is rejected on static and dynamic bodies and on characters, at spawn, scene load and
`SetRigidBody`. Commands map onto physics as follows.
`SpawnEntity` adds the body or character, `SpawnPrefab` those of a prefab. `RemoveEntity` removes it. `LoadLevel` does both for a whole scene, and
`RestoreState` teleports and removes ([gameplay.md §5](./gameplay.md#5-levels-and-saved-state-g1)). `EditScene`, for editors,
sets any components, resources and entities at once, checks the result like a loaded scene, and recreates the bodies whose
`RigidBody` or `Character` changed; what changed starts at rest. `SetTransform` teleports a body
with zero velocity. `SetRigidBody` recreates the body under the lowest free id, keeping position
and velocities, and updates the joints that name it. `SetJoint` replaces a joint. `SetCharacter`
replaces the capsule where it stands, keeping velocity and crouch. `SetCharacterInput` sets the
input component. Removing a body wakes the sleeping bodies around it. Teleporting a body wakes those around its old and its new place and
invalidates its contact cache. Adding a static body wakes the sleeping bodies it overlaps. All
wakes go in id order, to the bodies whose own bounds overlap or lie within 2 cm, Jolt's speculative
contact distance (the broad phase may have widened its copies, which a rebuild would not
reproduce). A teleported character refreshes its contacts
and ground state at once. Before the next step, so does every character whose ground or contacts
name a body that was removed, recreated or teleported. Otherwise it would stay grounded on a
removed floor, or take the velocity of an unrelated body that reused the slot.

**Snapshot and rollback.** `runtime::Snapshot` is the registry (§2), the loaded scripts (§7),
the pending messages, the physics state, the GUID and content hash of every collider and physics
material its bodies name and of every resident prefab and script, the tick index, and the action input ([input.md §3](./input.md#3-replay)). Resuming with
other content for one of those assets is an error.
The physics state is the entity physics ids, then `physics::World::saveState()`. The ids are the
(entity index, body slot, generation) triples, characters included, and then the (entity index,
character id) pairs, in entity-index order. `saveState()` writes the body ids, the character ids
and their capsule sizes, the fresh body ids and the slot generations, the contact events of the
last step, the joint ids, then Jolt's step state (`PhysicsSystem::SaveState` without its constraint
section, then the state of each joint and of each character in id order). Jolt's state does not cover bodies added, removed or
reconfigured. Rollback therefore clears the physics world and walks the snapshot's registry in
entity-index order. Each physics entity is recreated under its saved id, so the ids match the
original run even where they differ from entity-index order. The joints follow once all bodies exist. The step state is restored last.
Restoring the slot generations means ids allocated after the rollback also match. The result is
byte-identical, including structural edits made inside the transaction. Jolt keys its contact
cache by body id, so bodies added or teleported since the last step have their contact cache
invalidated before it. That fresh set is part of the saved state. Restoring rejects saved ids
that do not match the registry, and it does so before Jolt reads anything. Such ids include
duplicates, ids beyond capacity, fresh ids that name no body, and a live body under another
generation. `World::create(Snapshot)` resumes from a snapshot the same way.

**State hash.** `World::stateHash()` is XXH3-64 over the registry's canonical stream, the loaded
scripts (name and source, by name), the pending messages, the physics state (entity physics ids and step state), and the action input (`held`,
`pressed`, `released` as `u64`, then 16 `f32` axes).

**Session file.** `runtime::writeSession` / `readSession` (`replay.hpp`), extension `.krpl`:

| Field | Encoding |
| :--- | :--- |
| Magic, version | `u32` `KRPL`, `u32` 22 (older versions are rejected: re-record) |
| Start tick | `u64` |
| Start registry | Canonical stream (§2) |
| Start scripts | `u64` count, then per script: name and source as `u32`-length strings |
| Start messages | `u64` count, then per message: due tick, receiver and sender as `u64`, name as a `u32`-length string, value as `f64` |
| Start physics state | `u64` size, then bytes |
| Start assets | `u64` count, then per asset: GUID and XXH3-128 content hash, each as two `u64` (high, low) |
| Start action input | As in the state hash |
| Journal | Only the entries after the start snapshot. `u64` count, then per entry: `u64` tick, `u64` transaction id, `u8` command index, the command's fields in declaration order (`std::optional` as a `u8` flag plus the value) |
| Hashes | `u64` count, then one `u64` state hash per tick from the start tick |

The file embeds the Jolt state stream, so it is a same-binary artifact with no compatibility
promise across builds. A version mismatch asks for a re-record. The reader bounds counts by the
bytes left, and rejects journal ticks that go backwards or precede the start tick. Restoring
checks the saved physics ids against the registry and the rebuilt world before Jolt reads
anything.
The Jolt stream itself is trusted input: Jolt's parser is not hardened against crafted data.

**Replay.** `World::replay(start, journal, ticks, jobs, collision)` resumes from the snapshot, applies the
journal entries of each tick before simulating it, and returns the hash after every tick. A
snapshot records how many transactions were committed when it was taken, and replay skips the
entries numbered up to that, so the whole world journal and the suffix after the snapshot replay
alike, even when commands precede and follow the snapshot within one tick. Only
committed commands are journaled, so a rolled-back transaction leaves no trace in the replay.

**Determinism gate.** `tests/runtime/replay_probe.cpp` records a scripted 10-minute
(36000-tick) session with debris, a kinematic sweeper, a Luau-driven kinematic paddle (§7),
four walking characters, a script that spawns, teleports and removes prefabs on timers, and periodic reconfiguration, teleports, and committed and rolled-back
structural edits. `tests/runtime/replay_course.hpp` adds cooked colliders and materials, a sensor
that throws bodies back, a swept bullet, script-driven joints, a rider, and characters that query
the world. The `runtime.replay.determinism` test replays the session, and one of its last tenth
that starts from a snapshot, in three processes on four workers. Every per-tick hash must match
the recording, and the three digests must be identical (same binary, same machine, Charter §4).
Sanitizer builds run 6000 ticks.

**Large worlds.** Positions are `double` in both the ECS and Jolt (Charter §6.3), so physics
needs no origin rebasing. A test runs the same well-conditioned scene at the origin and at
(100 km, 0, −100 km) and requires matching relative positions within 1 mm.

The journal records a transaction id per entry: every command applied outside a transaction is
its own transaction, and all commands of a committed transaction share one id.

## 7. Scripting (Luau)

**Model** (Charter §19.4). Luau 0.748 (`Luau.VM`, `Luau.Compiler`) is linked privately into
`engine/runtime`; scripts reach the engine only through the host in
`runtime/src/script_host.cpp`. Luau has no VM snapshot, so scripts are stateless per-tick
handlers:

- `SetScript {name, source}` (a journaled command) compiles and loads a script; the same name
  hot-reloads it at the frame boundary, and an empty source unloads it. Loaded scripts are part
  of `Snapshot`, the state hash and the session file, so rollback and replay restore them.
- A `Script {name}` component makes an entity call that script every tick, after the schedule and before
  the physics step, in entity index order: its global `event(self, event)` for every contact of the last
  step and every message that is due, then `tick(self)`. A script needs one of the two
  ([gameplay.md §3](./gameplay.md#3-events-and-timers-g0)). A name that is a GUID names a cooked script,
  loaded with the scene or prefab.
- Every call loads the chunk into a fresh sandboxed thread (`luaL_sandboxthread`), so globals
  and upvalues never survive a call. Persistent state lives in components, typically
  `ScriptState {values: double[8]}`.

**API** (a read-only `kagami` table):

| Function | Meaning |
| :--- | :--- |
| `kagami.get(id, component)` | The component as a table (scalars as numbers, vectors and quaternions as arrays, enums as names), or `nil` |
| `kagami.set(id, component, fields)` | Overwrites the given fields of `Transform`, `Light`, `Spin`, `Animator`, `IkTarget`, `FootIk`, `VirtualCamera`, `CameraRig`, `Sequence`, `NavBlocker`, `NavAgent`, `AudioSource`, `CharacterInput`, `ScriptState` or `Joint`; validated like commands; `Transform` only for entities without physics or with a kinematic body; `Joint` only its motor and spring fields; `Sequence` not its asset |
| `kagami.raycast`, `kagami.sweep`, `kagami.overlap` | Physics queries over the bodies as the last step left them ([physics.md §7.2](./physics.md#72-luau)) |
| `kagami.find_path(from, to)` | The points of the path on the navigation mesh and whether it reaches `to`, or `nil` ([gameplay.md §9.1](./gameplay.md#91-navigation-g6)) |
| `kagami.contacts(id)`, `kagami.character(id)` | The contact events and the character state of an entity after the last step |
| `kagami.impulse(id, impulse, point?)` | Pushes a dynamic body in this tick's step |
| `kagami.play_sound(guid, options?)` | Starts a sound once: `gain`, `pitch`, `position` (without one, at the listener's ears), `minDistance` and `bus`; at most 16 per call ([audio.md §6](./audio.md#6-runtime-scripting-and-mcp-p2)) |
| `kagami.send(id, name, options?)`, `kagami.cancel(id, name)` | Queues a message with `value` and `delay`, a timer when `id` is the caller; drops the pending ones of that name |
| `kagami.spawn(guid, options?)`, `kagami.remove(id)` | Creates a prefab with `position`, `rotation`, `name` and `state` and returns the id of its first entity; removes an entity ([gameplay.md §4](./gameplay.md#4-prefabs-removal-and-teleports-g0)) |
| `kagami.teleport(id, placement)`, `kagami.find(name)` | Places any entity at rest and without interpolation; the entity of that name, or `nil` |
| `kagami.mix(values)`, `kagami.music(guid?, state?)` | Set gains of the `AudioMix`; start music, change its state at the next bar line, or end it ([gameplay.md §8](./gameplay.md#8-gameplay-audio-g4)) |
| `kagami.animate(id, values)` | Writes parameters of an `AnimationGraph` by name; `state` enters a state at once ([gameplay.md §6.2](./gameplay.md#62-animation-graphs)) |
| `kagami.load_level(guid, options?)` | Asks the application for another level; the entities in `keep` stay ([gameplay.md §5](./gameplay.md#5-levels-and-saved-state-g1)) |
| `kagami.random()` | `[0, 1)` from a core `Pcg32` seeded by (tick, entity) |
| `kagami.held(slot)`, `kagami.pressed(slot)`, `kagami.released(slot)`, `kagami.axis(slot)` | The action input of the tick, by the slots of the application's action map, counted from 0 ([input.md §3](./input.md#3-replay)) |
| `kagami.tick()`, `kagami.dt` | Tick index and the 1/60 s step |

The events and the tick of an entity are one handler. Its effects are buffered and applied when it returns:
writes and teleports in the order of the calls, impulses, spawns, messages and cancels in the order of
the calls, removals, the level request, sounds.
Entities later in the order see them, and reads inside a handler see its own writes.

**Sandbox.** Only the base, table, string, math, bit32, utf8, buffer and vector libraries are
opened. `os`, `io`, `debug`, `coroutine`, `print`, `getfenv`/`setfenv`, `gcinfo`,
`collectgarbage`, `math.random` and `math.randomseed` are absent, and `luaL_sandbox` makes every
library and global table read-only. There is no `require`, `loadstring`, file, network or wall
clock access. Iterating tables keyed by tables or functions follows addresses, so scripts must
not let that order affect state. `tostring` and `string.format` print tables, functions,
buffers, threads and userdata without `__tostring` as their type name only, because their
default text is a heap address that differs between processes.

**Budgets and errors.** A call may reach 1,000,000 interrupt safepoints (calls, returns and loop
back edges), and the VM may hold 64 MiB. Work that runs without interrupts is charged too:
`kagami.get`/`kagami.set` cost one safepoint plus one per pending write they scan, and plain
`string.find` and `string.split` cost their worst-case byte comparisons / 1024 up front. Physics
queries are charged by the bodies of the world ([physics.md §7.2](./physics.md#72-luau)). The VM
is fully collected after every call, so one call's garbage never counts against the next. A Luau
error or an overrun aborts only that call: its writes are dropped, the other entities still run,
and a `ScriptError {tick, entity, message}` is kept (the last 64, as diagnostics outside the
state hash). Luau's C++ exceptions never leave the host, including allocation failures outside
`lua_pcall`.
