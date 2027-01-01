# RFC 0005 — Neural Denoising

Status: **Superseded 2027-01-01** · Date: 2026-12-15 · Research track (Charter §23), Phase 7b
· External review: Gemini 4 Neon, 2026-12-15

> The engine now denoises and upscales with a published network, Open Image Denoise 3, without training one of its
> own ([rendering.md §7.4](../rendering.md#74-open-image-denoise-3-upscaleroidn-rhisrcoidncpp)). The denoiser written by hand that this RFC builds on, its dumps
> (`--dump-denoiser`, `Readback::Denoiser`) and `tools/denoiser_train/` are gone; Git has them up to `514d9f92`. The text
> below is the record of the study, and its section numbers of rendering.md are those of its date.

The owner put a learned denoiser on the agenda (2026-12-15) and offered a Colab L4 for training.
This RFC scopes it. It covers what a network should and should not fix, the cost envelope set by
RFC 0002, a dataset and evaluation harness that comes first, and a staged plan with go/no-go
gates. The hand-written denoiser stays: it is the non-neural fallback that Charter §23 requires,
and it remains the test baseline. Nothing here changes a gate yet.

## 1. Motivation

The split-signal denoiser (§6.2) works, but most of its quality now comes from hand-tuned
heuristics. Each gallery fix moves a threshold that another view depends on:

- **Firefly limit.** It went from `mean + 3σ` to `mean + 6σ`, then gained a history floor of
  `16 · (max(m1, stable) + σ_temporal)` (2026-12-14). In `gallery_night` it still cut the exact
  mirror reflection of a field of small emitters to black, because a deterministic bright pixel
  on a dark sphere looks like a firefly to a 3×3 window (#168). Mirrors now skip the limit, which
  is another special case.
- **Temporal confidence and antilag.** In view 06, glossy ReSTIR GI samples turned into
  fireflies under camera motion until their temporal confidence was capped by lobe shape (#171).
  The denoiser sees only the result, so it cannot tell signal from noise.
- **Sparse specular, 1-spp glossy returns, SSS and thin-wall transport** each carry their own
  `sparse`, `glossy` or `thin` flags with their own constants.

Learned denoisers address this class of problem: they estimate per-pixel filter weights from
features instead of global thresholds (KPCN, Bako et al. 2017; recurrent autoencoder, Chaitanya
et al. 2017; neural temporal adaptive sampling and denoising, Hasselgren et al. 2020; neural
feature affinities, Işık et al. 2021).

What a network does **not** fix: missing samples. In `gallery_night` the floor reflected in a
mirror was also black at the input, because one NEE sample among a thousand 3 cm emitters almost
never lands in a 0.15-roughness lobe. That needed MIS on specular continuations (#168), and a
network would only guess. Sampling fixes stay first. The denoiser is judged on inputs that are
already unbiased.

## 2. Constraints

- **Signal contract** (Charter §10.4, §13 Invariant 6): demodulated diffuse and specular with
  hit distances and guide buffers in; remodulation with the same clamped factors out. The
  unbiased `1/N` bypass for furnace tests and MCP captures is untouched. Mirror, emissive and
  sky bypasses stay unless the network beats them on the gates.
- **Native performance** (RFC 0002): at native 4K on the RX 7900 XT the hand-written denoiser
  costs 7.3 ms of a 38–41 ms frame. It is bound by full-screen reads and writes, not by filter
  arithmetic (§3.5 there: a copy-only à-trous iteration costs 70 % of a real one). Budget: at
  most +1 ms at native 4K over the hand-written path, and preferably a net saving. §4.1 turns
  this into byte and MAC limits.
- **Hardware.**
  - RADV on the RX 7900 XT exposes `VK_KHR_cooperative_matrix` (RDNA 3 WMMA, fp16 inputs with
    fp16 or fp32 accumulators, 16×16×16 tiles). It exposes neither `VK_EXT_cooperative_vector`
    nor fp8 (vulkaninfo, 2026-12-15).
  - RDNA 2 has no matrix units, so it falls back to the hand-written denoiser.
  - NVIDIA is verified on Colab (#151), and a local A3000 is planned.
- **Charter §23.** The path is optional, sits behind a capability check, and its fallback is
  always tested. Inference never decides gameplay.
- **Dependencies.** Offline Python only, under `tools/denoiser_train/`, never linked into the
  engine and never required by `ctest`:
  - N0 evaluation: Python 3 standard library and NumPy (BSD-3). No image library: the capture
    writes raw planes, including the 8-bit display images.
  - N1 training: PyTorch (BSD-3) on a Colab L4, approved by the owner on 2026-12-15.

  Trained weights are our own output (Apache-2.0), cooked like any other asset, with their
  training commit and dataset hash recorded.

## 3. Non-goals

- Replacing ReSTIR or the radiance cache, or hiding biased sampling.
- Joint denoising and super-resolution in the first iteration. TAAU (Stage 5b) stays separate,
  as do vendor RR adapters (roadmap 7b).
- Denoising the translucent pass (§9) before the opaque path proves out.
- A per-pixel `HistoryResetMask` target. The engine does not write one yet (rendering.md §6.1);
  the dataset carries what the denoiser actually uses instead (§4.2).

## 4. Plan

### 4.1 Cost model

Measured numbers come first; these estimates only size the search space.

- **Bytes.** One full-screen Rgba16F plane at native 4K is 66 MB. At the RX 7900 XT's 800 GB/s
  (nominal; the copy floor in RFC 0002 §3.5 is consistent with ~650 GB/s sustained), each extra
  plane read *or* write costs ~0.1 ms. The +1 ms budget therefore allows **8–10 extra
  full-screen accesses (4–5 write-and-read round trips) in total**, before any arithmetic. The
  network reads the planes the hand-written passes already read and writes no feature maps:
  per-pixel layers stay in registers or LDS inside the existing dispatches.
- **MACs.** RDNA 3 WMMA peaks at about 103 TFLOP/s fp16 on the 7900 XT at boost clock (dense).
  Assuming 20–30 % of peak from Slang on RADV at sustained clocks (to be measured), 1 ms at 4K
  (8.3 Mpx) allows roughly **1,000–1,600 MACs per pixel** for the whole network.
- **Cooperative-matrix shape.** WMMA multiplies 16×16×16 tiles, so 16 pixels form the M
  dimension and layer widths are multiples of 16. `VK_KHR_cooperative_matrix` loads tiles from
  memory, not from per-thread registers: features are packed into LDS first, which costs LDS
  traffic and a barrier per layer. The first model is therefore `32 → 16 → 16`: one hidden
  layer of 16 and 16 outputs that hold the k ≤ 16 filter parameters, 768 MACs per pixel.
- **Three À-Trous dispatches.** `dn_atrous` runs once per step (1, 2, 4). Running the network in
  each would triple its cost, and fusing the iterations needs ~40 KiB of LDS (RFC 0002 §3.5).
  The network therefore runs once, at the end of `dn_temporal`, and writes one Rgba8Snorm
  parameter plane that the iterations read: one 33 MB write and one read each, ~0.2 ms of the budget.

### 4.2 N0 — Dataset and evaluation harness (first; useful without any network)

**Capture mode.** `kagami_mirror0 --capture DIR --dump-denoiser SEED` runs the normal gallery
capture (Converge, then Temporal64 under TAA at native scale) and also writes denoiser dumps to
`DIR/<scene>.dn/`. The renderer gains one readback flag, `Readback::Denoiser`:

- A `dn_readback` pass copies the planes right after `dn_temporal`, before the first À-Trous
  iteration overwrites its ping-pong target, so they are exactly what the hand-written filter
  saw. The render graph orders it by resource versions like any other pass. A second pass,
  `dn_readback_filtered`, copies the À-Trous output after its last iteration, the input of
  `dn_compose`.
- It needs Temporal accumulation with the internal extent equal to the output extent (TAAU at
  scale 1, no dynamic resolution), so the gallery's jittered TAA frames are dumped unchanged.
  The renderer checks this; `Session::renderView` keeps TAAU for it, unlike the internal
  Motion/Visibility/Depth readbacks.
- The planes go to one buffer shared by the frame slots (285 MiB at 1080p), not to the
  per-slot readback buffers. Two per-slot copies would exceed the 512 MiB staging budget. A
  frame's planes must be read before the next frame that requests them, which the capture
  does.
- The copied targets gain `TransferSrc` usage only on frames that request the readback; the
  persistent fast history always has it.
- A dumped capture renders the same pixels as an undumped one: the SDR PNGs and luminance
  telemetry of `mirror0` are byte-identical with and without `--dump-denoiser`.

**Planes.** Planar (one channel after another), at 1920×1080. Radiance-like planes are fp16:

| Plane group | Channels | Type | Source |
| :--- | ---: | :--- | :--- |
| `diffuse` rgb + `hit_distance` | 4 | fp16 | demodulated, pre-exposed diffuse signal |
| `specular` rgb + `hit_distance` | 4 | fp16 | demodulated, pre-exposed specular signal |
| `direct` rgb | 3 | fp16 | demodulated, pre-exposed direct light of rough lobes, over the sum of both albedos (version 2) |
| `diffuse_albedo`, `specular_albedo` rgb | 6 | fp16 | the stored demodulation factors |
| `emission` rgb | 3 | fp16 | emission and background, added after remodulation |
| `normal` xyz + `roughness` | 4 | fp16 | shading normal G-buffer |
| `temporal_diffuse`, `temporal_specular`, `temporal_direct` rgb + `sigma` | 12 | fp16 | `dn_temporal`'s output: the slow history and filter standard deviation that feed À-Trous |
| `filtered_diffuse`, `filtered_specular`, `filtered_direct` rgb + `sigma` | 12 | fp16 | the last À-Trous iteration's output; `atrous.py` must reproduce it |
| `fast` | 4 | fp16 | the fast history: luminance and hit distance per signal; its hit distances set the À-Trous radii |
| `motion` xy | 2 | fp16 | surface motion in pixels |
| `output` rgb | 3 | fp16 | the hand-written denoiser's final radiance (after TAA), pre-exposed |
| `target` rgb | 3 | fp16 | the Converge radiance of the same pose before aerial perspective, froxel fog and post effects (`Readback::Accumulated`), pre-exposed |
| `target_final` rgb | 3 | fp16 | the same Converge frame's final radiance, which `output` is compared with |
| `position` xyz + `distance` | 4 | fp32 | camera-relative position G-buffer (distance 0 = empty); f16 steps reach 0.25 m at the gallery's 1 km floor |
| `instance` | 1 | uint32 | VisBuffer instance id, the guide `dn_temporal` uses for disocclusion |
| `display_output`, `display_target` rgb | 6 | uint8 | SDR display images, full frames only |

Pre-exposed means nits × `exposure`, with `exposure = 1 / (1.2 · 2^EV100)` as in the engine,
clamped to 6·10⁴ like the signals. Together with `vertical_fov` in the header, these planes
reproduce `dn_atrous` (plane distance, normal and luminance weights, radius from `fast`).
`dn_temporal`'s reprojection additionally needs the per-frame matrices and jitter and a reset
start; those fields are added with N1b (§4.3), not before.

**Targets.** Converge produces one combined radiance, not a diffuse/specular split, so the
target cannot be demodulated per signal. Training and evaluation compare remodulated radiance,
`diffuse' · diffuse_albedo + specular' · specular_albedo + emission`, against `target`. Three
mismatches remain and are handled by view selection and masks, not by the network:

- Aerial perspective and fog are applied after remodulation (13 of the 18 gallery scenes use
  the Atmosphere sky). `target` is therefore Converge's accumulation history
  (`Readback::Accumulated`), read before `spatial` adds aerial perspective and froxel fog and
  before every post effect. Sky pixels already carry aerial perspective in both signals.
  Converge traces height fog inside `reference_pt`, so the fog view's `target` still contains
  it; that view stays excluded (below).
- Transmissive and alpha-blended surfaces bypass the opaque denoiser; `reference_pt` traces
  them into `target`. `glass`, `prism`, `particles` and the fog view are excluded from the
  training loss until the translucent pass is in scope (§3).
- DoF, motion blur and post effects blur `target` but not the denoiser input. `post_dof`,
  `post_tiltshift`, `post_motion` and `post_bloom` are excluded from the training loss.
- The Temporal frames are jittered single samples per pixel; Converge is box-filtered. The
  loss compares 2×2 block means as well as pixels, as gate D-a does with 4×4 blocks, so the
  network is not rewarded for blurring edges towards the box filter.

The remaining **opaque subset** is `mirror0`, `anisotropy`, `clearcoat`, `foliage`,
`iridescence`, `metals`, `night`, `sheen`, `spotlights`, `sss_decals` and `sunset`.

**File format** (`.kdn`): one line of JSON, space-padded so the planes start at a 64-byte
boundary, then the raw little-endian planes; plane offsets count from the end of that line.
The header records the format version, scene, frame index, crop origin and size, seed, EV100,
exposure, vertical field of view, pan rate, animate flag, whether `target` matches this frame's
pose, and each plane's name, dtype and offset. `head -1` shows it; NumPy reads it with
`frombuffer` at the offsets (`tools/denoiser_train/kdn.py`).

**Sampling.**
- Per view: the last 8 Temporal frames (57–64), 4 crops of 256² at seeded positions that stay
  fixed across those frames, so each crop is a short sequence for the temporal loss. About
  6.7 MB per crop and frame, 214 MB per view.
- One full frame per view at frame 64, for evaluation, about 224 MB.
- The 19 views (18 `gallery_*` scenes and the Mirror-0 A4 room) give about 8.3 GB per capture.
  Data lives in the build tree, never in Git; N1 uploads compressed shards.
- `target` matches only frames rendered at the Converge pose. With `--pan` that is frame 64
  only, and a fixed crop loses most of its overlap over 8 panned frames; with `--animate`, the
  Converge frame has a frozen world and no particles. The header says so, and the loader drops
  those samples from the loss.
- The seed only places the crops. Every capture renders the same Monte Carlo samples and
  re-renders Converge, so more data comes from new camera poses, not new seeds.

**Content.**
- The 19 views (`tools/denoiser_train/capture_views.py` holds each view's flags).
- Camera paths: the existing Temporal moves, then orbit and dolly variants per view, plus
  indoor and multi-light scenes beyond the gallery, which is mostly spheres on a sunlit floor.
- Antilag: moving occluders and continuously animated lights. A discrete light toggle restarts
  the denoiser history (rendering.md §6.1), so it never exercises antilag.
- Validation, fixed before any training: `iridescence`, `spotlights` and `clearcoat` are held
  out whole, and the orbit and dolly variants of `mirror0` are held out while its default pose
  trains. The room, the night emitters and SSS stay in training because each is the only scene
  of its kind.

**Metrics** (`tools/denoiser_train/eval_baseline.py`, NumPy only):
- RMSE of the SDR luma in 8-bit code values (Pillow's `L` weights), continuous with the gallery
  numbers in rendering.md §5.3 and the M9 notes;
- relative MSE on pre-exposed radiance luminance, `(x − y)² / (y² + 10⁻²)`;
- LDR-FLIP mean and p95 on the SDR display images, using a NumPy port of
  `tests/support/ldr_flip.cpp` (`ldr_flip.py`) that matches `kagami_render_demo_compare` to
  nine decimals;
- temporal stability on static views: mean absolute frame-to-frame luminance change of `output`
  over the dumped crop sequences, relative to the target's mean luminance;
- the reference noise floor: SDR RMSE between the 2048- and 4096-frame Converge references.

`verify_dump.py` checks a dump (headers, sizes, finiteness, value ranges, crops against the
full frame, FLIP parity). The baseline table for the hand-written denoiser is in §4.6; every
later stage must beat it, and it also gates future hand-written changes, which today are judged
by eye.

### 4.3 N1 — Model, trained offline (Colab L4)

- **Shape.** Kernel prediction inside the existing pass structure, not an image-to-image U-Net.
  A per-pixel MLP over the guide features the passes already read predicts filter parameters
  for filters we already run, so a failure degrades towards the current denoiser and cannot
  hallucinate detail. Two steps:
  - **N1a, spatial.** Input: `dn_temporal`'s output and the guides, exactly as dumped. Output:
    the four channels of the Rgba8Snorm parameter plane (§4.1), shared by all iterations:
    luminance, normal, plane and centre-weight scales, each `16^t` for `t = tanh(o)`, so 1/16 to
    16. Training rounds `t` to the snorm8 grid with a straight-through gradient, as the plane
    stores it; snorm keeps 0 exact, the hand-written value. The last layer starts at zero, so an
    untrained network is the hand-written filter, and every control has a non-zero gradient
    there. (A first draft used a filter strength clamped to 0..1 instead of the centre weight;
    it sat on the clamp at zero output and never trained.) The À-Trous filter is reimplemented in
    PyTorch, differentiable, and matches the engine on dumped frames before training. The
    temporal pass stays hand-written. N1a addresses spatial artifacts (wall mottling, the SSS
    blotches); the firefly and temporal-confidence problems of §1 live in `dn_temporal` and need
    N1b.
  - **N1b, temporal.** The network also predicts the temporal blend factor that replaces the
    firefly limit, antilag and history-fix heuristics. This needs reprojection in PyTorch
    (masked bilinear taps with the engine's surface checks, virtual motion for specular) and
    sequences that start from a reset as well as warm ones, so the dump gains the per-frame
    matrices, jitter and reset flag first.
- **N1a gate** (offline, before N2 integration): lower relative MSE and FLIP than the
  hand-written À-Trous on every held-out view, and no opaque-subset view worse by more than 2 %.
  Both sides are remodulated À-Trous outputs, `atrous(net)` against the dumped `filtered_*`,
  scored against `target` on covered pixels; the hand-written `output` is after `dn_compose`,
  aerial perspective and TAA and is not comparable. A view whose hand-written error is within
  1.5× of its reference noise floor (`spotlights`, §4.6) passes when it is no worse by more
  than 2 %, since a lower error there is below what the reference resolves.
- **Before L4 hours: the constant ablation.** `train.py --model constant` learns four global
  scales. If it captures most of the MLP's held-out gain, per-pixel prediction is not what
  helps on this data, and N1a waits for cold-start and moving-camera dumps (N1b's sequences).
- **Deferred after the pre-training review** (Gemini 4 Neon, 2026-12-15).
  - Separate diffuse and specular controls (8 instead of 4, a second Rgba8 plane). The
    per-pixel oracle reaches 26 % with the four shared controls, so their count is not yet the
    limit; revisit if the trained MLP stalls well below the oracle.
  - Cold-start (history length 1–16) and moving-camera frames, and a temporal stability term.
    The dump has only frames 57–64 of static or panning views, so N1a can learn scales that
    are too wide for young histories. N1b adds those sequences; until then the N2 antilag and
    disocclusion gates (D-b, D-c) catch it.
  N1b starts only if N1a passes and the N2 probe (§4.4) fits the budget.
- **Offline metrics.** The engine's SDR images come from the ACES 2.0 output transform, which
  has no Python port. Offline, networks are compared on relative MSE and on FLIP of a fixed
  proxy (`x / (1 + x)` per channel, sRGB-encoded), applied to both sides of the N1a gate.
  The SDR RMSE and FLIP gates are measured in the engine at N2.
- **Loss.** L1 on tone-mapped remodulated radiance, `max(x, 0) / (1 + max(x, 0))` per channel,
  against `target`, on covered pixels (empty pixels pass through À-Trous unchanged) and 2×2
  block means; plus a gradient term over covered pairs; plus for N1b a temporal term over the
  8-frame sequences (Hasselgren et al. 2020). Opaque-subset views only, now including
  `post_bloom`, `post_dof` and `post_tiltshift`, whose `target` precedes the post effects.
- **Sampling.** Each step draws 256² windows from the dumped crops and, half the time, from
  the full frame, flipped and transposed at random: dn_atrous's taps are symmetric under both,
  and the inputs use `n·v` rather than world-space normals. AdamW, 200 warmup steps, cosine
  decay to 5 %, gradient clipping at 1; the held-out score is logged every 500 steps and the
  best checkpoint kept.
- **Size.** `32 → 16 → 16` (768 MACs per pixel) with fp16 weights. The N2 probe (§4.6) rules
  out a 32-wide hidden layer in this kernel shape.
- **Infrastructure.**
  - `tools/denoiser_train/`: dataset loader, model, training loop and weight export.
  - Runs from the #151 Colab recipe. The dataset is uploaded as compressed shards and copied to
    the runtime's local disk once per session.
  - Checkpoints (model, optimizer, step, RNG states, commit, dataset hash) go to Drive every
    ~15 minutes with an atomic rename, and every run resumes from the latest one.
- **Local results** (2026-12-15, CPU PyTorch 2.15, `atrous.py`, `parity.py`, `model.py`,
  `train.py`, `smoke.py`).
  - **Parity.** On the full frames of `mirror0` and `sunset`, `atrous.py` reproduces the
    dumped `filtered_*` planes bit for bit on 99.94–99.98 % of the pixels. The worst pixel is
    off by 6 fp16 ulps, from GPU `exp` and `sqrt`. This needs fp16 rounding toward zero
    between iterations: RADV rounds Rgba16F storage writes toward zero. Round-to-nearest leaves
    a uniform +0.11 % bias after three iterations. Other drivers may round differently, so
    parity is re-run per vendor before its data is used.
    With three signals and five iterations (2026-12-22, `mirror0` and `metals`): 99.7–99.98 %
    bit for bit, 99.9th percentile within 1 ulp.
  - **Smoke** (§4.6 step 2).
    - gradcheck passes in float64 on a 16² patch with sky, mirror and depth-edge pixels.
    - The untrained network scores exactly the hand-written loss.
    - 100 steps on two `mirror0` crops end 12.3 % below it (9.6 % before the centre weight
      replaced the dead strength control).
    - A run interrupted at 50 steps and resumed lands within 0.23 % of the uninterrupted one.
      Multi-threaded CPU runs are not bit-reproducible, so the check allows 1 %.
  - **The 15 % overfit target was lowered to 5 %, and to 3 % on 2026-12-22.** With the direct
    signal split off and the energy-conserving filter, the same 100 steps end 4.7–4.9 % below
    the hand-written loss: four shared scales have less left to gain. The points below predate that.
    - Three parametrizations of the controls (bounds 4× and 16×, tanh and sigmoid) and eight
      3×3 neighbourhood features all stop at a 9–10 % drop. All of them still had the dead
      strength control.
    - Optimizing the four controls per pixel directly reaches 26 %. That is an upper bound
      that fits each pixel to the target, not something a per-pixel network can generalize to.
    - The trained network pushes the luminance and normal scales to their bounds almost
      everywhere: on these converged static crops the hand-written edge-stopping is stricter
      than the target needs. Training on the full dataset, with held-out views and temporal
      stability, has to show whether that holds beyond one view.

### 4.4 N2 — Slang inference and the go/no-go gate

- **Prerequisites** (landed with the probe).
  - `rhi::OptionalFeatures::cooperativeMatrix`: `VK_KHR_cooperative_matrix` with a 16×16×16
    fp16 subgroup shape from `vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR`, a required
    compute subgroup size of 32, `shaderFloat16`, 16-bit storage and the Vulkan memory model at
    device scope, enabled together.
  - `rhi::ComputePipelineDesc::requiredSubgroupSize`, with full subgroups.
  - The Slang capability is per target (`kagami_add_slang_spirv(... CAPABILITIES
    spvCooperativeMatrixKHR)`), not global. Declaring it switches a module to the Vulkan memory
    model, which changed the SPIR-V of all 38 engine shaders when tried globally. The network
    therefore lives in its own module, and the hand-written `dn_temporal` stays unchanged as
    the fallback. Without the feature, the hand-written path runs.
- **Throughput probe first.** Before N1 training finishes, a standalone Slang compute kernel
  runs the N1a-shaped MLP on random weights at native 4K on the 7900 XT (§4.6 lists the cases).
  It gives the measured MAC rate that replaces §4.1's estimate. If the probe alone exceeds
  1 ms, the track stops before integration.
- **Kernels.** Inference at the end of `dn_temporal` (§4.1), fp16 weights in a cooked asset.
- **Tests.**
  - Slang inference matches the PyTorch export on fixed inputs within tolerance (GPU suite).
  - The furnace and `1/N` bypass tests run unchanged.
  - Sync and GPU-AV validation pass with zero messages.
- **Go/no-go, measured before any polishing.** All must hold, otherwise the track closes with
  its numbers recorded:
  - at most +1 ms over the hand-written denoiser at native 4K on the RX 7900 XT;
  - lower Temporal64 SDR RMSE and FLIP than the hand-written denoiser on every held-out view and
    on at least 9 of the 11 opaque-subset views;
  - no gallery view worse by more than 2 % on either metric;
  - temporal stability no worse than the hand-written denoiser on the static views;
  - the denoiser gates D-a, D-b and D-c and the TAAU gates pass with the network enabled,
    with their bounds unchanged.

### 4.5 N3 — Vendor reconstruction (roadmap 7b, unchanged)

DLSS Ray Reconstruction via NGX as an optional `engine/rhi/src/` adapter on NVIDIA. It is
verified on Colab and later on the A3000, and measured against the same N0 harness.

### 4.6 Baseline, training estimate and local smoke plan

**Baseline** (hand-written denoiser, main `2a64748` + the N0 dump, RX 7900 XT, RADV Mesa 26.3.1,
1920×1080, Temporal frame 64 under TAA at scale 1 against Converge 4096, crop seed 1). Flicker
is over frames 57–64 of the four crops, — for moving views. The reference floor is the SDR
RMSE between the 2048- and 4096-frame references, so the 4096 reference's own error is about
0.58 of it. † `target` does not match (`--animate`: frozen world, no particles).

| View | SDR RMSE | rel. MSE | FLIP mean | FLIP p95 | Flicker | Ref. floor |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `gallery_anisotropy` | 5.13 | 0.0086 | 0.0654 | 0.1578 | 0.0011 | 2.47 |
| `gallery_clearcoat` | 4.58 | 0.0127 | 0.0372 | 0.0853 | 0.0009 | 1.78 |
| `gallery_fog` | 10.73 | 0.0348 | 0.1401 | 0.2524 | 0.0029 | 3.82 |
| `gallery_foliage` | 5.90 | 0.0221 | 0.0423 | 0.1580 | 0.0008 | 1.31 |
| `gallery_glass` | 5.96 | 414.8888 | 0.0453 | 0.1504 | 0.0025 | 1.14 |
| `gallery_iridescence` | 6.43 | 0.0130 | 0.0445 | 0.1238 | 0.0014 | 2.61 |
| `gallery_metals` | 5.93 | 0.1325 | 0.0502 | 0.1736 | 0.0012 | 2.71 |
| `gallery_night` | 14.15 | 0.5152 | 0.0774 | 0.2938 | 0.0074 | 5.46 |
| `gallery_particles` † | 7.09 | 3.7161 | 0.0784 | 0.3703 | — | 1.19 |
| `gallery_post_bloom` | 8.74 | 0.0118 | 0.0402 | 0.1903 | 0.0006 | 4.69 |
| `gallery_post_dof` | 5.26 | 0.0032 | 0.0433 | 0.1383 | 0.0001 | 0.89 |
| `gallery_post_motion` | 9.61 | 2.5727 | 0.0442 | 0.2246 | — | 4.71 |
| `gallery_post_tiltshift` | 1.58 | 0.0009 | 0.0384 | 0.0741 | 0.0055 | 0.34 |
| `gallery_prism` | 4.82 | 0.0121 | 0.0516 | 0.1235 | 0.0015 | 0.76 |
| `gallery_sheen` | 4.00 | 0.0100 | 0.0324 | 0.0668 | 0.0013 | 0.61 |
| `gallery_spotlights` | 1.45 | 0.0004 | 0.0135 | 0.0422 | 0.0016 | 1.11 |
| `gallery_sss_decals` | 3.98 | 0.0045 | 0.0432 | 0.1163 | 0.0015 | 1.55 |
| `gallery_sunset` | 3.31 | 0.0302 | 0.0302 | 0.1077 | 0.0002 | 1.01 |
| `mirror0` | 3.84 | 0.0082 | 0.0481 | 0.0913 | 0.0010 | 2.84 |

Readings:
- `glass`, `particles` and `post_motion` have large relative MSE from pixels the opaque
  denoiser never sees (refraction, particles drawn after it, motion blur against a still
  reference); they are outside the opaque subset. `fog`'s mean remodulated `dn_temporal`
  output is 0.94 of the final output because fog is added after remodulation.
- In the opaque subset, `night` (14.2, floor 5.5) and `iridescence`, `metals` and `foliage`
  (5.9–6.4) are the weakest; `spotlights` and `sunset` are near their floors.
- Against the tree before #172 and #174, `glass` improved from 9.60 to 5.96 SDR RMSE, `night`
  from 16.12 to 14.15, `post_bloom` from 9.99 to 8.74 and `post_motion` from 10.72 to 9.61;
  every other view moved by at most 0.05.
- `verify_dump.py` passes on all 19 views, and the NumPy LDR-FLIP equals the C++ result to
  nine decimals on each.

**Training estimate** (external review, Gemini 4 Neon, 2026-12-15). On an L4 the MLP is not
the cost: the differentiable À-Trous and, for N1b, the 8-frame reprojection are memory-bound.

| Stage | Batch | Step (`torch.compile` / eager) | Steps | One run | Track, with ablations |
| :--- | :--- | ---: | ---: | ---: | ---: |
| N1a | 16 × 256² | 30 / 85 ms | 10k–30k | 5–45 min | 1–4 GPU-h |
| N1b | 4 × 8 × 256² | 170 / 380 ms | 15k–40k | 0.7–4.5 h | 3–14 GPU-h |

Total about 4–18 L4 GPU-hours; one run fits a Colab session with 15-minute checkpoints. N1b
needs per-frame activation checkpointing to stay well inside 24 GB.

**Local smoke plan** (RX 7900 XT, before paying for L4 time):
1. Dumps: capture with sync and GPU-AV validation (zero messages), then `verify_dump.py` with
   FLIP parity on every view.
2. Training code: a CPU-only PyTorch in a `/tmp/kagami-*` virtualenv (no ROCm needed);
   `gradcheck` of the À-Trous and reprojection on a 16² patch with sky, mirror and depth
   edges; a 100-step overfit on two crops that starts at the hand-written result, loses ≥ 15 %,
   and resumes from a checkpoint to the same loss; then 50 steps of the Colab notebook on a free
   runtime to check data staging and resume.
3. Probe: WMMA must appear in the RADV shader statistics with no VGPR spills; GPU output within
   2·10⁻² of an fp32 CPU reference; then 400 frames at native 4K (60 warm-up) for 768 and 1,536
   MACs per pixel, alone and fused with a mock À-Trous that reads the real guide planes.
   Green: the fused 768-MAC case adds ≤ 0.7 ms over `dn_atrous`. Yellow: 0.7–1.0 ms, N1a only.
   Red: > 1.0 ms, or no WMMA in the shader; the track stops.

**Probe result** (step 3, 2026-12-15; `rhi_coop_matrix_probe_gpu_test.cpp`, removed since, RX 7900 XT,
RADV Mesa 26.3.1, release build, 3840×2160, median of 400 frames after 60 warm-up). Each
8×8 tile is one 64-invocation workgroup of two wave32 subgroups. Weights go to LDS once per
workgroup, the features are packed into LDS, there is one barrier per layer, and the
accumulator is fp16.

| Kernel | Reads / writes per pixel | GPU time | VGPRs |
| :--- | :--- | ---: | ---: |
| mock À-Trous, step 1 | 5 + 8 × 4 Rgba16F / 2 Rgba16F | 0.833 ms | 96 |
| MLP alone, 768 MACs (`32 → 16 → 16`) | 5 Rgba16F / 1 Rgba8 | 0.671 ms | 72 |
| MLP alone, 1,536 MACs (`32 → 32 → 16`) | 5 Rgba16F / 1 Rgba8 | 1.92 ms | 120 |
| fused, 768 MACs | mock À-Trous + 1 Rgba8 | 0.880 ms | 144 |
| fused, 1,536 MACs | mock À-Trous + 1 Rgba8 | 2.10 ms | 144 |

- **Gate: green.** The fused 768-MAC case adds **+0.05 ms** over the mock À-Trous, including
  the Rgba8 parameter write. Two runs agreed within 2 µs. The 1,536-MAC case adds +1.27 ms,
  which is red on its own.
- The MLP hides behind memory at 768 MACs but becomes compute-bound at 1,536. The extra
  768 MACs per pixel cost 1.25 ms, about 10 TFLOP/s or 10 % of the WMMA peak, below §4.1's
  20–30 % assumption. LDS round trips and barriers, not WMMA issue, are the likely limit.
  Widening needs a different kernel shape first (weights in registers, fewer LDS round trips).
- **ISA.** RADV emits `v_wmma_f16_16x16x16_f16` in every MLP kernel: one per tile product,
  6 for the 768-MAC network and 12 for the 1,536-MAC network. Spilled VGPRs and SGPRs and
  scratch are 0 everywhere. LDS is 13 KiB per workgroup.
- **Accuracy.** Over 64×24 pixels, the fp16 outputs match an fp32 CPU reference within a worst
  relative error of 8.9·10⁻⁴ (768 MACs) and 1.5·10⁻³ (1,536 MACs), against a limit of
  2·10⁻². The inputs and weights are exact in fp16.
- **Validation.** Zero messages in the sync and GPU-AV passes (`rhi.gpu.*`) and in a sync run of
  the 4K case.
- **Deviations from the plan.**
  - The guide planes are synthetic: hashed values in the real formats and sizes, not
    rendered frames. Bandwidth is equal; cache behaviour on real content may differ.
  - The mock À-Trous is simpler arithmetically than `dn_atrous`.
  - The first pass after the plane-filling pass pays about 0.2 ms of its write-back, so an
    untimed settle pass runs first.

## 5. Risks

- **Domain gap.** The gallery is small and synthetic, and most of it is spheres on a sunlit
  floor. Mitigations: held-out views and poses, the Mirror-0 room, camera-path augmentation,
  extra indoor scenes, and later Prism Atelier content (RFC 0004).
- **Reference noise.** Converge at 4096 frames still holds noise on caustic and night-emitter
  paths. N0 reports the 2048-versus-4096 floor per view (§4.6); a view whose floor exceeds the
  baseline's error is excluded from the gate.
- **Target alignment.** Aerial perspective, translucency, post effects and jitter separate the
  denoiser's output from `target` (§4.2). Excluded views and masks keep them out of the loss;
  a remaining mismatch shows as a floor the network cannot beat on every view.
- **Temporal instability.** Per-frame weights can flicker. The temporal loss term and the
  stability metric in N0 are the guard.
- **Bandwidth.** Extra feature planes cost more than the arithmetic (RFC 0002 §3.5). The model
  reads only planes the denoiser already reads and writes one compact parameter plane.
- **RDNA 3 throughput.** WMMA fp16 is the only matrix path on the reference GPU, and the LDS
  staging that `VK_KHR_cooperative_matrix` needs may dominate. If the N2 probe misses the
  budget, the track stops at N1 with an offline result, and DLSS RR remains the NVIDIA option.

## 6. Open questions

- Whether the temporal-blend network replaces TAAU's neighborhood clamp as well, or only
  `dn_temporal`'s heuristics.
- Whether glossy reflections need virtual-motion features as network input or keep the current
  motion selection.
- How weights version with shader changes: retrain on every input-signal change, or freeze
  the signal contract per weight release.
