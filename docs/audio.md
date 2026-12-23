# Audio & RT Acoustics LLD — Phase 9b

Low-level design for Charter §17 and roadmap [Phase 9b](./roadmap.md#phase-9b--audio--rt-acoustics).
Buses, music states and sound events are Phase 9c.

## 1. Scope and stages

| Stage | Content | Verified by |
| :--- | :--- | :--- |
| P0 | `engine/audio`: mixer, voices, HRTF, convolution reverb, limiter; default HRTF data | CPU tests |
| P1 | `platform` outputs: PipeWire, ALSA, WASAPI, null; real-time thread; soak test | CPU tests, soak by hand |
| P2 | Cooked sounds (`.kaudio`, PCM and Opus), `AudioSource` component, replay, Luau and MCP access | CPU tests |
| P3 | Acoustic materials, ray-traced occlusion, transmission and reflections, door gate | GPU tests |
| P4 | Benchmarks, sample scene, docs, phase close | All gates of §9 |

## 2. Dependencies and data

Approved 2026-12-23 after the check of the bundled licences.

- **Steam Audio 4.8.1** (Apache-2.0). Only its DSP sources are compiled, 23 files: HRTF database,
  binaural effect, equalizer, overlap-save convolution and what they include. Its scene, simulation,
  baking and serialization parts are left out, and with them FlatBuffers, libmysofa, Embree, Radeon
  Rays, TrueAudio Next, IPP and FFTW. The public C API reaches all of those parts, so the adapter
  (`engine/audio/src/spatial.cpp`) uses the C++ classes of the pinned version. No type of theirs
  leaves that file.
- **PFFFT** (BSD-like), at the commit Steam Audio pins: its FFT.
- **dr_wav 0.14.6** (public domain or MIT-0) in the cooker and **libopus 1.6.1** (BSD-3-Clause) come
  with P2.
- **Default HRTF**: the [FABIAN database](https://doi.org/10.14279/depositonce-5718.4) of TU Berlin
  (CC-BY-4.0). Steam Audio's built-in data set (CIPIC) has a licence of its own that the asset rules
  do not list, so it is not used.
  - `assets/audio/fabian.khrtf` holds 25 × 72 directions of 256 samples at 48 kHz, as 16-bit integers
    (1.8 MB).
  - It was made from `FABIAN_HRIR_measured_HATO_0.sofa`: nearest measurement (at most 1.4° away),
    diffuse-field equalized with `FABIAN_CTF_measured_inverted_smoothed.sofa`, resampled from
    44.1 kHz and cut to 256 samples, which drops 0.02 % of the energy.

## 3. Threads

```text
simulation / frame thread                        audio thread (real time)
  play, stop          ── command ring ──►          render(): voices ─► HRTF ─► sum ─► limiter ─► device
  per-voice params    ── latest-value slots ──►                 └─► reverb send ─► convolution ─┘
  impulse response    ── triple buffer ──►
  finished voices     ◄── event ring ──
```

- The audio thread is the callback of a `platform` output. It pulls blocks from `Mixer::render` and
  never allocates, locks, waits or logs. Every buffer and voice exists from `Mixer::create` on.
- Commands and events use single-producer single-consumer rings. Parameters that change every frame use one
  slot per voice in which the latest value wins, so an output that stalls cannot overflow a queue.
- A sound stays referenced by the control side until the audio thread reported the end of its last voice.
- Rendering sets flush-to-zero for its own duration and restores the caller's floating-point state.

## 4. Mixer (`engine/audio`, L1)

- 48 kHz, 32-bit float, stereo for headphones. The mixer works in blocks of 256 frames (5.3 ms) and
  hands out any number of frames.
- **Voices**: 64. `play` fails when all are in use. Choosing what to drop needs priorities, which arrive with
  the runtime (§6).
- **Chain of a spatial voice**: read with cubic interpolation at the pitch rate, mixed down to mono →
  gain and distance attenuation `min distance / max(distance, min distance)` → three-band equalizer
  (below 800 Hz, up to 8 kHz, above) for air absorption and the acoustic band gains of §7 → HRTF,
  interpolated between directions.
- A voice that is not spatial (music, interface) keeps its two channels and takes only the gain.
- **No clicks**: gains approach their target over about 20 ms and ramp linearly inside a block; the
  equalizer and the HRTF crossfade between blocks. `stop` fades within one block.
- **Reverb**: every spatial voice adds its mono signal, scaled by its send, to one bus. The bus is
  convolved with a stereo impulse response of up to 1.5 s. A new response crossfades within one block.
- **Limiter**: one block of look-ahead, so the output never exceeds −0.2 dBFS and never clips.

## 5. Outputs (`engine/platform`, P1)

- `AudioOutput` opens a device and calls a function for each block of interleaved float frames. A lost or
  changed default device reopens by itself; the mixer does not notice.
- **PipeWire** is loaded with `dlopen`, then **ALSA** the same way, so no target links either.
  **WASAPI** runs in shared mode with an event callback.
- **Null** paces the callback by the clock and discards the frames. CI and machines without a sound card
  use it. Tests that need the samples call `Mixer::render` themselves, which makes them deterministic.

## 6. Runtime, scripting and MCP (P2)

- **`AudioSource`** names a sound and holds gain, pitch, minimum distance, loop, spatial, and the time
  like `Animator` does. It is part of snapshots, the state hash and replays. What the audio thread
  plays is not: each frame the runtime compares the sources with the running voices and starts, seeks
  or stops voices. A rollback therefore needs no special case.
- **One-shots**: `kagami.play_sound(sound, options)` records a transient event of the tick, like
  contact events. Ticks that a rollback simulates again play nothing twice.
- The listener is the active camera. When more than 64 sources are audible, the quietest wait.
- **`.kaudio`**: 48 kHz, one or two channels. Sounds of up to 10 s are stored as 16-bit PCM, longer ones
  as 20 ms Opus packets with a table of offsets, decoded by the audio thread from memory. Opus
  decodes without allocating. Both limits can be set per sound.
- MCP gains a tool that lists the audible voices with their gains and occlusion.

## 7. Ray-traced acoustics (P3)

- **Acoustic material**: absorption, transmission (three bands each) and scattering, stored next to the
  visual material. A material's meta names a preset such as `"acoustic": "brick"`.
- **`acoustics` pass** (compute, `RayQuery` against the frame's TLAS), for up to 32 sources:
  1. *Direct*: rays from the listener to points on a sphere around the source. A ray that hits surfaces
     carries the product of their transmission. The mean per band is the band gain of the voice.
  2. *Reflections*: paths from the listener with up to 8 bounces. Every hit connects to one random
     source and adds the arriving energy to a histogram over time (10 ms bins, three bands) and to
     the total of that source, which sets its reverb send.
- Results return through an asynchronous readback, 1–3 frames late, and never stall a frame. The histogram is
  averaged over time. When it changed enough, a job turns it into an impulse response (noise shaped
  by the decay per band) and hands it to the mixer.
- A frame without spatial sources records no pass.

## 8. Failure

- No output device: the null output runs, one warning is logged and the game goes on.
- A sound that is not loaded yet is silent and starts at its current time once it is there.
- The renderer without ray tracing results (first frames, headless simulation): no occlusion, no reverb.

## 9. Gates

| Gate | Check |
| :--- | :--- |
| A-rt | Rendering with starts, stops, moves and new impulse responses performs no allocation and takes no lock (instrumented) |
| A-spatial | A source to the right reaches the right ear earlier by 0.6–0.75 ms and louder by more than 10 dB, mirrored to the left; distance and air absorption follow §4 |
| A-click | Starting, stopping, looping and moving voices creates no sample step above that of the signal itself |
| A-limit | 64 loud voices stay at or below −0.2 dBFS |
| A-underrun | A run on the null output reports no underrun; 30 minutes on a real device by hand (`-L soak`) |
| A-replay | Snapshot → tick → rollback restores the state hash and the expected voices; one-shots play once |
| A-door | A door that closes lowers the direct band gains within 3 frames, and opening it restores them |
| A-reverb | A hall decays longer than a small room, and the open air has no reverb |
| A-cost | CPU time of 64 spatial voices with reverb per block, and GPU time of the pass, recorded per machine |
