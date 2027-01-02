# Benchmark (`kagami_bench`)

Fixed shots and camera moves that measure how fast the engine is and how good its picture is, the same way every time.
A change to sampling, denoising or reconstruction is judged with it, before and after.

## 1. Running it

```bash
cmake --build build/release --target kagami_bench kagami_bench_bistro # downloads 1.6 GB, then cooks for minutes
build/release/apps/kagami_bench                                      # 3840x2160, High, native surfaces
build/release/apps/kagami_bench --scale auto                         # dynamic resolution for 60 fps
build/release/apps/kagami_bench --quality ultra --scale 1 --out /tmp/kagami-bench-ultra
build/release/apps/kagami_bench --tests bucket,mirror                # some of the tests
build/release/apps/kagami_bench --watch                              # in a window, in real time, with live counters
```

It needs no display, except with `--watch`. The report goes to `build/<preset>/bench/results`, or `--out`: `index.html`
to look at and `results.json` to compare. The first run traces the references, which takes about 2 to 4 minutes for each
test on an RX 7900 XT; they are kept in `build/<preset>/bench/references` until the test changes. `--samples 0` leaves
them out, and with them the metrics that need one. After a change to the light transport itself, remove that directory.

`--watch` shows the counters of the frame: frame rate and time, internal resolution, the time of each pass, memory and
streaming. Space stops the time, N goes on to the next test, F3 hides the counters, Escape ends. It measures nothing.

The content is the Amazon Lumberyard Bistro (CC BY 4.0, `assets/LICENSES.md`) with a scene and scripts of its own. It is a
release of this repository, which `cmake/KagamiFetchBistro.cmake` fetches by SHA-256. Without it the engine builds and passes
its tests as ever. `--plan`, `--assets` and `--game` measure another game.

## 2. What it runs

A plan (`apps/bench/bistro.bench.json`) lists the tests. Each of them starts the game anew with its scripts, physics and recorded
input (`kagami_player --input`), goes one tick on per frame, whatever the GPU takes for it, and puts a camera of its own
over it. So every run shows the same frames. The settings are those of a player, through the same functions as in
`kagami_player`.

| Test | Shows | Looks for |
| :--- | :--- | :--- |
| `bucket` | Satin metal, bottles, a thin stand | Spots that boil, light outlines, a stand that turns transparent |
| `glasses` | Wine glasses, plates and cutlery | Glass that flickers, highlights that jump |
| `mirror` | A flat mirror close by | Elliptic spots, mirrored textures that look painted |
| `fans` | Turning fans under a bright ceiling | Trails, shadows that lag |
| `bar` | Brass taps, bottles, hanging glasses, bare lamps | Noise from many small lights on glossy things |
| `plants` | Leaves, flowers, a facade at night | Leaves that crawl, stems that vanish |
| `door` | Brass handles, a lit room behind panes | Outlines, noise behind glass |
| `lamps` | The lamps of a room go off | Light that stays behind |
| `scooter` | A scooter with a headlight passes | Trails, light and shadows that lag |
| `walk`, `street` | Camera moves inside and outside | Blur and trails in motion, spots |
| `turn` | A quarter turn in half a second, then a stop | Smears, noise that settles slowly |
| `morning` | The street in the sun | Hard shadows, daylight |

The frames of a test count for the speed from its start on, after 120 frames of settling. Within it, some consecutive
frames (`images`) are read back as linear radiance, without lens effects. Those and the 30 frames after them do not count
for the speed, since a readback lets the clocks of the GPU fall.

- **Performance score**: 100 times the mean frame rate of all counted frames.
- **Picture score**: of all limits in the plan, how close the picture comes to them on average; 100 when it meets all.

## 3. Metrics

All of them use the luminance as it is shown, `y / (y + 2k)`, in which `k` is what the exposure of the test turns into middle
gray. So dark and bright places count as the eye sees them, and neither a display nor a tone curve matters. They are in
percent, for each region of the picture.

| Metric | What it is | Fault |
| :--- | :--- | :--- |
| `flicker` | Standard deviation of a pixel over the frames, mean | Fine noise |
| `boiling` | The same of the means of 8x8 blocks, 99th percentile | Spots that come and go |
| `blotch` | Distance of blocks from the reference, 99th percentile | Spots and wrong light |
| `error` | The same, mean | Light that lags or is lost |
| `outline` | Distance from the reference beside edges in depth, root mean square | Light or dark outlines |
| `trail` | Distance of blocks that something uncovered in the last 4 ticks, mean | Trails |
| `detail` | Share of the gradients of the reference that the picture has, away from edges | Blur; higher is better |

`flicker` and `boiling` mean nothing where the camera or an object moves, so the plan has no limits for them there.

A reference is the unbiased path tracer (`Accumulation::Converge`, 2048 samples) at the tick of the last frame that is read
back, at half the size of the frames, which are reduced for the comparison. It has noise of its own, so it comes in two halves of
independent samples: `outline` and `detail` multiply what the one half says by what the other says, and the noise averages
out. The other two compare means of blocks. Still, compare runs with each other, not only with the limits.

The limits were set once, before the work that they judge, and stay: `flicker` and `boiling` at what one no longer sees on
each kind of surface, and the others at 1.05 times what Ultra at 100 % measured on 2027-01-01 (`trail`: what the surface
around has at rest plus 0.5). Meet them by a better picture. No setting meets all of them yet.

A number does not replace a look at the picture. The report has, at full size, the reference and three of the frames
of each region next to each other, and a map of where blocks changed.

## 4. Adding a test

Add an object to `tests`. Ticks are 1/60 s, `images` is the first frame after the start and how many, `rect` is left, top, right and
bottom as shares of the picture. A camera with more than one key moves in a straight line between them. A region may have a
limit for any metric; the others are only reported. A fault that a player reports and no test shows gets one first,
which fails.
