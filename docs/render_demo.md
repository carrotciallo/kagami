# Offscreen rendering diagnostic demo

`kagami_render_demo` renders the pinned Avocado glTF sample with the existing renderer,
without a window or simulation loop. It centers the model at the origin and scales its largest
bounding-box dimension to 2 meters. The fixed camera is at `(0, 0, 3)`, looking down `-Z`, with
EV100 = 12. One white directional light travels along `-Z` at 20,000 lux; the environment is black.

The output is 640 × 360 SDR, accumulated over 64 static frames with deterministic frame-index
sampling seeds (`0..63`). This is a fixed single-model diagnostic tool, not a general viewer or
frame-time benchmark. The build cooks the pinned Avocado model; the app loads the cooked
asset through `AssetLibrary`.

```bash
cmake --preset dev
cmake --build --preset dev --target kagami_render_demo
build/dev/apps/kagami_render_demo --validation sync
build/dev/apps/kagami_render_demo --validation gpuav
```

By default each run creates a new `kagami-render-demo-*` directory in the OS temporary directory
(`/tmp` on Linux) and prints its path. `--output /tmp/kagami-capture-name` selects a different
**new** directory; its parent must already exist. Existing directories are refused so a failed
run cannot be confused with an older capture. `--validation off` is the default.

| File | Representation |
| :--- | :--- |
| `color.ppm` | Binary P6, RGB8, sRGB transfer and Rec.709 primaries after ACES 2.0 SDR output |
| `entity_ids.u32` | One native-endian uint32 per pixel; 0 = background, 1 = the glTF object, including all its primitives |
| `depth.f32` | One native-endian IEEE float32 per pixel; infinite Reverse-Z, near = 1, background = 0 |
| `diagnostics.json` | Dimensions, byte order, row order, camera/light settings, instance-to-entity mapping, sample count and seed range, captured and timed frame numbers, and per-pass GPU intervals and milliseconds |

Both raw arrays are tightly packed in row-major order from top left to bottom right, with no
header or row padding. Use `width`, `height`, and `byte_order` in the JSON to decode them.
Visibility instance indices are mapped through the submitted instances; they are not entity IDs.
For a non-background pixel, positive camera-forward distance in meters is `near_m / depth`.
This is axial distance, not Euclidean distance from the camera.

The app copies the final readbacks into CPU-owned memory, then renders two further frames to
recycle that frame's slot and publish its timestamps. The exported timings therefore describe
the captured frame, including its readback pass. Pass intervals may overlap across queues;
summing their durations is not the frame time. Validation instrumentation also changes timings.

The app checks Vulkan validation before writing output files, and fails if the model is
absent/black, visibility and depth disagree, depth is nonfinite or outside `[0, 1]`, required
timestamps are missing, file output fails, or validation emits a warning/error. The renderer GPU
suite additionally checks analytic Reverse-Z depth, nearest surface selection, picking, and all
readback formats together at an odd 65 × 63 extent. `apps.render_demo.sync` and
`apps.render_demo.gpuav` run this demo under `ctest` on GPU hosts.

## LDR-FLIP golden comparison

The test-only `kagami_ldr_flip` library independently implements the color and feature pipelines
in [Andersson et al. (2020)](https://doi.org/10.1145/3406183), sections 4.1–4.3. It accepts tightly
packed RGB8 or float RGB in sRGB or linear Rec.709, rejects nonfinite/out-of-range floats, and
uses 67 pixels/degree with replicated borders. The demo and room regression suites share this
implementation; no external FLIP header is fetched. There is no HDR-FLIP path.

```sh
cmake --build --preset dev --target kagami_render_demo kagami_renderer_gpu_tests \
    kagami_render_demo_compare kagami_ldr_flip_tests
ctest --preset dev -R '^renderer\.(ldr_flip|render_demo\.golden\.(sync|gpuav))$'
```

`renderer.render_demo.golden.{sync,gpuav}` renders a fresh 64-sample capture, then compares
`color.ppm` with `tests/data/render_demo_avocado.ppm`. Both **mean ≤ 0.01** and **p95 ≤ 0.05**
must pass. These are FLIP error values in `[0,1]`, not percentages or byte differences. Mean is
the arithmetic mean over every pixel, including the background. P95 is the unweighted
nearest-rank percentile: sort the per-pixel errors and select `ceil(0.95*N)-1` (zero-based).
This bounds the typical worst 5% independently of the mean; it does not bound the maximum.

Every run prints its `/tmp/kagami-render-demo-golden.*` directory and removes it on success.
On a threshold failure it
exits nonzero and retains `error.ppm`: grayscale RGB8, `round(255*FLIP)` in each channel,
black = 0 and white = 1. The candidate image and diagnostics remain beside it. Normal tests
never update the committed golden. Missing supported hardware skips unless
`KAGAMI_REQUIRE_GPU=1` is set; validation warnings/errors fail either pass.

Regenerate explicitly, inspect the new image and error map, and review the binary diff before
committing. Run from the repository root:

```sh
directory=$(mktemp -d /tmp/kagami-render-demo-regenerate.XXXXXX)
build/dev/apps/kagami_render_demo --validation sync --output "$directory/capture"
build/dev/tests/kagami_render_demo_compare tests/data/render_demo_avocado.ppm \
    "$directory/capture/color.ppm" "$directory/error.ppm"
# After reviewing an intentional rendering change, replace the golden explicitly:
cp "$directory/capture/color.ppm" tests/data/render_demo_avocado.ppm
```

The current golden was captured on Intel Arc B390 / ANV (Mesa 26.2.8) on 2026-12-10
after Converge switched to the Phase 7a reference path tracer (`1d3f6f0`).
SHA-256: `019f65302280beafe08cdb0ee03d74820948c138427da6d270b31c10f49bdc24`.
Against the previous golden the new image measured mean 0.006672642 and p95 0.047066830;
the thresholds are unchanged.

The initial golden was a 691,215-byte 640×360 P6 capture generated on Intel Arc B390 / ANV,
Mesa 26.2.8, on 2026-12-09, with engine/assets at `9705c80`. Its SHA-256 is
`cece3e5cb745c7cac4a6b45b3c1ca90c68d6b8074f727c209365ac7539cff056`.
It renders the pinned CC0 Avocado sample (source/license in `assets/LICENSES.md`). Repeated dev
captures on Arc under both validation modes match at mean/p95 = 0. The first ASan cook exposed
[a BC7 asset defect (#6)](https://github.com/carrotciallo/kagami/issues/6): mean 0.028771243,
p95 0.245513603, with visible stripes/speckles. It was isolated to a BC6H/BC7 partition-lookup
symbol collision; [the linkage fix (#8)](https://github.com/carrotciallo/kagami/pull/8) also
invalidates the old cooker cache. Local integration with that fix on main `ab04bce` passes both
dev and ASan Sync/GPU-AV captures at 0/0 using their own normally cooked assets. Those measurements use the original Mirror-0 capture.

The maintainer also measured RX 7900 XT / RADV / Mesa 26.3.1 on an idle GPU, using main
`d3b6531` with the cooker fix and this harness. Both Sync and GPU-AV comparisons against the
same Arc-produced golden yielded mean **0.001150127**, p95 **0.009943208**, with zero validation
messages ([measurement](https://github.com/carrotciallo/kagami/pull/7#issuecomment-7537628924)).
These Radeon measurements predate the Phase 7a capture above.
