# Offscreen rendering diagnostic demo

`kagami_render_demo` renders the pinned Avocado glTF sample with the existing renderer,
without a window or simulation loop. It centers the model at the origin and scales its largest
bounding-box dimension to 2 meters. The fixed camera is at `(0, 0, 3)`, looking down `-Z`, with
EV100 = 12. One white directional light travels along `-Z` at 20,000 lux; the environment is black.

The output is 640 × 360 SDR, accumulated over 64 static frames with deterministic frame-index
sampling seeds (`0..63`). This is a fixed single-model diagnostic tool, not a general viewer or
frame-time benchmark. It currently loads `Avocado.glb` through the prototype runtime glTF loader
and will migrate to cooked assets when Phase 5a removes runtime glTF loading.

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
