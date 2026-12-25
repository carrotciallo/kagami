# Orthographic Views

An orthographic view shows the scene with parallel rays: things keep their size on screen at any
distance. `CameraDesc::orthographicHeight`, and the fields of the same name in the `Camera` and
`VirtualCamera` components, turn it on: meters the view is high, 0 for a perspective view.

## 1. Projection and depth

Charter §4 prescribes infinite reverse-Z for 3D. An infinite range does not exist with parallel rays,
because depth is linear in the distance. The view therefore has a **finite reverse-Z range**: 1 at
`nearPlane`, 0 at 1 km (`makeReverseZOrthographic`). `D32_SFLOAT` resolves 0.06 mm at the near end of
that and more finely at the far end. Depth tests, the Hi-Z pyramid and its reductions keep their
direction.

> **Proposed to the owner, not yet part of the Charter:** §4 "Clip Space & Depth" gains "orthographic
> views use a finite reverse-Z range".

The camera must stand in front of everything it is to show; how far away does not change the image,
except through fog and aerial perspective, which count the distance from the camera's plane.

## 2. What shaders use

`FrameConstants::eye` is the homogeneous camera position: (0, 0, 0, 1), or the unit direction towards the
viewer and 0. `common/geometry.slang` derives the view from it:

| Function | Perspective | Orthographic |
| :--- | :--- | :--- |
| `cameraRay` | through the pixel | the view direction |
| `cameraRayOrigin` | 0 | the pixel's point on the plane through the camera |
| `directionToViewer(p)` | `-normalize(p)` | `eye.xyz` |
| `viewDistance(p)` | `length(p)` | distance from the camera's plane |
| `footprintDistance(p)` | `length(p)` | `orthographicDistance`, the same everywhere |
| `pixelSizeAt` | grows with the distance | the same everywhere |
| `previousSkyClip` | the direction, reprojected | the pixel itself |

`viewDistance` is a length along the ray: G-buffer `position.w`, fog, aerial perspective, sorting.
`footprintDistance` is for tolerances that follow the pixel size: similarity tests, denoiser footprints,
levels of detail. **`orthographicDistance`** is the distance at which a perspective view of 1 radian has
pixels as large as this one, `orthographicHeight / (2 tan 0.5)`. A pass must not take either from
`length(position)`.

## 3. Passes that differ

- **Levels of detail** (raster clusters, BLAS levels): the threshold in pixels applies at
  `orthographicDistance`, on the CPU through `equivalentFov`. For the BLAS level, page and drop angle of
  an instance, which may be off screen, it is the distance from the axis of the view if that is longer.
- **Radiance cache**: a cell's level follows the same measure. The distance from the camera would make
  cells large only because the camera stands far back.
- **Froxel fog**: slices are planes parallel to the image, over the same 100 m from the camera. A camera
  further away than that sees the closed form beyond the grid. Reprojection takes the previous frame's
  slice along the current view direction.
- **Depth of field and vignette** do not exist with parallel rays; the lens fields have no effect.
- **Vendor upscalers and frame generation** expect a perspective view: they get the depth
  `near / viewDistance` and the field of view 1 radian. DLSS Ray Reconstruction rebuilds positions from the
  depth, so it falls back to the engine's denoiser and TAAU.

## 4. Verification

- `makeReverseZOrthographic`: `tests/core/math_color_test.cpp`; blends: `tests/runtime/camera_test.cpp`.
- Coverage, motion and picking of a quad at 1, 40 and 900 m, and the real-time image against `Converge` with
  fog, glass, metal and a lamp, still and with a moving camera: `renderer_orthographic_test.cpp`.
- Gate D-d (docs/rendering.md §6.3) also runs in an orthographic view, with the same limits.
