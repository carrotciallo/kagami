# Stress-7b speckling diagnostic (#216)

Full 20,000-instance Stress-7b cooked v6 bundle, stock scene camera at tick 0,
Intel Arc B390 (PTL), Mesa ANV 26.3.2, Vulkan core validation, 960 × 540 SDR,
EV100 10, Mirror-0 `view_capture` in Converge mode. Original accumulation
series from `a1888db` used the app default quality. The single repeat used
`--quality low` on main `aee085c` with the same assets and capture parameters.

![Same shaded crop at 2, 16, 64, and 256 frames](accumulation-crops.png)

The crop is x=[450,680), y=[235,395), measured in 8-bit SDR after Pillow
RGB-to-L conversion. Pixel-wise RMSE against the 256-frame image is
**32.97 → 11.84 → 6.42** at 2/16/64 frames.
The decrease supports undersampling as the dominant source of the broad
speckling. A few dark marks remain visible at similar locations near the
foreground column in higher accumulations; the images do not identify
their cause. A matched flat-material control has not been run.

![Latest-main full-scene 2-frame Low Converge repeat](main-low-2-sdr.png)

The repeat exited 0; its PNG is byte-identical to the earlier 2-frame PNG
(SHA-256 `1e5c33d32657365dcb9614d33c07e23001308c39adaf7d0d3f2092bafee46423`). The raw [series](original-series-vulkan.log)
and [repeat](main-low-vulkan.log) logs report core validation and emit no
warnings/errors. This is not GPU-assisted validation. Capture telemetry is
preserved in [JSON](capture-telemetry.json).

Both successful full captures used an isolated **local diagnostic** app
build with Geometry/Textures/AS/Transient/Staging limits of 2/4/3/4/7 GiB.
No renderer or default-budget change is part of this evidence branch. The
recorded [stock 8 GB attempt](default-8gb-vulkan.log) on `a1888db` failed
before its first frame: 1,042,634,816 + 37,748,928 > 1,073,741,824 bytes for
acceleration structures. This is not stock-tier acceptance or a driver A/B.
