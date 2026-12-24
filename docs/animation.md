# Animation & Skinning LLD — Phase 9a

Low-level design for Charter §16 and roadmap [Phase 9a](./roadmap.md#phase-9a--animation--gpu-skinning).
State machines, blending, root motion, clip events and IK are Phase 9c
([gameplay.md §6](./gameplay.md#6-animation-g2)).

## 1. Scope and stages

| Stage | Content | Verified by |
| :--- | :--- | :--- |
| A0 | `engine/animation` on ozz-animation; cooked skeletons, skins, clips and vertex influences | CPU tests |
| A1 | Renderer: GPU skinning, per-instance BLAS refit and rebuild, motion vectors, culling bounds | GPU tests |
| A2 | `Animator` component, poses in `FrameBuilder`, replay and rollback, MCP and Luau access | CPU and GPU tests |
| A3 | Ghosting and pose-tracking gates, VLM gate, toon head frame, docs | Quality gates |

## 2. Pose evaluation (`engine/animation`, L1)

- **Library**: ozz-animation 0.17.0 (MIT), approved 2026-12-23. The runtime libraries are private to
  `engine/animation`; the cooker alone links the offline builders.
- **Determinism**: built with ozz's scalar reference maths (`OZZ_BUILD_SIMD_REF`) and without FP
  contraction. The SSE path uses `rcpps` and `rsqrtps`, whose results differ between AMD and Intel
  CPUs, so a pose would depend on the machine that replays it.
- **A pose is not state.** It is a pure function of the clip, the time and the skeleton. Snapshots,
  the state hash and replays hold only the `Animator` (§5) or `AnimationGraph`, which makes poses part of them
  (Charter §16) without storing any matrix. ozz caches the keys around the last sample and tells
  clips apart by address only, so every evaluation starts with an empty cache. The seek is bounded
  by key snapshots, which the cooker stores for every second of a clip.
- **API**: `AnimationSet::load(bytes)` reads a `.kanim`; `AnimationSet::evaluate(clip, seconds,
  loop, pose)` writes the model-space joint matrices, `rest(pose)` those of the file without a clip,
  `blend(samples, pose)` the weighted mean of several clips and `skinMatrices(skin, pose, out)` the
  palette of one skin. `reach` and `plantFeet` (`ik.hpp`) move limbs in a pose. `passedEvents` and `rootMotion` tell what a clip does between two times. No ozz type leaves the module.

## 3. Cooked data

- **`.kanim`** (`AssetType::Animation`), one per glTF file with a skin or an animation: the ozz
  skeleton, the skins (joint index and inverse bind matrix per skin joint) and the clips (name,
  duration, ozz animation, events, root track). Its layout belongs to `engine/animation`. ozz archives are read only after the manifest's content hash matched.
- **Skeleton**: the nodes that a skin names or an animation moves, and all their ancestors, so
  that static transforms above the root joint are kept. At most 1024 joints.
- **Clips**: ozz interpolates linearly. The cooker adds keys where that would leave the glTF curve:
  before a step, along cubic splines (60 per second) and within rotations wider than 10 degrees.
  Then it drops the keys whose loss moves no point 1 m away from its joint by more than 0.1 mm. ozz
  stores rotations with 15 bits per component, an error of about 4e-5 rad per joint.
- **Rigid parts under a node that a clip moves** become skinned parts whose vertices have a single
  influence. The vertices are baked at rest as before, and the inverse bind matrix undoes that.
  Animated props and weapons in a hand then need no second path in the runtime.
- **Skinned parts** keep their vertices in the bind space of the mesh. glTF ignores the transform
  of a skinned mesh's node, and so does the cooker.
- **`.kmesh`** gains `gpu::SkinInfluence` per vertex: four joint indices and four weights as unorm16,
  renormalized to sum to 65535. `.kmodel` gains the `.kanim` GUID and `Part::skin`.
- **Head joint**: `"head": "<node name>"` in the meta of a model names the joint that carries the
  head of a character. It gets a skin of its own with one joint, whose bind pose is the one that the
  glTF skins give it, and `.kmodel` records its index. Its palette is then the turn of the head
  against the mesh as modelled, which the Face and Hair models shade in
  ([rendering.md §4.6](./rendering.md#46-key-light-of-toon-surfaces)). glTF does not mark a head, and
  only toon characters need one.
- **No LODs**: a skinned mesh is cooked as level-0 clusters and BLAS LOD0 in a single page. The
  cluster errors hold for the bind pose only. LODs for crowds need errors that survive the pose;
  they wait for a scene that measures the need.
- **Opt-out**: `"animation": false` in the meta of a model cooks every part rigid, for props whose
  clips a scene does not want to pay for.
- **Not supported**, and rejected with a message: animated morph targets, more than four influences
  (`JOINTS_1`), and a rigid part whose moving node is scaled to zero at rest.

## 4. Renderer (A1)

`FrameDesc::poses` holds the current and previous palettes; an `InstanceDesc` names one by index.
A mesh with influences requires a pose and any other mesh rejects one.

### 4.1 Passes

```text
AsyncCompute:  skin ──► refit_blas ──► build_tlas
                 │
Graphics:        └──► VisBuffer ... (overlaps the refit)      lighting (waits for the TLAS)
```

- **`skin`** runs once per frame with one dispatch per skinned instance (Charter §16). It writes the
  current vertices (`gpu::MeshVertex`, so that hit shading needs no new path), the previous
  positions, and a separate tightly packed copy of the current positions for the BLAS.
- **Why the copy**: buffers have one owning queue. With the copy, the refit reads a buffer that
  never leaves async compute, and the graphics queue takes the vertices as soon as `skin` is done
  instead of after the refit (Charter §12, async overlap).
- **Previous positions come from the previous palette**, not from last frame's output. Skipped
  frames, history resets and rollbacks then need no special case, and nothing persists between frames.
- **Source data** (bind-pose vertices, influences, LOD0 indices) lives in a second buffer per
  skinned mesh, owned by async compute.

### 4.2 Records

Every skinned instance gets a `MeshRecord` of its own, appended after the real meshes: a copy of the
mesh's record with `vertices` replaced and the new `prevPositions` set. All shaders reach vertices
through `meshes[instance.mesh]`, so rays, resolve, alpha tests and picks see the pose
without a change. `prevPositions`, null for rigid meshes, changes three places:
- the mesh shader and `resolve` take last frame's position from it for motion vectors;
- ReSTIR DI takes the previous position of an emissive triangle from it;
- the task shader replaces the meshlet's rest-pose sphere by the instance's sphere and skips the
  normal cone.

The record also holds the axes of the head, from `PoseDesc::headUp` and `headForward`; those of a
rigid mesh are +Y and +Z.

### 4.3 Bounds

`addMesh` computes one box per joint around the vertices it influences. A skinned vertex is a convex
combination of its joints' transforms of it, so the box around all transformed joint boxes contains
the posed mesh. The CPU evaluates it per instance and frame; culling, TLAS residency and the
translucent sort use the sphere around it.

### 4.4 BLAS

- One BLAS per skinned instance **and frame slot**, with `AllowUpdate`. A slot's structure is idle
  when the slot comes round, so a refit never waits for the previous frame's rays. The cost is a
  second structure per character.
- The structures belong to the mesh: its n-th instance of a frame takes the slot's n-th structure.
  All of them have the same triangles, so any one can be refit to any instance, and instances need
  no identity from frame to frame. Structures beyond the instance count are destroyed.
- The first use builds; later frames refit the structure from two frames earlier.
- **Rebuild policy**: a refit keeps the tree of the pose it was built in, and traversal slows down
  as the pose moves away. Each structure is rebuilt after 32 refits *(calibrate)*, staggered over
  instances (the n-th starts n refits ahead) so that a crowd does not rebuild in one frame.
  `GpuStats` reports refits and builds.
- One scratch buffer of at least 16 MiB, kept between frames, serves all refits; more work than fits
  runs in several passes.
- Skinned instances trace LOD0 and stay in the TLAS.

## 5. Runtime (A2)

- `Animator { clip, time, previousTime, speed, playback, rootMotion }`: `clip` names a clip of the entity's
  model, empty is the rest pose. The tick adds `speed / 60` to `time`, a double in seconds that is
  wrapped (`Loop`) or clamped (`Once`) at evaluation only.
- Without an `Animator`, a model with a skeleton shows its rest pose. So does a clip name that the
  model lacks, with one warning: a script may write any name, and that must not stop the frame. The
  MCP tools know the assets and reject such a name.
- **Interpolation**: the renderer shows the time between `previousTime` and `time` (Charter §6.2).
  The tick writes `previousTime`. Every write of another clip or time, by a command or a script,
  sets it to the new `time`, so a seek or a clip change never blends across.
- `AssetLibrary` loads the `.kanim` of a model with it. `FrameBuilder` evaluates one pose per
  animated entity and passes one palette per skin. It keeps the palettes of the last frame it
  returned for motion vectors, as it does for placements.
- A model with a head joint points the head axes of all its poses along it.
- Scripts write the component with `kagami.set`, MCP with `animator_set`; both show up in the
  journal, the snapshot and the state hash like any other component.

## 6. Gates

| Gate | Check |
| :--- | :--- |
| G-pose | The digest of 256 poses equals a committed value on every compiler of the CI matrix, and a pose does not depend on what was evaluated before |
| G-replay | Snapshot → tick → rollback restores the state hash and the palettes; the replay session animates |
| G-once | The executed graph has one `skin` pass, and `GpuStats` counts one dispatch per skinned instance |
| G-track | A posed part casts its shadow and shows its reflection where the pose is, not at the bind pose |
| G-rebuild | Structures are rebuilt on schedule, and refit and rebuilt frames render the same image |
| G-head | A toon face turned by its joint matches the CPU evaluation in the frame of the joint |
| G-ghost | A swinging limb with its shadow and reflection, under Temporal + TAAU at three render scales: LDR-FLIP against Converge of the same pose exceeds that of the held limb by at most 0.02. Without motion vectors it is higher than with them |
| G-vlm | A multimodal model inspects motion, shadow and reflection captures (`gallery_animation`, [rendering.md §15](./rendering.md#15-optical-gallery-and-vlm-gate)) |
