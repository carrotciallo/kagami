# Gameplay Foundations LLD — Phase 9c

Low-level design for roadmap [Phase 9c](./roadmap.md#phase-9c--gameplay-foundations). The scope comes
from [RFC 0004 §7](./rfc/0004-showcase-game.md).

## 1. Scope and stages

| Stage | Content | Verified by |
| :--- | :--- | :--- |
| G0 | Framework: assets that ticks read, script assets, events, timers, prefabs, teleports | CPU tests |
| G1 | Levels: load and unload, loading screen, saved state | CPU tests, viewer |
| G2 | Clip events and root motion; animation graphs with blending; two-bone and foot IK | CPU and GPU tests |
| G3 | Cameras: follow, orbit and diorama rigs with collision; sequences | CPU tests |
| G4 | Gameplay audio: buses, sound cues, music states | CPU tests |
| G5 | Application UI: cooked fonts with fallback chains, images, ellipsis | CPU and GPU tests |
| G6 | Navigation: cooked navmeshes, path queries, steering, rebuilds | CPU tests |
| G7 | Gray-box diorama that uses all of it (§11), docs, phase close | All gates of §10 |

G6 uses Recast and Detour (Zlib), approved on 2026-12-24. No other stage adds a dependency.

**Rules that every stage keeps**
- What a tick reads or writes is a component, a world resource or a part of `Snapshot`, and so part of
  the state hash, of rollback and of replay.
- A tick never waits for the renderer and never depends on what is resident on the GPU.
- What only looks or sounds (final pose, IK, camera shake, sound variants) is derived from the state
  and never written back.
- What the application decides (a level is ready, a save is loaded) enters as a journaled command.

**Order of a tick**

1. Schedule: last placements, `Spin`, clips (§6), playback times of sounds. Then sequences (§7.2), then
   animation graphs.
2. Scripts, per entity in index order: contacts of the last step, clip events of step 1, messages that are
   due, then `tick`. Then navigation agents (§9.1).
3. Root motion (§6.1) of what is no character.
4. Physics: characters with their input and root motion, then bodies.
5. Camera rigs, which follow what physics moved, then the view (§7.1).

Clip events and root motion therefore live for one tick only and are not part of the state. A parameter
of an animation graph that a script writes takes effect in the next tick.

## 2. Assets that ticks read (G0)

Ticks read colliders, physics materials, prefabs, scripts, clip events, root motion, animation graphs
and sequences through **`SimulationLibrary`**; navmeshes join them. It has one loader per asset
type and the rules of [physics.md §3.3](./physics.md#33-loading-and-lifetime): it loads an asset when a
command, a scene or a script first names it, never reloads it, and keeps it for as long as the library
lives. A snapshot records the content hash of the colliders and materials it uses and of every other asset
that is resident, and a world with other content refuses the snapshot.

- Loading in a tick reads a small file and blocks. A level names what it will spawn (§5), so this
  happens while the level loads.
- An asset that fails to load is an error of the script or command that named it. The simulation
  outcome must not depend on it silently, so replays need the same files, as they do for colliders.

**Script assets.** `<name>.luau` with a meta becomes an asset of the type `Script`. A `Script.name` that
is a GUID names one. Scenes and prefabs then depend on it, and the world loads its source with them, as
if by `SetScript`. A `SetScript` command under that name still replaces it, which is how hot reload and
MCP work.

## 3. Events and timers (G0)

- A script may define `event(self, event)` besides `tick(self)`; it needs one of them. Per tick and
  entity, the host loads the chunk once, calls `event` for each event of the entity and then `tick`.
  They share one budget and one set of buffered writes: an error in any call drops all of them.
- `event.kind` is one of these, in this order:

| Kind | Fields | From |
| :--- | :--- | :--- |
| `contact` | As the entries of `kagami.contacts(id)` | The last physics step |
| `animation` | `name` | Clip events passed in this tick (§6.1) |
| `message` | `name`, `value`, `from` | `kagami.send` |

- `kagami.send(id, name, {value =, delay =})` queues a message. `value` is a number, `name` at most
  31 bytes, `delay` in seconds from 0 to 3600. It arrives at the first tick that starts at least
  `delay` later, never in the tick that sent it. A **timer** is a message to oneself:
  `kagami.send(self, "open", {delay = 2})`. `kagami.cancel(id, name)` drops the pending ones.
- Pending messages are a list in the world, ordered by due tick and then by order of sending. It is
  part of the snapshot, the state hash and the session file, holds at most 4096, and drops the messages
  of an entity that is removed. A message to an entity without a script is an error.
- The MCP tool `script_send` sends one through the journaled command `SendMessage`.

## 4. Prefabs, removal and teleports (G0)

- **A prefab is a scene.** `kagami.spawn(guid, {position =, rotation =, name =, state =})` creates the
  entities of a cooked scene, moved and turned as a whole about its origin, and returns the id of the
  first. Its resources (camera, environment, fog) are ignored. `name` and `state` replace the `Name` and the
  `ScriptState` values of the first entity. Entity references inside the prefab (`Joint`, camera
  targets) point to the new entities.
- `kagami.find(name)` returns the entity with that `Name` and the lowest index, or `nil`.
- `kagami.remove(id)` removes an entity with its body, joints and messages.
- Both apply when the handler returns, creations before removals, in the order of the calls. The ids
  are known at the call because the free list is part of the state. Until the handler returns, a new
  id is only good for storing and for `kagami.send`; `kagami.get` on it gives `nil`.
- A call fails in the script when it would break a limit of the world (bodies, characters, decals, the
  one sun), when the prefab does not load, or past 64 spawns in one handler.
- Entities created in a tick run their scripts from the next tick on. An entity removed by an earlier
  handler of the tick does not run.
- `kagami.teleport(id, {position =, rotation =})` places an entity without interpolation, whatever
  physics it has, and at rest, as `SetTransform` does. `kagami.set` of a `Transform` remains the way to
  move something.
- **Rendering**: none of these changes `World::revision()`, so temporal history and particles stay.
  `PreviousTransform` counts the teleports of its entity. When the count differs from that of the last
  frame, `FrameBuilder` gives the instance its new place as its previous one: no motion vector, no
  motion blur, and only the disoccluded pixels lose their history.
- **GPU resources**: `FrameBuilder` uploads what the entities of a frame reference and is not resident. A level names
  its prefabs, so that this happens while it loads and not in play.

## 5. Levels and saved state (G1)

- A **level** is a cooked scene with at least one entity. The meta of any scene may list `"preload"`:
  GUIDs of prefabs, sounds and other assets that its scripts name. They become dependencies of the
  scene. The list is in the meta so that `scene_save` does not have to know it. A prefab among the
  dependencies loads its own. Cycles are fine, but what a level reaches stays resident with it: two rooms that
  preload each other are never unloaded.
- `LoadLevel {scene, keep}` is a command. It checks everything first and changes nothing when it fails:
  the scene loads, the kept entities are alive, and scene plus kept entities stay within the limits of the
  world. It then removes every entity that is not in `keep` (a joint stays when it is kept, but holds
  nothing without its bodies), drops all pending messages but those to kept entities, creates the
  entities of the scene in file order and takes its resources. New entities get the lowest free
  indices, in the order of the scene, since scripts run in index order. The resource `Level {scene}`
  records what is loaded. `revision()` increments, as for every scene edit.
- **An entity of the scene gives way to a kept one with the same `Persistent` key.** It is not created, and what
  refers to it in the scene refers to the kept one. So a scene can have its own hero, and starts alone or from a saved
  game as well as from the level before.
- `kagami.load_level(guid, {keep = {ids}})`, with at most 64 ids, does not change the world. It adds a
  request that the application takes with `takeLevelRequest()`, like the sound events. The latest one
  counts, an error of the handler drops it, and so does a rollback. `advance()` runs no further tick
  after one that asks. The application then
  1. pauses the ticks and shows its loading screen,
  2. calls `AssetLibrary::preload()` every frame, which loads models, textures and IES profiles for a time
     budget and reports how many are left, and
  3. applies `LoadLevel` and resumes. The player shows the level after 16 frames behind the loading screen, without input:
     the light caches and histories of the renderer start empty, which would show as noise. The level runs one tick
     there, in which its scripts place the camera, and neither its time nor its play time goes on.
  Kept entities that died in the meantime are not in the request. The journal holds the command at its
  tick, so a replay needs neither the request nor the loading time.
- **Unloading**: before the new level loads its assets, the ones that neither it nor a kept entity reaches are released
  ([shipping.md §10](./shipping.md#10-menus-unloading-and-render-settings-e6)).
- **Saved state**, for the save files of Phase 10b: a component `Persistent {key}` marks an entity whose
  `Transform` and `ScriptState` belong to a saved game. `World::saveState()` returns the level, the
  entries sorted by key, and the keys of the level whose entities are gone. The command
  `RestoreState {state}` needs the same level: it teleports each entity to its place, sets its
  `ScriptState`, removes what was gone, and skips keys that this version of the level does not have.
  Pending messages are not saved: a script restarts its timers from its `ScriptState`. Keys are not 0
  and unique per world, so a scene that is spawned as a prefab may have none. A save therefore survives
  new versions of the level, which a `Snapshot` does not.
- `apps/common/loading_screen.cpp` implements all of it for the applications, with a progress bar on black.
  Offscreen runs load everything at once.

## 6. Animation (G2)

### 6.1 Clip events and root motion

- The meta of a model may describe clips:
  `"clips": {"Walk": {"events": [{"time": 0.31, "name": "step"}], "rootMotion": "Hips"}}`. The cooker
  stores the events, sorted by time, and the root track in the `.kanim`. A clip that has either lasts at
  least 1/60 s.
- **Root track**: the horizontal translation and the turn about +Y of the named joint, against its
  value at time 0, as evenly spaced keys at 60 per second or a little more, with both ends. The cooker
  takes them out of the clip, so the pose stays over the entity's origin. No clip may move the joints
  above the named one, and their scale must be uniform.
- `SimulationLibrary` loads the `.kanim` that the manifest gives for `Model.asset`, for clip durations,
  events and root tracks. It keeps it when `AssetLibrary::reload()` replaces the drawn one, as it does with
  colliders: a changed clip needs a new session. An unknown clip shows the rest pose, has no events and
  no root motion, and counts as 1 s long in a graph. In a world without a library, an `Animator` only
  counts time and an `AnimationGraph` is an error.
- A tick passes the time from `previousTime` to `time`. Events in that interval fire, once per loop
  crossed, forwards or backwards. The start of the interval counts and its end does not, so intervals
  that follow each other pass every event once.
- **Root motion** moves the entity by the motion of the root over the interval, in the frame of the
  entity and times its scale. It replaces the horizontal velocity of a `Character` in this tick's step, so
  that it collides and stays on the ground. `CharacterInput`, if there is one, still gives jumps, crouching
  and the `facing` from which the way and the turn of the clip start. A clip that turns the character
  needs a zero `facing`, or it starts from the same direction in every tick. It places a kinematic body or an entity without physics. Dynamic and static bodies ignore it.
- It is opt-in per entity (`rootMotion` of `Animator` and `AnimationGraph`), since the same clip may serve a
  character that is moved by its script.

### 6.2 Animation graphs

- An asset `<name>.animgraph.json` with a meta, cooked into a `.kgraph`: up to 8 named parameters
  (numbers), states and transitions. It names clips, so one graph serves every model that has them.

  ```json
  {
    "parameters": ["speed", "grounded"],
    "states": [
      {"name": "Move", "blend": {"parameter": "speed", "clips": [
        {"at": 0, "clip": "Idle"}, {"at": 1.4, "clip": "Walk"}]}},
      {"name": "Land", "clip": "Land", "speed": 1.2, "loop": false}],
    "transitions": [
      {"from": "Land", "to": "Move", "seconds": 0.2, "when": [{"ended": true}]},
      {"from": "*", "to": "Land", "seconds": 0.1, "when": [{"parameter": "grounded", "above": 0.5}]}]
  }
  ```

  - A **state** plays a clip, or blends up to 8 clips along one parameter. Blended clips run in phase, each
    stretched to the blended duration. `speed` is 0 to 100. The first state is the start.
  - A **transition** has `from` (a state or `"*"`), `to`, `seconds` and `when`: a list of comparisons that must
    all hold, each `{"parameter", "above" | "below"}` or `{"ended": true}`. The first in file order wins; at
    most one per tick. `"*"` does not match the state it leads to.
- The component `AnimationGraph` excludes `Animator`. It holds the graph, its parameters in the order of the file,
  `rootMotion` and up to 4 **layers**. A layer holds the index of its state, its phase (passes through the
  state), the value of the parameter that blends it and its weight, all three also as of the last tick for
  interpolation, and the seconds of its fade. A transition puts a new layer on top with the weight 0,
  which rises to 1; every pose is blended with the one below it. A layer is dropped in the tick after one
  above it reached 1, so that the frames between still have it. A transition may start while another
  fades, and the image does not jump. With four layers in use, the lowest goes, which can show.
- **Events** come from the top layer only, of a blend from the clip with the larger weight. **Root motion**
  is weighted like the pose.
- `kagami.animate(id, {speed = 1.4, …})` writes parameters by name, and `{state = "Hit"}` enters a state
  without a fade. The MCP tool `animate` does the same and can give an entity its graph.
- Blending interpolates local joint transforms with ozz's `BlendingJob`, under the scalar maths of
  [animation.md §2](./animation.md#2-pose-evaluation-engineanimation-l1).

### 6.3 Inverse kinematics

IK changes the drawn pose only. It runs in `FrameBuilder` after the clip or graph, on interpolated
placements: feet first, then targets. The solver (`kagami/animation/ik.hpp`) works on joint matrices of any
scale, without ozz's IK jobs: those take the hinge of the middle joint as an input, and this one reads the
bend from the pose.
- **Chains** are named by the model's meta, with the joints by name, each below the one before it:
  `"ik": {"hips": "Hips", "chains": {"handR": {"joints": ["ArmR", "ForeArmR", "HandR"], "pole": [0, 0, 1]}}}`.
  The limb bends to the side that the clip bends it to. `pole`, a direction in model space, takes over when it is
  straight to within 2 % of its length.
- **Two-bone**: an entity with `IkTarget {model, chain, weight}` pulls the end of that chain of the entity
  `model` to its own place, so a model may have several. Out of reach, the limb stretches towards it. A chain
  that the model does not have is reported once. Removing the model sets `model` to 0.
- **Feet**: `FootIk {weight, reach}` casts a ray down at each chain that the meta marks with `"foot": <height of
  the ankle over the sole>`, from `reach` above the entity to `reach` below it. It takes static and kinematic
  bodies no steeper than 60°, for a character only those in its `collidesWith`. It lowers the hips by the deepest foot,
  puts each sole on its hit, as high over it as the clip lifts it, and turns the foot to the ground's normal. A
  character in the air keeps the pose of the clip.
- The feet have no memory, so a foot that crosses the edge of a step in the air changes its height at once.
  Smoothing would need state per foot in the frame; it waits for a game that shows the need.
- Scripts write both components with `kagami.set`, MCP with `ik_target_set` and `foot_ik_set`.

## 7. Cameras and sequences (G3)

### 7.1 Cameras

- A **camera entity** has a `Transform` and a `VirtualCamera` component: the lens fields of `Camera`,
  `priority`, `active` and `blendSeconds`. The active one with the highest priority, the lowest index among
  equals, is the view. When another becomes the view, position, rotation and lens blend over its
  `blendSeconds` with a smooth step, from what was shown at that moment; 0 is a cut.
- `orthographicHeight` above 0 makes the view orthographic, that many meters high
  ([orthographic.md](./orthographic.md)). Two such heights blend; between a perspective and an orthographic
  camera the projection changes at the start of the blend.
- The resource `CameraView` holds the state of this: the entity that is the view, the pose and lens that the
  blend started from, its elapsed time, and `cuts`, a counter. When `cuts` changed since the last frame,
  `FrameBuilder` resets the temporal history, but not the particles. The first view of a world and a
  teleport of the entity that is the view are cuts too.
- `CameraRig` on the same entity moves it in the tick, after the physics step:

| Kind | Placement |
| :--- | :--- |
| `Follow` | `offset` in the target's yaw frame, looks at the target plus `lookOffset` |
| `Orbit` | `yaw`, `pitch` and `distance` about the target; scripts turn it by writing them |
| `Diorama` | As `Orbit`, with the target clamped to the box `boundsMin`–`boundsMax`; meant for small `verticalFov` |

- **Damping** is exponential with a half-life in seconds, for position and for rotation. **Collision**: a
  sphere of `radius` swept from the target to the camera shortens the distance at once and lets it out again
  with the half-life, from the share of the distance that the component keeps. It tests the groups
  `collidesWith` and ignores characters and the target's own body. A rig whose target is gone stays where
  it is. A rig jumps to its place, which cuts, in its first tick and when its target teleports. Its entity
  has no `RigidBody` or `Character`.
- The simulation writes the view into the resource `Camera`, so MCP, audio and tests read it where they
  do today. The frame interpolates between the last two views (resource `PreviousCamera`); a cut, a
  `SetCamera` and a loaded level set both. Without a `VirtualCamera`, `Camera` is what commands set, and
  the viewer flies freely.

### 7.2 Sequences

- An asset `<name>.sequence.json` with a meta, cooked into a `.kseq`: a duration of up to 3600 s, the shots of the
  view and up to 32 tracks. It names entities, so prefabs and levels need no ids in it. A name stands for
  the entity with that `Name` and the lowest index. Placements are in world space.

  ```json
  {
    "duration": 6,
    "cameras": [{"time": 0, "camera": "Wide"}, {"time": 3.5, "camera": "Close", "blend": 0.8}],
    "tracks": [
      {"entity": "Wide",
       "transform": [{"time": 0, "position": [0, 3, 9], "rotation": [0, 0, 0, 1], "ease": "smooth"},
                     {"time": 3, "position": [4, 3, 9], "rotation": [0, 0.38, 0, 0.92]}],
       "lens": [{"time": 0, "verticalFov": 0.9}, {"time": 3, "verticalFov": 0.6}]},
      {"entity": "Hero",
       "animation": [{"time": 1, "clip": "Wave", "loop": false}],
       "sound": [{"time": 1.2, "sound": "<guid>", "gain": 0.8}],
       "message": [{"time": 4, "name": "sit", "value": 1}]}]
  }
  ```

| Track | Keys |
| :--- | :--- |
| `transform` | `position`, `rotation` or both. For entities without physics and kinematic bodies |
| `lens` | `verticalFov`, `focusDistance`, `ev100` of the entity's `VirtualCamera`, any of them |
| `animation` | `clip`, `speed`, `loop` for an `Animator`, or `state` and `fade` for an `AnimationGraph` |
| `sound` | A sound at the entity, or with `"spatial": false` at the listener, with `gain`, `pitch`, `minDistance`, `bus` |
| `message` | `name` and `value`, sent to the entity's script (§3) |

- Keys ascend in time. `ease` (`step`, `linear`, `smooth`; `linear` by default) says how a `transform` or `lens`
  key changes into the next; all keys of such a list have the same members. A jump is a teleport, not a
  motion.
- The component `Sequence {asset, time, reached, speed, playing}` plays one. **Functions of the time**, the same
  whether it was played to or set: placements, lenses, and the view, which is the last shot that began,
  blended from the shot before it. The first shot blends from the view that the sequence found.
  **Keys that fire** when time passes them: `animation`, `sound` and `message`. A tick includes the start of its
  interval, and the last one also the end.
- Writing `time` seeks, which fires none of the keys between and cuts the view; the simulation notices it by
  `reached`. `speed` 0 holds the time and shows it, for editing.
- At its end a sequence sets `playing` to 0 and sends its own entity, if it has a script, the message `ended`.
  Playing it again takes `time = 0` and `playing = 1`.
- While it plays and has a shot, its camera is the view whatever the priorities and `active` say; of several
  sequences, that of the lowest index. Afterwards the view blends back over the `blendSeconds` of the
  camera that takes over.
- What a sequence lacks in its world (an entity, a `VirtualCamera`, a state of the graph) becomes one
  entry of the script errors when it starts or seeks. It plays the rest.
- `kagami.set` changes `time`, `speed` and `playing`, but not the asset. MCP uses `sequence_set`.

## 8. Gameplay audio (G4)

### 8.1 Buses

- `Music`, `Ambience`, `Effects`, `Voice` and `Ui`, all into the master. `AudioSource.bus`, the option
  `bus` of `kagami.play_sound` and of a sound key of a sequence select one; the default is `Effects`.
- The resource `AudioMix` holds a gain per bus and `duck`: the part of their gain that music and ambience
  lose while something is heard on `Voice`. They fall within 0.2 s and rise within 0.6 s.
- The audio player multiplies the gain of the bus into that of the voice, and the mixer smooths it. So it
  counts when the player ranks voices, and a bus at 0 takes none. The volume settings of the
  player will be another factor there, set by the application and not part of the state.
- Luau: `kagami.mix({music = 0.5, duck = 0.8})` sets the fields it names. Command: `SetAudioMix`. MCP:
  `audio_mix_set`.

### 8.2 Sound cues

`<name>.sound.json` cooks to a `.kcue`. Whatever takes the GUID of a sound takes that of a cue:
`AudioSource`, `kagami.play_sound` and sequences.

```json
{
  "variants": [{"sound": "<guid>", "weight": 2}, {"sound": "<guid>"}],
  "gain": [0.8, 1], "pitch": [0.95, 1.05], "bus": "Effects", "minDistance": 2,
  "maxInstances": 4, "cooldown": 0.05
}
```

- `gain` and `pitch` are ranges and multiply those of what plays the cue. `bus` and `minDistance` replace
  them.
- The audio player chooses, not the tick: the state holds the GUID of the cue only. The choice comes from
  a generator seeded by the start tick, and by the entity or by the number of the start within its tick. So a
  replay sounds the same.
- An `AudioSource` keeps its choice until its time goes back, it names another sound, or it stops playing. Its time runs at the
  pitch of the component; the pitch of the variant comes on top.
- `maxInstances` and `cooldown` (seconds, counted in ticks) concern started sounds, not an `AudioSource`.
  One more than `maxInstances` ends the oldest; a start within `cooldown` of the last is dropped.

### 8.3 Music

`<name>.music.json` cooks to a `.kmusic`: up to 8 named states, each a looping sound.

```json
{
  "tempo": 120, "beatsPerBar": 4, "fade": 1,
  "states": [{"name": "calm", "sound": "<guid>"}, {"name": "tense", "sound": "<guid>", "gain": 0.8}]
}
```

- The resource `Music {asset, state, previousState, startTick, changeTick}` says what plays. `SetMusic
  {asset, state}` starts another asset from its beginning, changes the state of the same one, or does
  nothing when that state plays already; a script may call it in every tick. A null asset ends the music.
- All states run from `startTick` on, those that are not heard at the gain 0. The mixer starts their voices in
  one block and the player restarts all or none, so states of one length and format stay in phase.
- A change fades over within `fade` seconds from the next bar line on, to within one update of the player
  (gate P-music). Before the bar line a further change only replaces the goal. Another asset starts at once, while the last one fades out.
- A level takes `Music` from its scene (§5). With the asset that plays already it goes on, and only the state
  changes.
- The clock of music is the tick: it pauses with the world.
- Luau: `kagami.music(guid, state)`, and `kagami.music()` for the end. MCP: `music_play`.
- A state that the asset does not have is silent, with a warning in the log; ticks do not read `.kmusic`.

## 9. Application UI and navigation (G5, G6)

- **Fonts**: a `.ttf` or `.otf` with a meta is an asset. `<name>.fontset.json` cooks to a `.kfontset`:

  ```json
  {"faces": {"text": "<GUID>", "title": "<GUID>", "chinese": "<GUID>"},
   "fallback": ["text", "chinese"],
   "locales": {"zh": ["chinese", "text"]}}
  ```

  `faces` names up to 64 fonts, `fallback` is the chain for every locale without one of its own in
  `locales`. `UiFonts` loads a set by GUID. All the documents of an application and their glyph atlas share
  it, so `UiRuntime::load()` takes the loaded set and not the GUID. `setLocale()` changes the strings and
  the chain and lays the text out again. `"font": "title"` on a node puts that face before the chain.
- **Images**: `"image"` in a UI document is the GUID of a texture, and `"slice": [left, top, right, bottom]`
  makes it a nine-slice: these borders, in pixels of the image, keep their size, and the rest stretches.
  `UiRuntime::loadImages()` uploads the images for `render_2d`, which does not share the textures of the
  renderer. They stay resident, and a texture that is cooked again needs a new `QuadBatcher`.
- **Ellipsis**: `"overflow": "ellipsis"` on a text or button, with `"maxLines"` (1 by default), cuts it at the
  last cluster that fits and appends `…` in the font of the cut, or `...` when it has none; in
  bidirectional text, at the logical end. A text that should take what a row leaves has a `width` of 1 and
  `grow`, since children do not shrink.

### 9.1 Navigation (G6)

The module `navigation` (L1, depends on `core`) wraps Recast, which builds tiles, and Detour, which finds paths.
Both stay private to it. `runtime` feeds it, queries it and steers.

**What is walkable.** The resource `Navigation` turns navigation on in a world and says for whom:

| Field | Default | Meaning |
| :--- | :--- | :--- |
| `active` | 0 | 1: the world has a navmesh |
| `boundsMin`, `boundsMax` | ±32 m, −8 to 24 m high | The box that is covered, at most 128 × 128 tiles |
| `agentRadius`, `agentHeight` | 0.3 m, 1.5 m | Of every agent of the world |
| `maxClimb`, `maxSlope` | 0.3 m, 45° | Steps and slopes that it takes; no more than its `Character` does |
| `cellSize` | 0.15 m | Horizontal voxel size; half of it vertically |
| `collidesWith` | all | The collision groups that the mesh is made of |

- The mesh is made of the solid `Static` bodies of the world, whatever their shape. Bodies that move are no
  part of it. The inside of boxes, hulls and round shapes is filled, so nobody walks in a wall. A triangle mesh is
  a surface.
- `NavBlocker {halfExtents, active}` on an entity with a `Transform` cuts a box that turns with the yaw of the
  entity out of the mesh, with the clearance of the agents: a closed door, a hazard. It pushes nothing, and
  `Transform.scale` does not change it. A door that moves keeps its blocker on an entity that stays, since each
  place of a blocker is a new tile.

**The mesh is a function of the world.** It is no state of its own:

- A tile has 64 × 64 cells, 9.6 m by default. Its key is the hash of the settings, its place, and the
  shapes, content hashes and placements of the bodies and blockers that reach into it, in an order that does not depend
  on entity ids. Equal keys mean equal tiles.
- The world keeps tiles by key. The first query after an edit computes the keys again and builds the missing
  tiles, on the job system. Rebuilds after commands, scripts and rollbacks are all this one case, and what was
  undone comes back from the cache.
- Detour numbers polygons by the history of its mesh, and ties between equal paths follow the numbers. So the
  Detour mesh is assembled anew, in tile order, whenever a tile changes. That copies and links all tiles, but
  builds none.
- `cmake/KagamiPatchRecast.cmake` removes a `qsort` of equal keys, whose order depends on the C library, and a read of
  uninitialized memory from Recast, and lets Detour align the parts of a tile to 8 bytes. Together with
  floating point without contraction, tiles and paths are bit-identical on every platform.
- Queries see the bodies as the commands and handlers before them left them. The edits of a script apply when its
  handler returns, so it can ask for the path through a wall that it removes in its next handler.
- Tiles without ground are kept like others. When the built tiles pass 64 MiB, those that the world does not use now
  are dropped.

**Costs** (release, one thread of a 2.2 GHz server CPU, 2026-12-24): a tile takes 2 to 3 ms to build, and a query in a
room 3 µs. In a level of 300 × 300 m with 2000 bodies and 1024 tiles, a query across it takes 1.9 ms, and the first
one after a door opened 13 ms, of which 10 ms copy and link the tiles. A larger level should be split, or
the mesh be updated in place, before doors open in it often.

**Cooked tiles.** After it cooked the assets, `kagami_cook` opens every scene with an active `Navigation`,
and writes the tiles to `navmesh.bin` next to the manifest, by key. The world looks there before it builds a tile.
The file only saves time: a world without it, or whose level changed, gives the same paths. A file whose hash
is wrong is ignored. Cooking again builds only tiles with new keys.

**Agents.** `NavAgent` on an entity with a `Character` walks it to a place:

| Field | Meaning |
| :--- | :--- |
| `active` | 1: the agent writes `CharacterInput` every tick, and adds it if need be; 0: it stops once and leaves it alone |
| `goal`, `speed`, `stopDistance` | Where to, how fast, and how near is there |
| `status` | `Idle`, `Moving`, `Arrived`, or `Blocked`: no path leads to the goal, and it walks to the nearest place that one does. There the velocity of its `CharacterInput` is zero |
| `corner`, `last` | The point it walks to now, and whether the path ends there |
| `planned`, `replan` | The goal of that path, and the ticks until it asks for a new one |

- The step comes after the scripts and before the physics. It writes `velocity`, which a character with root motion
  replaces by that of its clip, and `facing`.
- An agent asks for a new path about 4 times a second, when its goal moved by more than 0.5 m, at each corner, at the
  end of a path whose goal moved at all, and after a teleport. The interval differs between agents, so that those that started together ask in
  different ticks. All that it remembers is in the component.
- Agents do not avoid each other or moving bodies: the characters collide. Areas with costs, links for jumps
  and agents of several sizes are left out until a game needs them.

**Queries.** `kagami.find_path(from, to)` returns a list of points and whether it reaches `to`, or nil when `from`
or `to` is more than 1 m from the mesh. It costs a script 50,000 safepoints. `World::findPath()` and the MCP
tool `query_path` do the same. Scripts write both components with `kagami.set`; MCP has `navigation_set`,
`nav_blocker_set` and `nav_agent_set`.

## 10. Gates

| Gate | Check |
| :--- | :--- |
| P-state | For every stage: snapshot → ticks → rollback restores the state hash, a second run gives the same hashes with 1 and 4 workers, and the replay probe includes the feature |
| P-events | Contacts, clip events and messages arrive in the documented order and tick; an error drops every write of the handler, its messages and its spawns |
| P-spawn | The ids that `kagami.spawn` returns are those of the created entities, also with removals in the same tick and after a rollback |
| P-teleport | A teleported model has no motion vector and leaves the history of the pixels around it alone |
| P-level | A level loaded by command equals a world created from it, apart from ids and tick; a load that fails changes nothing; a replay across a level change matches |
| P-root | A character driven by root motion walks the distance of the clip within 1 % on flat ground and stops at a wall |
| P-blend | Interrupted transitions move no joint by more per tick than the clips and the fade explain |
| P-ik | The end of a chain reaches a target in range within 1 mm; feet on a slope of 20° stay within 5 mm of it |
| P-camera | The rig never ends up behind a wall that separates it from its target, and settles to the same place at any render rate |
| P-sequence | Playing to a time and seeking to it give the same transforms, lens and view |
| P-music | A change of state starts to fade at a bar line, within one update of the player |
| P-nav | Paths lead around walls, over stairs and ramps and through a door that opens; the mesh after edits, a rollback, or from cooked tiles equals one built from nothing; agents arrive, with equal hashes for 1 and 4 workers and on every platform |
| P-diorama | The sample plays 60 s of recorded input twice with equal hashes, and its captures pass a VLM review |

## 11. The gray-box diorama (G7)

`kagami_diorama` (`apps/diorama`, content in `assets/diorama`) is a game of two levels and about a minute. It
shows how the parts fit together and is what the gate P-diorama plays. The C++ side has no rules of the
game: it turns devices into actions, loads levels, and draws the UI. Everything else is scripts and data.

| Area | In the diorama |
| :--- | :--- |
| Framework | Script assets; lights to collect by contact, which spawn a prefab that removes itself with a timer; messages to a director; a teleport after a fall |
| Levels | The garden leads to the study, which keeps the hero; loading screen; what only the old level used is unloaded; three save slots and an automatic one |
| Animation | A graph that blends idle, walk and run, with root motion; steps from clip events; feet on a ramp and stairs; a hand that reaches for the bell |
| Cameras | A diorama rig, a camera behind the hero to blend to, and a sequence for the door and for the bell |
| Navigation | A small companion that follows the hero over the ramp and stairs, waits at the door until its blocker is gone, and comes along to the study |
| Audio | Step cue with variants, music with two states, `AudioMix` |
| UI | Font set with a chain per locale, nine-slice panels, an icon, an ellipsis, English and Chinese; title, pause, settings with rebinding, saves and credits over the paused world |

- **Who knows what.** The *director*, one entity per level, holds the state of the game in its `ScriptState`;
  the UI binds to it, and the hero asks it whether to wait. Lights and the bell only tell it what happened.
- **Input.** `ActionMap` gives every action a slot, and scripts read slots (`kagami.held`, `kagami.axis`,
  [input.md §3](./input.md#3-replay)). `World::advance()` takes a callback that runs before each tick, so that
  a press counts for one tick at any frame rate.
- **Steering with root motion.** The script turns the character with `CharacterInput.facing` and sets the
  parameter `speed`; the clips give the way (§6.1).
- **Recorded input.** `--input TRACK.json` plays a list of steps, each held for a number of ticks:
  `{"steps": [{"ticks": 24, "move": [0.4, 0.9], "held": ["run"]}]}`. `playthrough.json` plays the whole game.
  With `--capture DIR --at 3.3,22`, the application renders these seconds of it offscreen. A change to a level,
  a clip or a speed needs a new recording when the test says that it no longer reaches the end.
- **Frame rate.** The target is 60 frames per second on an RX 7900 XT, at 1440p at least and at 4K
  if possible. A window holds it with `FitMemory::frameBudgetMs` ([rendering.md §7.3](./rendering.md#73-scale-dynamic-resolution-and-memory)).
  `--perf WIDTHxHEIGHT` plays the recording offscreen and logs the times. Release, High, 2026-12-24, in ms:

  | Output | Internal height | GPU median | GPU p99 | CPU median | CPU p99 |
  | :--- | :--- | ---: | ---: | ---: | ---: |
  | 1440p | 1440 (median and p5) | 12.3 | 14.8 | 2.2 | 3.2 |
  | 4K | 1440 (median), 1320 (p5) | 13.7 | 16.0 | 2.1 | 3.2 |
  | 4K, `--scale 1` | 2160 | 27.5 | 33.8 | 2.3 | 3.5 |

- **P-diorama**: `apps.diorama` plays the recording twice, with and without workers, compares every state hash,
  replays the second half from a snapshot and the journal, and expects both levels, the end and no
  script error. The companion has to be with the hero at the end.
