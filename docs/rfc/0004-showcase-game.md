# RFC 0004 — Showcase Game "Prism Atelier" and Phase 9c Gameplay Foundations

Status: Accepted direction, 2026-12-15, revised the same day after an independent design review (§12) · Design for Phase 11 (docs/roadmap.md), engine prerequisites
in the new Phase 9c

The owner chose a diorama-scale game. Open worlds are deferred, like pure 2D and HD-2D. The
chosen concept is a light-routing puzzle game (concept A of four) with the time-loop echoes of
concept C as its late-game mechanic. This RFC records:
- the game design;
- the deterministic light model gameplay relies on;
- the feature coverage the game must reach;
- the engine work it needs. That work becomes Phase 9c, because a complete engine needs it
  whatever game is built on top.

"Prism Atelier" is a working title.

## 1. Pillars

1. **Light is the rule, not decoration.** The answer to every puzzle is a path light really takes:
   reflection, refraction, dispersion, diffuse bounce, shadow. The game could not exist on a
   raster engine without baked light.
2. **Every answer is physically plausible.** No magic beams. A player who knows some optics can
   predict the result, and one who does not learns it by playing.
3. **Your past selves are real.** Echoes are deterministic replays of the player's earlier loops
   that act on the same physics world. They are not canned animations.
4. **A diorama is readable at a glance.** Each level is one cabinet-sized scene seen from an
   orbiting camera, small enough to understand fully and dense enough to reward a close look.

## 2. Premise

The player is a small artisan who restores a lensmaker's clockwork workshop, one cabinet at a
time. Each cabinet (level) is a self-contained diorama with a goal, for example:
- lighting the kiln;
- waking the glasshouse plants;
- setting the tower clock running;
- getting past the night gallery's sentinels.

The tone is quiet and tactile: brass, glass, wax, paper, dust in sunbeams.

## 3. Mechanics

### 3.1 Optics toolkit (objects the player places, rotates or moves)

| Object | Optics | Engine feature on show |
| :--- | :--- | :--- |
| Flat and curved mirrors | Specular reflection; curved mirrors focus | RT reflections, smooth specular |
| Prism | Dispersion splits white light into bands | Ultra dispersion, rough transmission |
| Lens | Focuses to a hot spot | Refraction, caustic-like highlights |
| Colored filter glass | Passes one band | Transmission with volume absorption |
| Frosted pane | Spreads a beam into a soft cone | Rough dielectric, denoiser |
| Water tank | Bends and attenuates beams | Refraction, Beer-Lambert |
| Wax and jade blocks | Glow from within when lit (a sensor) | Subsurface scattering |
| Fog bellows | Makes beams visible while puffing | Froxel fog, volumetric shafts |
| Shutters, curtains | Cast shadows | RT shadows |

### 3.2 Receivers (what light drives)
Receivers judge geometry, not brightness (§4): which beams reach them, in which band, and
through which surfaces.
- **Photocells** open doors when enough beams reach them. Some accept only one band (red lock,
  blue lock).
- **Heliotropic plants** grow towards light and form bridges. A few cabinets let them count a
  diffuse bounce off a designated white panel, which is modeled as a beam reflector with a wide
  fan. Their margins are generous.
- **Heat valves** need a focused spot (lens or curved mirror) held for a few seconds.
- **Shadow locks** need darkness: shadow puzzles, the inverse of the others.
- **Sun dial**: some cabinets have a window and a rotatable time-of-day crank, so the sun's
  angle is itself a puzzle variable.

### 3.3 Echo loop (from concept C, chapters 4–5)
- An echo bell starts a loop of fixed length (about 60 s). When the loop ends, the world rewinds
  to its start state. The player's recorded inputs replay as an echo, a translucent copy of the
  artisan, while the player acts again alongside it.
- Up to 4 echoes stack. Echoes act on the real physics world, so a player who moves a mirror an
  echo relied on breaks that echo's run. The echo flickers and fails: that is part of the puzzle.
- Built on Charter §19: the loop start is a snapshot, echoes are input journals replayed through
  the deterministic tick, and a failed echo is detected because its scripted outcome diverges.

### 3.4 Always-on systems
- **Undo**: rewind the last few seconds at any time (rollback, Charter §19).
- **Photo album**: optional photo requests ("the rainbow on the cat", "the leaf glowing in
  backlight"). They show the post stack (DoF, tilt-shift, exposure, glare) and are judged by the
  deterministic perception metrics of MCP (luminance, coverage), not by a VLM at runtime.
- **Night cabinets** (chapter 5): clockwork sentinels see the player when lamp beams reach the player's witness points and the
  sentinel has a line of sight to them (§4), and
  hear through RT acoustics (occlusion by doors and curtains, echo in halls). This is the stealth
  part of concept B.

### 3.5 Mirror theatre cabinets (chapter 3, after the independent review)
A coin-theatre cabinet inside the tower. A fixed seat looks through two windows: one sees the
stage directly, the other sees it through a 45° wing mirror. The player blocks one set of props
so that the two windows tell two different stories at once. For example, a brass ball rises as
the moon in one window and drops into a pocket in the other. Cues are pinned on an eight-beat
barrel and scrubbed with rollback.

These cabinets show:
- reflections of objects outside the camera frustum;
- why TLAS instances are never culled (Charter §1.4);
- the witness predicates of §4, in their purest form.

## 4. Deterministic gameplay optics (the central technical decision)

Gameplay must never read GPU lighting results. They differ across vendors, drivers and denoiser
history, which would break replay hashes and echoes (Charter §4, §19). Light therefore runs on
two tracks that must agree:

- **Gameplay track (CPU, deterministic, part of the simulation tick)**:
  - **Beams**: emitters cast a small fixed set of beam rays through the physics world's ray
    queries. Each ray carries a spectral weight in 8 bands and a radiant power.
  - **Interactions** are analytic: mirror reflection, Snell refraction with a per-band index
    (dispersion), filter absorption, frosted spread into a fixed fan of child rays, and a cap on
    path depth.
  - **Receivers** sum the irradiance from the beams that reach them.
  - **Witness predicates**, not irradiance thresholds:
    - A receiver passes when a stated number of its witness points are reached by beams of the
      required band, each through the expected surfaces. The test is the first tagged surface
      a ray hits, not merely whether it was blocked.
    - A predicate must hold for a stated number of consecutive ticks.
    - Equal hits are ordered by stable entity id.
    - Layouts that pass only at grazing angles or inside a guard band are rejected at authoring
      time.
  - **Diffuse bounces** take part in judging only through designated bounce panels (§3.2). The
    general indirect light of the room is visual only.
  - All of it is fixed-order and contraction-free, like the rest of the simulation.
- **Visual track (GPU)**: the renderer draws the same scene physically (path-traced reference,
  ReSTIR, cache). Visible beams in fog and on surfaces come from real light transport, not from
  the gameplay rays.
- **Agreement gate**: every receiver in every shipped cabinet keeps three recorded cases:
  - the known solution;
  - a close miss;
  - an attempted cheat.

  For each case, the predicate verdict must match what the Converge reference image shows at the
  witness points, and the hit receivers must be lit within a stated tolerance. A test enforces
  this, so a puzzle the eye says is solved is solved. Tolerances are set in G0.
- **Disagreement is a design bug**. When the tracks disagree, the fix goes into the cabinet: a
  larger part, a moved stop, a corrected proxy, or a dropped puzzle. The verdict is never patched
  with a GPU sample.
- **Legibility**: every puzzle must read at the lowest quality tier, in SDR and without
  accumulation. Strong flare, motion blur, DoF and exposure adaptation are disabled while a
  receiver is being judged on screen.

The optics module is game code, not engine code. The engine supplies deterministic ray and
shape queries (Phase 9c physics) and the perception metrics.

## 5. Structure and length

Five chapters of 6–8 cabinets each, about 35 levels and 3–5 hours:

| Chapter | Setting | New mechanics | Features introduced |
| :--- | :--- | :--- | :--- |
| 1. Morning Workshop | Bench, windows, brass | Mirrors, photocells, sun dial | RT reflections, GI bounce, sky |
| 2. Glass Garden | Greenhouse | Prisms, filters, frosted panes, plants, wax | Dispersion, transmission, SSS, fog |
| 3. Clock Tower | Gears, weights, a mirror theatre | Physics mechanisms, heat valves, lenses; the mirror theatre (§3.5) | Jolt joints and motors, refraction, off-screen reflections |
| 4. Echo Cellar | Wine cellar, water | Echo loops, water tanks | Replay echoes, motion blur, decals |
| 5. Night Gallery | Museum at night | Sentinels, sound, shadow locks | Many lights (ReSTIR DI), RT acoustics, HDR glare |

The hub is the workshop itself. Restored cabinets light up on its shelves, which also makes a
natural HDR showcase.

## 6. Feature coverage (Phase 11 exit criterion)

| Engine area | Where the game shows it |
| :--- | :--- |
| RT lighting, ReSTIR DI/GI, radiance cache | Every cabinet; chapter 5 light count |
| Reflections, refraction, dispersion, SSS, translucency | Optics toolkit (§3.1) |
| Sky, froxel fog | Sun dial cabinets, fog bellows |
| Denoiser, TAAU, DRS, motion blur, DoF, bloom, glare, auto-exposure | Moving mechanisms, camera, photo album, night lights |
| HDR10 / scRGB, ACES 2.0 / AgX | Hub shelf, sun through windows |
| Cluster LOD, streaming (7b) | Hub ↔ cabinet transitions, dense brass detail |
| Jolt physics, characters, joints, triggers (5b, 9c) | Gears, weights, the artisan, receivers as sensors |
| Determinism, rollback, replay | Undo, echoes, replay test of a full playthrough |
| Animation, GPU skinning, root motion, IK (9a, 9c) | Artisan, sentinels, plants |
| Navigation (9c) | Sentinel patrols |
| Audio, RT acoustics (9b) | Sentinel hearing, workshop ambience |
| Text and UI, CJK (8) | Menus, hints, localized UI |
| MCP, Luau | Levels authored and tested through MCP; puzzle logic in Luau |
| Export, save/settings (10b) | Shipped Windows and Linux builds, save slots |

## 7. Engine prerequisites: Phase 9c — Gameplay Foundations

A complete engine needs these whatever the game. Each item keeps rollback and replay coverage
(roadmap rule 6). After the 2026-12-15 physics audit, Tier 1 physics completion became its own
Phase 8b (after 7b, before 9a and 9b); item 1 below is kept for completeness and is delivered
there.

1. **Physics completion** (Phase 8b):
   - convex-hull and triangle-mesh colliders cooked offline from glTF;
   - sensors and triggers with enter and exit events;
   - collision layers and filters;
   - joints: fixed, hinge, slider and distance, with motors and limits;
   - a physics material table.
2. **Navigation**: navmeshes cooked offline, with Recast/Detour (Zlib) as the candidate pending
   the dependency gate. Deterministic path queries and agent steering run in the tick, and
   navmesh rebuilds happen on committed edits.
3. **Animation gameplay layer** on 9a: an animation state machine with blending, root motion,
   animation events, and two-bone and foot IK.
4. **Camera system**: orbit, follow and diorama cameras with collision, plus scripted shots and a
   simple sequencer for cutscenes.
5. **Gameplay framework**:
   - runtime prefab instantiation from Luau;
   - level load, unload and transitions with a loading screen;
   - gameplay events (contacts, triggers, animation events) delivered to Luau;
   - timers;
   - game-state hooks for save and load (10b).
6. **Gameplay audio**: buses, music states and sound events on top of 9b.

Exit criteria (draft):
- every item has a deterministic replay test and a rollback test;
- a gray-box sample diorama exercises all six items;
- MCP tools expose each new component.

## 8. Where the game lives

**Decision (2026-12-15): a separate repository** that consumes Kagami as a pinned dependency. The
engine repository keeps its minimal-assets rule (AGENTS.md §3). Game content (meshes, textures,
audio) is far larger than `assets/` allows. A separate repository also proves the engine works
as an external dependency, which Phase 10b's export needs anyway. In the engine repository, only
the gray-box sample of Phase 9c stays.

## 9. Milestones

| Milestone | Content | Gate |
| :--- | :--- | :--- |
| G0 Beam prototype | Gameplay optics module, 3 gray-box cabinets of chapter 1 | §4 agreement gate passes on every legal stop combination; zero unexplained disagreements; identical headless replay hashes. Blind playtest with 6 new players: at least 5 explain the mechanism without coaching, at least 4 solve the hardest cabinet within 10 minutes, at least 3 try a second solution voluntarily |
| G1 Vertical slice | Chapter 1 complete with art, artisan, UI, save | Feature rows of §6 that chapter 1 covers; human playtest |
| G2 Content | Chapters 2–3 | Per-chapter agreement and replay tests |
| G3 Echoes | Chapter 4 | Echo determinism: 4 echoes × full loop hash-stable over 3 runs |
| G4 Night | Chapter 5, sentinels | Navigation and acoustics gates |
| G5 Ship | Polish, localization, export | Phase 11 exit criteria |

G0 can start as soon as Phase 8b lands, because it needs neither 9a nor 9b. It is
the main design risk, so it should run early.

## 10. Risks

- **Fun risk**: light routing can become fiddly. Mitigations:
  - generous snapping (15° rotation steps, grid placement);
  - a live preview of the gameplay beams while the player places an object;
  - G0 playtesting before any art.
- **Agreement risk**: the gameplay and visual tracks diverge at edge cases (grazing angles, many
  bounces). Mitigations:
  - geometric witness predicates instead of irradiance thresholds;
  - a depth cap and guard bands;
  - the three-case agreement gate on every shipped cabinet.
- **Quality-dependence risk**: a puzzle only reads at Ultra or after accumulation. Production
  stops on any such cabinet (§4 legibility).
- **Echo complexity**: stacking echoes multiplies the puzzle state. Cap it at 4 echoes and
  60 s loops.
- **Content scale**: 35 cabinets of art. Mitigations: a shared kit of workshop parts, and MCP for
  layout authoring.

## 11. Owner decisions and open questions

- **Decided 2026-12-15**: the game lives in a separate repository (§8).
- **Decided 2026-12-25**: the art direction is the look and feel of *Monument Valley*: clean, simple
  geometry, flat areas of soft color, and a calm mood. It replaces the physically based realism
  decided on 2026-12-15.
  - Only the look and feel. There are no optical-illusion puzzles: every answer stays physically
    plausible (pillar 2), and impossible geometry would contradict the light paths of §4.
  - An isometric view is not required. The orbiting diorama camera (pillar 4) stays.
  - Physically based realism is set aside, not dropped: a separate realistic piece is to follow later.
    Its form and date are open.
  - The style is the game's own. No characters, levels, names or assets are taken from other games.
- **Open, for G1 (art)**: how the style meets the detailed materials of §2 (brass, glass, wax, paper),
  and which rows of §6 (such as "dense brass detail" for cluster LOD) need another place in the game.
- **Open**: the name, once the concept is playable.

## 12. Independent design review (GPT-6.3 Astra, 2026-12-15)

The owner asked an independent model to design the showcase game without seeing this RFC. It
proposed three concepts:
- a mirror coin-theatre, its pick;
- a ferry tug parked by reflections;
- a printing-plate investigation.

Its pick uses ray tracing more narrowly than Prism Atelier: one mirror and one lamp. So the
concept stays, and this revision adopts four ideas from the review:
1. geometric witness predicates instead of irradiance thresholds (§4);
2. the three-case agreement gate, with disagreements treated as design bugs (§4);
3. legibility at the lowest tier with judging-time post effects disabled (§4);
4. a G0 gate with explicit blind-playtest numbers (§9).

The mirror theatre itself becomes a cabinet type in chapter 3 (§3.5). The proposal is kept
outside the repository.
