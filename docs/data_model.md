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
Scene JSON reading and writing is a generic walk over these tables (`runtime/src/scene_json.cpp`).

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

- **Identity.** Every source file has a sidecar `<file>.meta.json` holding its GUID (UUIDv4 from
  the OS random source) and import settings. Sub-assets (meshes, textures and materials inside a
  glTF) get GUIDs derived as XXH3-128 of the parent GUID and the sub-asset path, so they are
  stable across re-cooks.
- **Cache key.** XXH3-128 over the source bytes, the meta file, the settings and
  `kCookerVersion`. Cooked artifacts are stored content-addressed in
  `<out>/data/<hash>.<ext>`. `<out>/cookdb.bin` maps each source to its key and outputs. A
  re-cook hashes every source and skips those whose key is unchanged. `CookStats` counts hits
  and misses.
- **Outputs.**
  - `.kmesh`: LOD0 vertices and indices; meshlets (`gpu::Meshlet`, meshoptimizer); the cluster LOD
    hierarchy (meshoptimizer `clusterlod.h`: clusters with bounds and error, grouped by level);
    and BLAS LOD index sets at 1, ½ and ¼ triangles.
  - `.ktx2`: BC7 (sRGB for color, UNORM otherwise) or BC6H (HDR), full mip chain built in linear
    space, encoded with CMP_Core. The KTX2 container is written and read in-house (no
    supercompression).
  - `.kmodel`: parts (mesh GUID + material), with materials referencing texture GUIDs.
  - `.kscene`: see §3.
- **Manifest.** `<out>/manifest.bin` holds sorted `ManifestEntry {guid, type, contentHash, path,
  size, dependencies}`. Runtime lookup goes only through the GUID. Phase 10b bundles are a filtered
  copy of the manifest plus the files it references, with no change to lookup.
- **Watching.** `kagami_cook --watch` re-cooks on `platform::FileWatcher` events (inotify,
  `ReadDirectoryChangesW`) and rewrites the manifest atomically (write temp, rename).

## 5. Runtime assets and hot reload

`runtime::AssetManager` opens a manifest, loads cooked artifacts by GUID, and uploads them to the
renderer. It watches the manifest file. A change is staged off-frame (read and parse), and
`applyPendingReloads()` swaps renderer meshes, textures and materials at the next frame boundary.
Replaced GPU resources retire after `kFramesInFlight`. The engine never links the cooker. The
Mirror-0 runtime glTF path (`runtime/src/gltf.cpp`) and the procedural scene setup are removed:
the room, its sample models and its layout are cooked from `assets/mirror0/`.
