# Stress-7b speckling diagnostic (#216)

Full 20,000-instance Stress-7b cooked v6 bundle, stock scene camera at tick 0,
Intel Arc B390 (PTL), Mesa ANV 26.3.2, Vulkan core validation, 960 × 540 SDR,
EV100 10, Mirror-0 `view_capture` in Converge mode. Original accumulation
series from `a1888db` used the app default quality (`high`). The single repeat used
`--quality low` on main `aee085c` with the same assets and capture parameters.

![Same shaded crop at 2, 16, 64, and 256 frames](accumulation-crops.png)

The crop is x=[450,680), y=[235,395), measured in 8-bit SDR after Pillow
RGB-to-L conversion. Pixel-wise RMSE against the 256-frame image is
**32.97 → 11.84 → 6.42** at 2/16/64 frames.
The decrease supports undersampling as the dominant source of the broad
speckling. A few dark marks remain visible at similar locations near the
foreground column in higher accumulations; the images do not identify
their cause. The flat-material control below narrows the source.

![Latest-main full-scene 2-frame Low Converge repeat](main-low-2-sdr.png)

The repeat exited 0; its PNG is byte-identical to the earlier 2-frame PNG
(SHA-256 `1e5c33d32657365dcb9614d33c07e23001308c39adaf7d0d3f2092bafee46423`). The raw [series](original-series-vulkan.log)
and [repeat](main-low-vulkan.log) logs report core validation and emit no
warnings/errors. This is not GPU-assisted validation. Capture telemetry is preserved in [JSON](capture-telemetry.json); note that
`p95`, `p99`, and `max` all saturate at `1621.18` nits in the 16/64/256-frame
captures (and `p95`/`p99` do at 2 frames).

Both successful full captures used an isolated **local diagnostic** app
build with Geometry/Textures/AS/Transient/Staging limits of 2/4/3/4/7 GiB.
No renderer or default-budget change is part of this evidence branch. The
recorded [stock 8 GB attempt](default-8gb-vulkan.log) on `a1888db` failed
before its first frame: 1,042,634,816 + 37,748,928 > 1,073,741,824 bytes for
acceleration structures. This is not stock-tier acceptance or a driver A/B.

## Flat-material control

One 256-frame Converge capture at `aee085c`, Low, on the same B390 / Mesa
ANV 26.3.2 with the same 960 × 540 camera and EV100 10. In a local cooked
asset copy, 200 stone model materials were made uniform (constant albedo,
roughness, and metallic; no base-color, normal, or metal/rough maps).
The scene, mesh files, and lamp model/emission were unchanged. This was
a material-only asset change, not an engine patch; it used the same
temporary diagnostic caps. The capture exited 0 with no core validation
warnings/errors in the [raw log](flat-control-vulkan.log).
[Full flat render](flat-control-256-sdr.png) · [telemetry](flat-control-telemetry.json).
Replacing the stone textures raised median luminance (`p50`) from `122.04` to
`343.32` nits (~2.8× brighter overall).

![Original and flat materials, with a matched upper-column crop](flat-control-comparison.png)

The original material pattern is gone, but rows of small dark marks near
the top of the foreground column remain at matching positions. The removed
texture maps are not necessary to reproduce these marks. This does not
establish whether geometry, visibility/shading, or another sampling effect
is responsible; it is not grounds to close #216. A targeted next test would
inspect primary hit/normal and shadow visibility at the marked pixels,
rather than repeat the full accumulation series.

## Cause of the residual marks: Mesa ANV primitive index truncation (2026-12-23)

The marks match a known ANV defect, the one behind #65. Mesa 26.3 pairs triangles in the BLAS and
allows primitive indices up to 65,535 apart, but Xe3 keeps only 5 bits of the difference. A hit on
the second triangle of such a pair then reports the wrong `primitiveIndex`. `reference_pt` fetches
the position and normal of that other triangle, so the pixel is shaded somewhere else: darker or
brighter than its surroundings.

![B390 marks, RX 7900 XT, and CPU simulation of the truncation](primitive-index-truncation.png)

The four panels show x=[560,780), y=[0,160).

- **The scene and `reference_pt` are not at fault.** The same camera, geometry and 256 Converge frames
  on an RX 7900 XT (RADV 26.3.2) show no marks, with either material set. A double-precision CPU ray
  tracer over the same cooked columns shows none at LOD0 to LOD3 either.
- **The truncation predicts where the marks are.** The simulation finds, for each triangle, the
  partners it could be paired with whose lower index is more than 31 away, and shades the index that
  5 bits would leave. Of the clearly dark B390 pixels (more than 30 % below their 7 x 7 median), 80 %
  are at least half covered by such triangles, against 11 % of unmarked pixels (x=560–839,
  y=2–199). The match is best with the prediction unshifted.
- The simulation does not reproduce Mesa's choice of pairs, so it marks more pixels than B390 does.

The foreground column is two intersecting columns (scatter entries 10433 and 18036); their seam is
the dark band next to the marks. It is unrelated to them.

Fixed in Mesa main by MR !47441 (merged 2026-12-15). The 26.3.3 release does **not** contain it:
`pair_triangles.comp` still allows 65,535. Mesa 26.2.8 predates the pairing. Not yet verified: a
B390 capture on 26.2.8 or on Mesa main.
