# Data Model LLD — Schema, ECS, Cooker (Phase 5a)

Low-level design for Charter §19 (scene data, schema) and §20 (assets). The roadmap entry is
[Phase 5a](./roadmap.md#phase-5a--schema-ecs--cooker).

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
  `parallelFor` over chunks. Structural changes go to per-system command buffers, applied after
  the schedule in system order. The result equals serial execution in registration order.
- **Snapshot / rollback.** A snapshot is a deep copy of the storage (entity table, free list,
  archetypes, chunk bytes, resources). Rollback swaps it back, and the result is byte-identical.
- **State hash.** XXH3-64 over the canonical stream: resources in schema order, then entities
  sorted by id, each serialized with the generated writer. The hash does not depend on chunk
  placement.

## 3. Scenes

- **Source.** JSON `*.scene.json` with `"schema_version"`, `"resources"` and `"entities"`
  (`{"id", "components": {"Transform": {...}}}`).
- **Migrations.** `runtime/src/scene_migrations.cpp` holds a chain of JSON-DOM rewrites, one per
  version step. v1 is the Mirror-0 flat shape: entity-level `name`, `transform`, `light`
  (`type`: `directional|spot|rect`, snake_case keys), `spin`, `asset` (a library name), and
  top-level `camera` and `environment`. v2 moves entity members under `components`, the camera
  and environment into `resources`, and maps an asset name `n` to `deriveGuid(null GUID, n)`.
- **Cooked.** A `.kscene` file: magic `KSCN`, the schema version, then the registry's canonical
  stream (§2), so loading restores entity handles, generations and the free list exactly. A
  version mismatch is an error that asks for a re-cook. The runtime loads cooked scenes only.

## 4. Cooker (`tools/cooker`) and manifest

- **Sources.** Every asset is a sidecar `<name>.meta.json` holding its `"guid"`, optionally a
  `"source"` file name and import settings (`"role"`: `color|data|hdr` for textures). Without
  `"source"` the meta describes the file `<name>` beside it; with it, the file is looked up beside
  the meta and then on the `--search-path` directories (content too large to commit, such as
  the Mirror-0 sample models). Kinds by extension: `.glb` (embedded buffers and images),
  `.procmesh.json` (a recipe: `shape` = `room|box|sphere|plane|panel` with its parameters and a
  `material`; generated by the runtime's procedural builders), `.png|.jpg|.hdr` and
  `.scene.json`. A meta without a valid GUID is an error whose message suggests a fresh UUIDv4;
  unknown keys and wrongly typed values in metas and recipes are errors too (absent ones take
  their defaults). The cooker never writes into the source tree.
- **Identity.** Sub-assets get GUIDs derived as XXH3-128 of the parent GUID and the sub-asset
  path (`part/<i>`, `image/<i>/<srgb|linear|hdr>`), so they are stable across re-cooks. Each
  manifest entry also carries a debug name: the meta's file stem, `<stem>/<sub-path>` for
  sub-assets.
- **Cache key.** XXH3-128 over `kCookerVersion`, the meta bytes and the source bytes. Cooked
  artifacts are stored content-addressed in `<out>/data/<hash>.<ext>`, so unchanged outputs of a
  changed source are not rewritten. `<out>/cookdb.bin` maps each meta to its key and outputs; a
  missing, older or corrupt database only costs a full re-cook. A re-cook hashes every source
  and skips those whose key is unchanged and whose outputs exist. `CookStats` counts hits,
  misses, removed sources, failures and written files. A source that fails keeps its previous
  outputs in the manifest. Two sources producing one GUID abort the publish. Files in `data/`
  that the new manifest no longer references are deleted.
- **Outputs.**
  - `.kmesh`: LOD0 vertices and indices (vertex cache and fetch optimized); meshlets
    (`gpu::Meshlet`, meshoptimizer); the cluster LOD hierarchy (meshoptimizer `clusterlod.h`:
    clusters with own and parent bounds and error, by level); and BLAS LOD index sets at ½ and ¼
    triangles.
  - `.ktx2`: BC7 (sRGB for color, UNORM otherwise) or BC6H (HDR), full mip chain built in linear
    space, encoded with CMP_Core. The KTX2 container is written and read in-house (no
    supercompression).
  - `.kmodel`: bounds, materials (texture GUIDs) and parts (mesh GUID + material index).
  - `.kscene`: see §3. Its manifest dependencies are the models its entities reference.
- **Manifest.** `<out>/manifest.bin` holds `ManifestEntry {guid, type, dependency range,
  contentHash, size, path, name}` sorted by GUID, then the dependency GUID list. Runtime lookup
  goes through the GUID (the name serves tools and logs). Phase 10b bundles are a filtered copy
  of the manifest plus the files it references, with no change to lookup.
- **Watching.** `kagami_cook --watch` polls a recursive `platform::FileWatcher` (inotify;
  `FindFirstChangeNotificationW` on Windows), waits until changes settle for 200 ms, re-cooks,
  and rewrites the manifest atomically (write temp, rename).

## 5. Runtime assets and hot reload

`runtime::AssetLibrary::open()` reads a cook output's manifest. `load(guid)` and `loadScene(guid)`
read artifacts by GUID, check each against its manifest size and content hash, and upload meshes
(with their cooked meshlets), BC textures (deduplicated by content hash) and materials to the
renderer. `reload()` is called at the frame boundary: when the manifest's modification time
changed it re-reads the manifest and re-uploads every resident model whose content hash, or a
dependency's, changed; the frame builder draws the new parts from the next frame on. Scenes are
not hot-reloaded. The renderer has no resource removal yet, so replaced GPU resources stay
allocated until shutdown, a development-only cost. The engine never links the cooker.

The Mirror-0 runtime glTF path and the hard-coded room setup are removed. The room and plinth
are procmesh recipes, the four sample models are metas with a `"source"` found on the search
path, and the layout is `assets/mirror0/mirror0.scene.json`. The `kagami_mirror0_assets` target
cooks them for the viewer; the `assets.mirror0.cook` ctest fixture does so for the GPU suites
(skipped without a device, so hosted CI never runs a cold cook).
