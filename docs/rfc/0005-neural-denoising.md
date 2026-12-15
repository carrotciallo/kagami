# RFC 0005 — Neural Denoising

Status: Draft · Date: 2026-12-15 · Research track (Charter §23), Phase 7b ([rendering.md](../rendering.md) §6)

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
  arithmetic (§3.5 there: a copy-only à-trous iteration costs 70 % of a real one). A network
  that adds feature maps adds bandwidth. Budget: at most +1 ms at native 4K over the
  hand-written path, and preferably a net saving.
- **Hardware.**
  - RADV on the RX 7900 XT exposes `VK_KHR_cooperative_matrix` (RDNA 3 WMMA, fp16). It exposes
    neither `VK_EXT_cooperative_vector` nor fp8 (vulkaninfo, 2026-12-15).
  - RDNA 2 has no matrix units, so it falls back to the hand-written denoiser.
  - NVIDIA is verified on Colab (#151), and a local A3000 is planned.
- **Charter §23.** The path is optional, sits behind a capability check, and its fallback is
  always tested. Inference never decides gameplay.
- **Dependencies.** Training is offline Python (PyTorch, BSD-3; NumPy, BSD-3) on a Colab L4.
  The owner approved this on 2026-12-15. It lives under `tools/` and is never linked into the
  engine or required by `ctest`. Trained weights are our own output (Apache-2.0), cooked like
  any other asset, with their training commit and dataset hash recorded.

## 3. Non-goals

- Replacing ReSTIR or the radiance cache, or hiding biased sampling.
- Joint denoising and super-resolution in the first iteration. TAAU (Stage 5b) stays separate,
  as do vendor RR adapters (roadmap 7b).
- Denoising the translucent pass (§9) before the opaque path proves out.

## 4. Plan

### N0 — Dataset and evaluation harness (first; useful without any network)

- **Capture mode.** `kagami_mirror0 --capture … --dump-denoiser` writes each Temporal frame's
  denoiser inputs as raw fp16 planes with a JSON header (no image-library dependency):
  - demodulated diffuse and specular radiance;
  - hit distances;
  - diffuse and specular albedo;
  - normal, roughness, depth;
  - surface and virtual motion;
  - `HistoryResetMask`.

  The Converge frame of the same pose is the target, demodulated with the same factors. A
  1920×1080 frame with about 24 fp16 channels is ~100 MB, so the dumper writes random 256²
  crops per frame (seeded) plus one full frame per view for evaluation.
- **Content.**
  - The 19 gallery views and the Mirror-0 A4 room.
  - Camera paths: the existing Temporal moves, plus orbit and dolly variants per view.
  - Light toggles for antilag.
  - Held-out views for validation: no view trains and validates.
- **Metrics.**
  - Temporal64 vs Converge RMSE and in-house LDR-FLIP per view, using the same script for the
    hand-written denoiser and for networks.
  - A temporal-stability term: frame-to-frame luminance change on static pixels.

  These numbers become the baseline table every later stage must beat. They also gate future
  hand-written changes, which today are judged by eye.

### N1 — Model, trained offline (Colab L4)

- **Shape.** Kernel prediction inside the existing pass structure, not an image-to-image U-Net.
  A small per-pixel network (1×1 and 3×3 convolutions over the guide features already read)
  predicts:
  - the à-trous edge-stopping weights for each iteration;
  - the temporal blend factor that replaces the firefly limit, antilag and history-fix
    heuristics.

  Its output is a set of weights for filters we already run, so a failure degrades towards
  the current denoiser, and it cannot hallucinate detail.
- **Loss.** Demodulated L1 against Converge, plus a gradient term and a temporal term over
  short sequences (Hasselgren et al. 2020). Report SMAPE on radiance.
- **Size.** Parameters and layer widths are chosen so the per-pixel MACs fit the cooperative-
  matrix throughput budget measured in N2. A layer is not "cheap" until it is measured on RDNA 3.
- **Infrastructure.**
  - `tools/denoiser_train/`: dataset loader, model, training loop and weight export.
  - Runs from the #151 Colab recipe. The dataset is uploaded as compressed crop shards.
  - Seeds and the dataset hash are recorded with the weights.

### N2 — Slang inference and the go/no-go gate

- **Kernels.** Inference in the `dn_temporal` and `dn_atrous` kernels via
  `VK_KHR_cooperative_matrix` from Slang, fp16 weights in a cooked asset. A capability check
  selects the path; otherwise the hand-written path runs.
- **Tests.**
  - Slang inference matches the PyTorch export on fixed inputs within tolerance (GPU suite).
  - The furnace and `1/N` bypass tests run unchanged.
  - Sync and GPU-AV validation pass with zero messages.
- **Go/no-go, measured before any polishing.** All three must hold, otherwise the track
  closes with its numbers recorded:
  - at most +1 ms over the hand-written denoiser at native 4K on the RX 7900 XT;
  - lower Temporal64 RMSE and FLIP than the hand-written denoiser on at least 15 of the 19
    views;
  - no view worse by more than 2 %.

### N3 — Vendor reconstruction (roadmap 7b, unchanged)

DLSS Ray Reconstruction via NGX as an optional `engine/rhi/src/` adapter on NVIDIA. It is
verified on Colab and later on the A3000, and measured against the same N0 harness.

## 5. Risks

- **Domain gap.** The gallery is small and synthetic. Mitigations: held-out views, the Mirror-0
  room, camera-path augmentation, and later Prism Atelier content (RFC 0004).
- **Temporal instability.** Per-frame weights can flicker. The temporal loss term and the
  stability metric in N0 are the guard.
- **Bandwidth.** Extra feature planes cost more than the arithmetic (RFC 0002 §3.5). The model
  reads only planes the denoiser already reads, and writes only weights it consumes in-register
  or the next pass already expects.
- **RDNA 3 throughput.** WMMA fp16 is the only matrix path on the reference GPU. If it misses
  the budget, the track stops at N1 with an offline result, and DLSS RR remains the NVIDIA
  option.

## 6. Open questions

- Whether the temporal-blend network replaces `dn_stabilize`'s YCoCg clamp as well, or only
  `dn_temporal`'s heuristics.
- Whether glossy reflections need virtual-motion features as network input or keep the current
  motion selection.
- How weights version with shader changes: retrain on every input-signal change, or freeze
  the signal contract per weight release.
