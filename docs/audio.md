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
  leaves that file. `cmake/KagamiPatchSteamAudio.cmake` corrects a SIMD load, which faults on
  unaligned data without IPP, and two lines that keep MinGW from compiling it.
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
  impulse response    ── one slot ──►
  finished voices     ◄── event ring ──
```

- The audio thread is the callback of a `platform` output. It pulls blocks from `Mixer::render` and
  never allocates, locks, waits or logs. Every buffer and voice exists from `Mixer::create` on.
- Commands and events use single-producer single-consumer rings. Parameters that change every frame use one
  slot per voice in which the latest value wins.
- **Ownership of a voice**: `play` writes the parameters, then publishes the start. The slot and the
  reference to the sound stay taken until the audio thread reported the end, so nothing is reused while
  it plays. Voice ids are never reused, and the audio thread ignores a stop for an earlier id. Both
  rings hold the most that can be pending under these rules: an output that stalls overflows nothing.
- An impulse response waits in one slot. While the audio thread has not taken it, `setReverb` refuses
  the next one and the caller comes back with its latest.
- The HRTF lookups use scratch memory inside the data set, so each mixer owns its own copy.
- Rendering sets flush-to-zero for its own duration and restores the caller's floating-point state.

## 4. Mixer (`engine/audio`, L1)

- 48 kHz, 32-bit float, stereo for headphones. The mixer works in blocks of 256 frames (5.3 ms) and
  hands out any number of frames.
- **Voices**: 64. `play` fails when all are in use. Choosing what to drop is up to the runtime (§6).
- **Chain of a spatial voice**: read with cubic interpolation at the pitch rate, mixed down to mono →
  gain and distance attenuation `min distance / max(distance, min distance)` → three-band equalizer
  (below 800 Hz, up to 8 kHz, above) for air absorption and the acoustic band gains of §7 → HRTF,
  interpolated between directions. The loudest band moves into the gain and the equalizer keeps the
  others at 1/16 or more, because its filters are not stable at a gain of zero.
- A voice that is not spatial (music, interface) keeps its two channels and takes only the gain.
- **No clicks**: gains approach their target over about 20 ms and ramp linearly inside a block; the
  equalizer and the HRTF crossfade between blocks. `stop` fades within one block, and so does a start
  in the middle of a sound. A sound that starts at its beginning keeps its own attack.
- **Reverb**: every spatial voice adds its mono signal, scaled by its send, to one bus. The bus is
  convolved with a stereo impulse response of up to 1.5 s (288 blocks). A new response crossfades within
  one block.
- **Limiter**: one block of look-ahead, so the output never exceeds −0.2 dBFS and never clips.
  Both ears share its gain.

## 5. Outputs (`engine/platform`, P1)

- `AudioOutput` calls a function for each block of interleaved float frames: for the default
  device or, while there is none, for the null output. A lost or
  changed default device reopens by itself; the mixer does not notice. A thread of the output does
  that, never the callback, and it ends the old callback before the new one starts.
- **PipeWire** is loaded with `dlopen`, then **ALSA** the same way, so no target links either.
  **WASAPI** runs in shared mode with an event callback. All three convert 48 kHz float stereo to what
  the device takes: PipeWire by itself, ALSA through its `default` device, WASAPI with
  `AUTOCONVERTPCM`.
- **Null** paces the callback by the clock and discards the frames. CI and machines without a sound card
  use it. It counts an underrun when a block took longer to render than to play, not when the
  operating system woke it late. Tests that need the samples call `Mixer::render` themselves, which
  makes them deterministic.

## 6. Runtime, scripting and MCP (P2)

- **`AudioSource`** names a sound and holds gain, pitch, minimum distance, playback (loop or once),
  spatial, playing, and the time, which every tick advances. It is part of snapshots, the state hash and replays. What the audio
  thread plays is not: each frame the runtime compares the sources with the running voices and starts,
  seeks or stops voices.
  - `AudioPlayer` does this, once per frame. A voice is left alone while it is within 100 ms of its
    source. That covers the time until a voice starts (up to 50 ms with ALSA, 21 ms more for Opus)
    and frame jitter. Beyond that, and when the source went back in time, the voice fades out and a
    new one starts at the time of the source.
  - Voices of sources fade out once the world has not ticked for 50 ms, and start again at their time
    afterwards.
  - A sound that does not loop and is past its end plays nothing.
- **One-shots**: `kagami.play_sound(sound, options)` records an event once its handler has
  succeeded, at most 16 per call. The player takes the events of every tick since the last frame (at
  most the latest 256); they are not part of the state hash. A rollback, and a world made from a
  snapshot, adds an event of its own: it stops the one-shots that started after the snapshot. Ticks
  simulated from there on play theirs.
- The listener is the active camera. Positions relative to it are computed in double precision. When
  more than 64 sounds are audible, the quietest wait. Sounds below −80 dB have no voice.
- **`.kaudio`**: 48 kHz, one or two channels, with the exact number of frames. Sounds of up to 10 s are
  stored as 16-bit PCM, longer ones as 20 ms Opus packets with a table of offsets, decoded by the audio
  thread from memory. The meta of a sound can choose either format.
  - The file records the frames that the encoder puts in front (pre-skip); the decoder drops them, so
    starts and loops are exact.
  - A start in the middle needs 80 ms of packets first. The voice decodes one packet per block until it
    has them, then fades in, so that a seek costs no more than playing.
  - Decoder states and buffers of all voices exist from `Mixer::create` on.
- A tight loop is better as PCM: Opus joins the end and the start only approximately.
- MCP: `scene_describe` lists the cooked sounds, `audio_source_set` sets a source, `audio_voices` lists
  what is heard.

## 7. Ray-traced acoustics (P3)

- **Who owns what**: `renderer` traces and returns plain data (structs in `shader_lib`). `runtime` picks
  the sources, the 32 loudest of those that are spatial, and passes the results on. `audio` turns
  energies into responses. Further sources play without occlusion and reverb.
- **Acoustic material**: absorption, transmission (three bands each) and scattering, stored next to the
  visual material. A material's meta names a preset such as `"acoustic": "brick"`. Without one,
  transmissive materials act as glass, cutout ones as foliage and the rest as plaster.
- **`acoustics` pass** (compute, `RayQuery` against the frame's TLAS), for up to 32 sources:
  1. *Direct*: rays from the listener to points on a sphere around the source. A ray that hits surfaces
     carries the product of their transmission, over at most 8 of them. The mean per band is the band gain
     of the voice.
     - A closed solid counts once, where the ray enters it; a double-sided surface at every hit.
     - Light proxies and the meshes of the source's own entity let the ray pass.
     - Points that the source's centre cannot see are left out, so that the sphere does not reach through
       a wall or door. A listener inside the sphere uses the centre only.
  2. *Reflections*: paths from the listener with up to 8 bounces. Every hit connects to one random
     source, weighted by the number of sources, with the distance clamped to at least 0.5 m. The
     arriving energy goes to a histogram over time (10 ms bins, three bands) and to the total of
     that source. Time counts from the arrival of the direct sound, which the mixer does not
     delay either.
- **Response and send**: the histogram gives only the shape. A response is noise, different per ear,
  with the square root of the histogram as its envelope per band, scaled to unit energy. The send of a
  source is the square root of its total. The room therefore counts once.
- Results come back like those of the exposure pass: read when the frame slot comes round again, 2
  frames later, without a stall. Direct gains are used as they are, since the mixer smooths them. The
  histogram and the totals are averaged over time; `resetHistory` clears them and drops the results
  still under way.
- When the normalized histogram changed by more than 10 % (sum of absolute differences), a job makes a
  new response. One job runs at a time.
- A frame without spatial sources records no pass.

## 8. Failure

- No output device: the null output runs, one warning is logged and the game goes on.
- Sounds are read from disk when they first play, on the frame thread. That is a few
  megabytes at most, since long ones are Opus. One that cannot be read is silent, with one warning.
- The renderer without ray tracing results (first frames, headless simulation): no occlusion, no reverb.

## 9. Gates

| Gate | Check |
| :--- | :--- |
| A-rt | Rendering with starts, stops, moves and new impulse responses calls no allocation function and locks no mutex (both interposed); with P2 also while decoding Opus |
| A-spatial | Noise from the right reaches the right ear earlier by 0.6–0.75 ms and louder by more than 10 dB, mirrored to the left; distance and air absorption follow §4 |
| A-click | Starting, stopping, looping and moving voices creates no sample step above that of the same signal at rest, plus 10 % |
| A-limit | 64 loud voices stay at or below −0.2 dBFS |
| A-underrun | A run on the null output reports no underrun (§5); 30 minutes on a real device by hand (`-L soak`): none on PipeWire, 2026-12-24 |
| A-replay | Snapshot → tick → rollback restores the state hash and the expected voices, also when the ticks after it differ; three replays agree in every hash |
| A-door | A door that closes lowers the direct band gains within 3 frames, and opening it restores them |
| A-reverb | A hall decays longer than a small room, and the open air has no reverb. `resetHistory` leaves nothing of the room before |
| A-race | One thread controls while another renders: clean under TSan |
| A-cost | CPU time of 64 spatial voices with reverb per block, and GPU time of the pass, recorded per machine. Budgets on the development machine: 25 % of a block (1.3 ms) and 0.5 ms |
