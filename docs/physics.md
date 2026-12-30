# Phase 8b LLD — Tier 1 Physics Completion

Status: **final** (scope signed off in the roadmap; details decided by the maintainer's agent, owner review open) · 2026-12-22 · Charter §4, §15, §19, §21 · roadmap Phase 8b

This document fixes the design, data formats, gates and milestones of Phase 8b. It extends
[data_model.md §6](./data_model.md#6-physics-and-replay), which stays the reference for ids, rollback
and replay. Thresholds marked *(calibrate)* are set from the first measurement of the milestone that
builds them and then frozen here.

## 1. Scope and Starting Point

**In scope**: everything listed under roadmap Phase 8b, on the pinned Jolt v5.7.0, with no new
dependency.

**Out of scope**: vehicles, fracture, soft bodies, automatic convex decomposition, breakable joints,
height fields, streaming of colliders by distance, Tier 2 GPU simulation, and Luau event *callbacks*
(Phase 9c; 8b lets scripts read the events of the last step).

**Starting point** (main at c806964):

| Today | Replaced by |
| :--- | :--- |
| Box, sphere and capsule centered on the entity | Also cooked mesh, hull and compound colliders, with offset, rotation and scale (§3) |
| Two fixed layers, moving and non-moving | 15 groups and a mask per body (§2.2) |
| Friction and restitution per body | Also a material asset, per triangle on meshes, with a surface tag (§3.4) |
| No contact information leaves Jolt | Sorted enter, stay and exit events in the simulation state (§4) |
| Characters are invisible to bodies, sensors and each other | Inner bodies (§5) |
| No joints | Fixed, hinge, slider and distance joints (§6) |
| One closest-hit ray and a box overlap that allocate | Filtered rays, sweeps and overlaps into caller memory, also from Luau (§7) |

**Invariants kept from Phase 5b.** Components are the configuration truth; the physics world holds
step state only. Every id is chosen by Kagami. Rebuilding from a snapshot gives the bytes of the
original run. Jolt types stay private to `engine/physics/src`. Results that leave a step are sorted by
entity, never in the order Jolt's threads produced them.

## 2. Bodies

### 2.1 Fields

`RigidBody` gains these fields. Every default reproduces today's behavior.

| Field | Type, default | Meaning |
| :--- | :--- | :--- |
| `role` | `Solid` \| `Sensor` | A sensor reports contacts and pushes nothing |
| `sweep` | `Discrete` \| `Linear` | `Linear` is Jolt's `LinearCast` CCD; dynamic solid bodies only |
| `linearDamping`, `angularDamping` | `float`, 0.05 | 1/s, in [0, 1000] |
| `gravityFactor` | `float`, 1 | In [−1000, 1000] |
| `lockedAxes` | `uint32`, 0 | Bits 0–2 lock translation along world X, Y, Z; bits 3–5 lock rotation. All six is an error: use `Static` |
| `groups`, `collidesWith` | `uint32`, 1 and 0x7FFF | §2.2 |
| `reportContacts` | `uint32`, 0 | 1: contacts of this solid body are reported (§4). Sensors always report |
| `material` | `guid`, null | §3.4; null uses `friction` and `restitution` |
| `collider` | `guid`, null | The cooked collider of `ShapeKind::Collider` (§3) |
| `offset`, `offsetRotation` | `float3`, `quat` | The shape's place in the entity frame |
| `shapeScale` | `float3`, 1 | Scale of a cooked collider. `Transform.scale` still does not apply |

`offset` and `offsetRotation` also apply to primitives. `Transform` stays the entity's origin, whatever the
center of mass. Fields that a motion type cannot use are errors, not silently ignored: `Linear`,
`lockedAxes` and a `Dynamic` sensor (a trigger volume is `Static` or `Kinematic`).

**Ranges.** Jolt's broad phase uses single precision and gives up at 1e15 m, so values from outside are
bounded where they enter: positions, world anchors and query origins and lengths by 1e9 m
(`physics::kMaxCoordinate`), offsets and local anchors by 10 km, friction by 1,000, character speeds by
1,000 m/s, joint limits and motor targets by 1e6, motor limits by 1e15.

**Capacities and overflow.** Jolt's preallocated solver buffers derive from `WorldDesc::maxBodies`
(16,384 in `runtime`): `maxBodyPairs = max(4 * maxBodies, 1024)` (65,536 by default),
`maxContactConstraints = max(2 * maxBodies, 512)` (32,768 by default) and a per-step temp allocator
of `clamp(1 KiB * maxBodies, 1 MiB, 128 MiB)` with malloc fallback on transient spikes. If a step
overflows the body-pair, contact-constraint or manifold cache, `physics::World::step` returns an
error instead of aborting; `runtime::World` pauses simulation (`paused_ = true`) and records
`World::physicsError()` so dropped contacts cannot break multi-threaded determinism (Charter §4).
Diorama keeps a separate physics stop from its menu pause, returns to the title without saving the
failed state, and resumes only after a successful new game or load. Unattended Diorama and animated
Mirror-0 runs return the first physics error before rendering the failed tick.

### 2.2 Collision groups

Two bodies collide iff `(a.groups & b.collidesWith) != 0 && (b.groups & a.collidesWith) != 0`. There are 15
groups. Characters carry the same two fields, and queries take a mask that is tested against `groups`.

Jolt's `ObjectLayer` is built with 32 bits (`JPH_OBJECT_LAYER_BITS=32`): 15 bits of groups, 15 of the
mask and one *moving* bit that selects the broad-phase tree. Kagami supplies the three filter classes;
they are pure functions of the two layers, so no table has to be saved. Group names are content and stay
out of the engine until an application needs them.

### 2.3 Contacts with internal edges

Cooked meshes store which edges are active (Jolt, 5° threshold), and bodies with a mesh collider set
`mEnhancedInternalEdgeRemoval`, which covers both bodies of a pair. Primitive-only pairs do not pay for it.

## 3. Cooked Collision

### 3.1 Authoring

A `.glb` or `.procmesh.json` meta may carry a `"collision"` object:

```json
"collision": {
  "mode": "mesh",
  "nodes": "COL_",
  "materials": { "Floor": "<GUID of a .physmat.json>" }
}
```

- `mode`: `mesh` (triangles), `hull` (one convex hull) or `compound` (one hull per glTF node).
- `nodes`: optional name prefix. Only matching nodes make the collider, and the render model skips them.
  Without it, the collider is made from the render geometry.
- `materials`: glTF material name to physics material. The name rules are those of `"toon"`. A hull takes
  one material; a compound takes one per hull.

The collider is a sub-asset, `collision`, of the source, so its GUID is derived and stable. A source with
`"collision"` still produces its model. Entities reference the collider explicitly in `RigidBody`.

### 3.2 Format

`.kcol` is a `FileHeader`, then a `cooked::ColliderHeader` {Jolt format tag, material-slot count}, the
material-slot GUIDs (null: the surface of the body), then Jolt's binary shape stream
(`Shape::SaveWithChildren`). Kind and bounds come from the loaded shape, so the header does not repeat them.

**Why Jolt's stream and not neutral triangles.** The mesh tree, active edges and hull faces are the
expensive and failure-prone part, and cooking exists to do that work offline. The cost is that a collider
belongs to one Jolt version. The format tag is that version, it enters the cook key of the sources with
`"collision"`, and the loader rejects any other tag with a message that asks for a re-cook. Jolt's reader is not hardened, so a file is parsed only after its content hash matched the
manifest. Tier 2 can still read triangles back through the shape interface.

Jolt stays private: `physics::cookMeshCollider` and `cookHullCollider` return the bytes and `tools/cooker`
links `kagami::physics`. The cooker logs the derived GUID of each collider for authors. The build is single-threaded per source and must be byte-identical across runs.

**Rejected while cooking**: vertices that are not finite or lie beyond 10 km; no triangle left after removing degenerate ones; a hull
whose points are coplanar or thinner than 1 mm; a hull source above 65,536 points (a hull itself holds
at most 256 vertices, and the cooker reports the hull's error against its source points); more than 32
material slots in one mesh (Jolt's limit).

### 3.3 Loading and lifetime

`runtime::SimulationLibrary` maps GUIDs to immutable shapes and materials, one per asset, shared by every
body and every `World`. It opens a manifest and needs no renderer. A command or scene that names an asset
loads it synchronously if it is not resident, so the result never depends on I/O timing. A missing or
rejected asset fails that command or scene load.

`World::create` takes the library; null is a library without assets. The library must outlive the world.
**Colliders are not hot-reloaded into a running world**: swapping a shape between two ticks would be an
edit outside the journal. A changed collider applies when the scene is loaded again.

A snapshot lists the GUID and content hash of every collider and material its registry names, and of the
materials in the contact events of the last step, whose bodies may be gone; restoring it loads those. Restoring
against other content fails before Jolt reads anything, so a stale `.krpl` reports the asset instead of a
diverging hash. An asset that only a later journaled command names is not in that list; if it changed, the
replay reports a diverging hash.

**Scale.** `shapeScale` wraps the shape in a `ScaledShape` with the entity's offset. Rejected at the
boundary: a zero, negative or non-finite component, a component outside [1e-3, 1e3], and a scaled size
outside [1 mm, 10 km] along any axis. Node transforms are baked into the hulls of a compound, so no scale can
shear it. Primitives take no scale: a sphere has a radius.

**Mesh colliders** are for static and kinematic solid bodies. `Dynamic` with a mesh is an error, and so is a
mesh `Sensor`: a mesh is a surface without an inside, so a body within it would not be reported. Jolt has no
mesh-against-mesh test; `World::overlaps` of a mesh body skips other mesh bodies.

### 3.4 Materials

`<name>.physmat.json` holds `friction`, `restitution` and `surface` (a name of at most 63 bytes, for
9b's impact and footstep sounds), and cooks to `.kphysmat`. A collider's slots and `RigidBody::material`
name it by GUID; the values are read at load, not baked into the shape.

For a contact, the material is the sub-shape's slot, else the body's `material`, else the body's own
`friction` and `restitution`. Combination stays Jolt's default: the geometric mean of the frictions and
the larger restitution, now per sub-shape through the combine functions.

Jolt does not restore material pointers inside a `CharacterVirtual`. Kagami never reads those pointers:
surfaces are always looked up from the body and sub-shape id, so there is nothing to re-bind.

## 4. Contact Events

### 4.1 Contract

After each step the world exposes one buffer of `ContactEvent`s:

| Field | Meaning |
| :--- | :--- |
| `a`, `b` | Entities as packed handles, `a` < `b` |
| `bodyA`, `bodyB` | Their bodies when they last touched |
| `phase` | `Enter`, `Stay` or `Exit` |
| `sensor` | Whether either body is a sensor |
| `point`, `normal` | World space, of the deepest contact: the center of its area, and the normal from `a` to `b`; zero for `Exit` |
| `impulse` | N·s along the normal, estimated; `Enter` of solid pairs only |
| `materialA`, `materialB` | GUIDs of the physics materials at that contact, or null; `SimulationLibrary` gives their surface names |

A pair is reported when either body is a sensor or has `reportContacts`. One pair gives one event per
step, however many sub-shapes touch. The buffer is sorted by (`a`, `b`).

The impulse is Jolt's `EstimateCollisionResponse` on the velocities before the solver runs, because Jolt
does not report solved impulses. It ignores other contacts of the bodies, so it suits sounds and damage
thresholds, not force measurement. When several parts of a pair hit at once, the event has the largest of
their estimates: each one assumes that it stops the bodies alone, so a sum would exceed the momentum.

### 4.2 Touching is state

Jolt drops the contacts of a body when it falls asleep. Forwarding its callbacks would report `Exit` for
a crate resting on a pressure plate. Kagami therefore keeps the touching pairs itself:

1. During the step, the listener appends (pair, sub-shapes, depth, point, normal, impulse) to one
   buffer without a lock; pairs that do not report never reach it. The buffer keeps its largest size, and
   contacts beyond that wait in a second one under a mutex until the end of the step.
   Solid surfaces count as touching when they are within 1 mm, or will be within the step at their
   velocities before the solver. The second case is the impact itself: Jolt stops a body at the
   surface in the step in which it would arrive, so one step later its speed is gone. Resting crates
   keep a gap below 1e-7 m, so 1 mm is far from their noise. A sensor has no solver and
   counts overlap only.
2. After the step the buffer is sorted by pair, then depth, then sub-shapes. The first contact
   represents the pair, so the result does not depend on the worker count.
3. A pair touches if the step reported it, or if it touched before and neither body was active at the
   start or the end of the step.
4. Comparing with the previous buffer gives the phases. A pair whose entity or body is gone exits once.
   `BodyDesc::user` holds the entity, so replacing a body (`SetRigidBody`) keeps its pairs.

The buffer is part of the physics state: scripts read it in the next tick (§7.2), and the next step needs
it for the phases. It is saved, hashed and restored like the rest.

`World::contacts()` returns the buffer. Static-against-static pairs never report; a `Static` sensor sees
moving bodies and characters.

## 5. Characters

- **Inner body.** Each character gets a kinematic capsule body with its groups and mask, in a body slot
  that Kagami allocates and saves like any other. Bodies, sensors and queries see it. The MCP placement
  tools look past characters, which walk on. Jolt places this body without a velocity, so a crate can
  fall asleep on a character's head; a character that moves, shrinks, teleports or goes therefore wakes
  the bodies around its old place.
- **Loads.** What falls on a character rests on its inner body, 2 cm inside the padding that
  `CharacterVirtual` keeps around itself. Jolt would push the character out of it, down into the floor,
  and no movement satisfies both: a character with a crate on its head could not walk. Dynamic bodies
  that press from above therefore do not push a character. It walks away under them, and a jump throws
  only light ones. From the side, a dynamic body still pushes a character along, as Jolt does.
- **Character against character.** Characters collide with each other's inner bodies, in id order, using
  the positions of the current step. This uses the broad phase, unlike Jolt's
  `CharacterVsCharacterCollisionSimple`, which tests all pairs. A character blocks another and does not
  push it.
- **Contacts.** Ground and wall contacts of characters come from `CharacterVirtual` after its update,
  because a kinematic body reports nothing against static ones. They enter the merge of §4.2 like others.
  `Character::reportContacts` enables them. A surface counts as touched when Jolt's controller collided
  with it, and the depth is measured from the padding. The impulse of an `Enter` stops the character,
  taken as 70 kg (Jolt's default mass), at the velocity it asked for.
- **Resize.** `CharacterInput::halfHeight` requests a capsule (0: the `Character`'s own). The change
  happens at the feet and only if the new capsule fits; otherwise the character keeps its size and tries
  again each tick, so standing up under a table waits for room. A smaller capsule lies inside the larger
  one and always fits. The current size is step state: a rollback recreates the capsule at the saved size
  before Jolt restores its own state.
- **Facing.** `CharacterInput::facing` is a horizontal direction; a nonzero one sets the yaw of the
  `Transform` on that tick and stands the character upright. Turning speed belongs to the controller
  above. The rotation comes from half-angle formulas, so it needs no trigonometric function, whose
  result could differ between platforms.
- **Queries of state.** `World::characterState(entity)`: ground state, ground entity, normal, surface,
  velocity and current half height. The velocity is what the tick tried to move at. The surface is looked
  up from the ground body and sub-shape, because Jolt does not save the material pointer.

## 6. Joints

### 6.1 Component

`Joint` is a component of its own entity, so a body can have any number of joints.

| Field | Meaning |
| :--- | :--- |
| `kind` | `Fixed`, `Hinge`, `Slider`, `Distance` |
| `a`, `b` | Entities with a `RigidBody`; `b` null attaches to the world |
| `anchorA`, `axisA`, `normalA`; `anchorB`, `axisB`, `normalB` | The joint frame in each body's entity space (world space for a null `b`) |
| `limitMin`, `limitMax` | Radians (hinge, within ±π) or meters; `min > max` is free, otherwise a hinge or slider needs `min <= 0 <= max`, not both 0 (Jolt measures from where the frames meet). A distance joint needs `0 <= min <= max` |
| `motor` | `Off`, `Velocity`, `Position` (hinge and slider) |
| `motorTarget`, `motorLimit` | rad/s, m/s, rad or m (clamped to the limits); maximum torque (N·m) or force (N) |
| `frequency`, `damping` | Spring of the position motor, which needs more than 0 Hz, and of a distance joint's limits, where 0 Hz is rigid |
| `collideConnected` | 0: the two bodies do not collide |

Both frames are stored in local space, so a joint does not depend on where its bodies were when it was
created. The MCP spawn tool (P5) may instead give one world-space anchor and axis; it derives the local
frames once, and the journal stores those. The axes and normals need not be unit vectors or
perpendicular, only not parallel. Angles and positions are those of `a` as seen from `b`.

A constraint exists exactly while both entities have bodies and one of them is dynamic; otherwise the
`Joint` is inert. `SpawnEntity` and `SetJoint` reject a joint that could not act. `SetRigidBody` may make
one inert (both bodies static, say) and act again later. Scenes may hold inert joints. Removing an entity
clears `a` and `b` of the joints that name it: a scene file writes a dangling entity as 0, which for `b`
would mean the world.

A limit acts once it is reached, so a joint can pass it by the distance it moves in one tick before it is
brought back.

### 6.2 Determinism

Jolt orders constraints by priority and then by their index in the manager, which changes when another
constraint is removed. A rebuild in entity order would then solve in a different order. Therefore each
constraint takes its joint's entity index as a unique `mConstraintPriority`, and Kagami saves each
constraint's state itself, in entity order, instead of through `EStateRecorderState::Constraints`. The
entity index is the joint's id in `physics::World` as well, so no ids are allocated or mapped.

`collideConnected` is a sorted set of body pairs that the contact validation rejects. Jolt caches its
decision per pair, so adding or removing a joint of such a pair marks both bodies fresh (data_model.md
§6).

Changing a joint wakes its bodies. A change of motor fields only keeps the solver's impulses; any other
change recreates the constraint. A velocity motor with a nonzero target, and a position motor more than
1e-3 rad or m from its target, keep their bodies awake. Teleporting a body drops the impulses of its
joints.

A joint to the world holds a static body of its own at `anchorB`, outside the broad phase and the body
slots. Jolt keeps local anchors as floats, so anchors relative to its shared world body at the origin
would be 8 mm apart at 100 km.

A sweep of a character (stairs, sticking to the floor) starts inside other bodies now and then, for
example under a falling crate. Jolt reports each of them at fraction 0 and `CharacterVirtual` kept the
first, in the order of the broad-phase tree. `cmake/KagamiPatchJolt.cmake` breaks such ties by body id.

## 7. Queries and Bindings

### 7.1 Engine

`castRay`, `castShape` and `overlapShape` allocate nothing; the all-hits forms (`castRayAll`,
`castShapeAll`) and `overlapShape` write to a caller's span. A `QueryFilter` holds the group mask, whether
sensors count (default no), whether characters count (default yes) and the entities to ignore.

- Closest form: one hit. All-hits form: sorted by distance, then entity (generation, then index), one hit
  per entity. When the span is too small the nearest hits are kept and the total is returned.
- Hits carry entity, position, normal, distance and material. The normal points out of the surface that
  was hit, and for the back of a mesh triangle toward the ray.
- `castShape` takes a primitive, a start pose and a displacement. A shape that starts inside another, or
  touching it, reports distance 0.
- `overlapShape` also takes a cooked collider, and a tolerance: how deep a body may sink in before it
  counts. The entities come in ascending order.
- Results do not depend on the broad-phase tree, which a rollback does not reproduce. The tree only
  proposes bodies, for a box a little larger than the query; every proposed body is then tested exactly
  and alone, and ties are broken by entity.

Characters are now reported as well. Callers that relied on their absence (MCP layout validation) mask
them out through the filter.

### 7.2 Luau

| Function | Meaning |
| :--- | :--- |
| `kagami.raycast(origin, direction, distance, filter?)` | Closest hit or `nil` |
| `kagami.sweep(shape, origin, displacement, filter?)` | Closest hit or `nil` |
| `kagami.overlap(shape, position, filter?)` | Up to 64 entity ids, in order |
| `kagami.contacts(id)` | This entity's events of the last step |
| `kagami.character(id)` | §5 state, or `nil` |
| `kagami.impulse(id, impulse, point?)` | Buffers a world-space linear impulse for the next step |
| `kagami.angular_impulse(id, impulse)` | Buffers a world-space angular impulse for a dynamic body |
| `kagami.body_velocity(id)` | Reads a rigid body's world-space `{linear, angular}` velocities |
| `kagami.turn_body(id, yaw)` | Tries a world-space yaw in radians, rotating both velocities along with the body |
| `kagami.copy_body_form(id, source)` | Tries to copy another body's collider, density, friction and model while retaining the target's pose and velocities |

- A hit is `{id, position, normal, distance, surface}`; `surface` is absent without a named material.
- A shape is a table with the `RigidBody` shape fields: `shape` (`Box`, `Sphere`, `Capsule`),
  `halfExtents`, `radius`, `halfHeight`.
- A filter is `{groups, sensors, characters, ignore}`; `ignore` is an id or a list of at most 64.
- A contact is `{id, phase, sensor, position, normal, impulse, surface}`, seen from the entity asked about:
  `id` and `surface` are the other's, and the normal points toward it.
- A character is `{ground, groundId, groundNormal, velocity, halfHeight, surface}`.
- An impulse is at most 1e9 N·s and acts within 10 km of its dynamic body. An angular impulse
  is at most 1e9 N·m·s.
- A turn is at most 0.1 radians. Turning and copying a form require a dynamic target and return
  false when the resulting shape overlaps a body in its collision mask by more than 2 cm.
  A form change requires both entities to have a model and the target to be unanimated.
  The target keeps its collision groups, motion policy and model visibility. Copying a form
  preserves velocities, not mass
  or angular momentum when inertia changes. A handler can queue a single pose change for a body.
  Placement checks and velocity reads see the committed physics state, not other pending commands.
  Body commands commit when the handler returns successfully.

`kagami.set` accepts `CharacterInput` and the `motor`, `motorTarget`, `motorLimit`, `frequency` and
`damping` fields of a `Joint`. Setting them to the values they have wakes nothing. Queries see the bodies
as the last step left them.

Each query is charged against the safepoint budget, so a script cannot stall a tick with rays: 100
safepoints plus one per four bodies of the world, twice that for sweeps and overlaps, and 200 per body that
overlaps. Charging the bodies visited would be fairer, but their number depends on the broad-phase tree, and
a script stopped by its budget must stop at the same query in a replay. On the reference machine (release
build) a safepoint takes 3.5 ns; a ray costs 45 of them in an empty world, 150 in one of 1,000 separate
boxes and 2,500 when it grazes a layer of 10,000; an overlap costs about 200 per body found.

### 7.3 MCP

Schema-generated tools follow the components: `joint_set`, `character_set`, the new `rigid_body_set`
fields, and spawning with a collider or joint. `character_set` is the journaled command `SetCharacter`: it
replaces the capsule where it stands and keeps its velocity and crouch. `query_raycast` and `query_overlap`
gain the filter; `query_sweep` and `physics_contacts` (the events of the last step, at most 256) are new.
Entity fields of a joint are given by unique name or id. `entity_spawn` also takes `joint_frame`
`{anchor, axis?, normal?}` in world space, from which it computes the anchors and axes of both entities. Layout tools use a cooked collider's bounds as the extent of its entity.

## 8. Formats and Versions

- `components.json`: each milestone that adds fields bumps the version once; the migrations only fill
  defaults.
- `cooked.json`: `AssetType::Collider` and `AssetType::PhysicsMaterial`, with P1.
- `.krpl`: a new version with P0 (bodies), P1 (the collision assets of the start snapshot), P2 (events), P3 (inner bodies), P4 (constraints)
  and P5 (`SetCharacter`). Old sessions ask for a re-record, as before.

## 9. Gates

CPU only; every preset builds without warnings, and ASan and TSan run with Jolt's allocators disabled.

| Gate | Test | Pass |
| :--- | :--- | :--- |
| P-cook | every collider kind, cooked twice and re-cooked | byte-identical; the second run hits the cache for all; each rejected input of §3.2–§3.3 fails with a message naming its source |
| P-edge | a sphere (r 0.25 m) and a box roll and slide at 5 m/s over a flat floor of 2 × 64 × 64 triangles | vertical velocity stays below 0.087 m/s (5 m/s · sin 1°). Jolt keeps a contact normal within 1° of the face normal, so that is the bound of its correction. Measured: 0.018 m/s with edge removal, 0.134 m/s without, 2e-6 m/s on a single box floor |
| P-ccd | a 0.1 m sphere at 50 m/s against a 0.05 m mesh wall, 64 offsets and angles | no tunnelling with `Linear`; the same scene tunnels with `Discrete` |
| P-events | crates, sensors, sleepers, teleports, removals, compound and mesh contacts | event buffers identical on 0, 1 and 4 workers and across rollback; no `Exit` when a body falls asleep; exactly one `Exit` for a removed one |
| P-character | sensors, moving bodies, two characters meeting, crouching under a beam, facing | enter and exit events arrive; characters do not interpenetrate more than 2 cm; the capsule grows only once there is room |
| P-joint | a motorized hinge door and a slider platform carrying a character, 600 ticks | within 1 mm at the origin and at (100 km, 0, −100 km); limits hold within 1e-2 rad or m; removing any joint leaves the others bit-identical to a rebuild |
| P-query | rays, sweeps and overlaps against brute force; a counting allocator | same hits in the same order, also after a rollback; no allocation |
| P-replay | the 36,000-tick probe with every feature of this phase (6,000 ticks under sanitizers and in MSVC Debug builds), and its last tenth as a session that starts at `tick > 0`, both through `.krpl` | every per-tick hash equal in 3 processes; the probe fails when a part of its scene stays idle |
| P-perf | 1,000 dynamic boxes on a cooked mesh, 100 characters, events on | `kagami_physics_bench`, run by hand on a release build: step time reported; events for every body add at most 10 % and do not change the simulation. Measured on a 24-thread desktop, 1,917 pairs per step: 1.52 ms with 4 workers and 9 % more with events, 3.4 to 4.0 ms and 7 % without workers |

## 10. Milestones

| Milestone | Content | Gates |
| :--- | :--- | :--- |
| P0 | Collision groups, `RigidBody` fields without assets (role, CCD, damping, gravity, locked axes, offset) | P-ccd against a primitive wall |
| P1 | Collider and material cooking, `SimulationLibrary`, mesh, hull and compound bodies, scale | P-cook, P-edge, P-ccd |
| P2 | Contact events | P-events |
| P3 | Characters | P-character |
| P4 | Joints | P-joint |
| P5 | Queries, Luau, MCP | P-query |
| P6 | Extended replay probe, P-perf, external audit, docs | P-replay, P-perf |

The order is serial: every milestone changes the saved state, and P2 needs P1's sub-shapes. One branch and
one pull request per milestone.

## 11. Risks

| Risk | Mitigation |
| :--- | :--- |
| Jolt's shape stream changes with an upgrade | Format tag in the header and in the cook key (§3.2) |
| Contact callbacks on many threads leak ordering into the state | Merge by sorted keys, sums in sorted order; P-events compares worker counts |
| Reporting many resting contacts costs time | Reporting is opt-in per body; P-perf |
| Inner bodies change existing scenes: dynamic bodies now collide with characters | Intended, and called out in the changelog of P3; `collidesWith` switches it off |
| 15 groups are too few | One 64-bit layer type is not available in Jolt; revisit with a table-based layer if content needs more |
| The state grows with the event buffer | Only reported pairs are saved |
| `world.cpp`, `physics_sync.cpp` and `script_host.cpp` are near the file-size limit | New files: `shapes.cpp`, `contacts.cpp`, `characters.cpp`, `joints.cpp` in `physics`; `script_physics.cpp` in `runtime` |
