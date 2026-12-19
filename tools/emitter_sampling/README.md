# Two-level finite-emitter sampling prototype

Run `python3 tools/emitter_sampling/compare.py`. It is CPU-only and uses deterministic
synthetic fixtures, **not** cooked Stress-7b or Mirror-0 measurements. Within each row
the flat and hierarchical tables use identical geometry, transforms, radiance, and draw count.
Timings compare the same Python Vose builder on this host; they are not renderer timings.

The shared mesh table selects a triangle with probability proportional to its object-space
area. The outer table selects instances by emitted radiance (including sidedness in a
renderer) times total object-space area times RMS area stretch. The RMS is computed in
constant time from area-weighted normal second moments. The prototype exercises diagonal
transforms; for a general affine transform the area vector transforms by the cofactor matrix
(C), and the squared RMS is `trace(C M C^T)/area` with
`M = sum(area * n n^T)`. A general implementation must store the off-diagonal moments too.
Analytic finite lights would use their existing power, with no second table; this
prototype does not model analytic lights or the directional/sky/finite mixture.

The conditional area PDF is `p(instance) * p(triangle | mesh) / area_world`. Include the
finite-selection probability outside this expression; for solid angle multiply by
distance squared / absolute cosine. The same probabilities must be used at BSDF hits and
ReSTIR candidate construction. Positive-area triangles have support for nonsingular
transforms. Degenerate triangles have zero contribution; a collapsed sampled triangle
under a singular transform must be treated as a null draw, not retried without accounting
for the change in proposal. The flat distribution is preserved for uniform scale, but
not necessarily for anisotropic transforms; exact PDF does not imply equal variance.

Illustrative repeated-mesh result (400 instances, 20 × 2,000 triangles):
16,000,000 → 491,200 packed bytes, ~329 → 20 ms cold build, ~0.13 ms for a warm
instance-only rebuild. These are logical payload estimates: current GPU schema has
12-byte AliasEntry + 8-byte EmissiveTriangle; proposal uses 12-byte shared entries
and assumes a 12-byte outer entry plus 16-byte instance metadata, before allocator
padding or frame copies. Anisotropic fixture: TV ≈ 0.0466, relative variance per
draw on the emission-only scalar integral ≈ 0.0265 versus the emission-weighted
flat proposal. This is not a claim about visibility or rendered variance.

Before renderer integration, validate the proposal against cooked scene inputs.
Then compare Stress-7b walk staging, CPU rebuild, GPU frame-span and completion
interval, plus Mirror-0 GPU cost and the R-DI/M1 quality gates. No GPU behavior
or defaults are changed here.

## Actual full Stress-7b emissive mesh

Run `python3 tools/emitter_sampling/stress7b.py COOKED_MESH` with the schema-6 mesh
whose manifest entry is `stress7b/mesh/10`. The full fixture has 400 instances
of that same lamp, all with the same emission and scale (0.25, 0.34, 0.25)
and varying yaw. Rotation preserves area, so comparing one exact conditional
gives the joint TV for all 400 identical instance marginals; no 60-million-entry
CPU allocation is necessary for the distribution comparison.

Measured 150,152 triangles/lamp, 60,060,800 in the flat table. Estimated packed
bytes: 1,201,216,000 flat per slot and 1,813,024 hierarchical (99.85% smaller).
Exact joint TV 0.00560420; emission-only per-draw relative variance 0.00039109.
On the same Fedora host, Python took 51.20 ms for the **one-lamp** flat
conditional, 69.54 ms for hierarchical cold build, and 0.098 ms for a warm
instance-only rebuild. These are not full flat rebuild or renderer timings.
The run used about 89 MiB peak CPU RSS. GPU integration and gates remain.

The current shader uses one uniform for finite alias selection and two for
barycentrics. Integration needs another independent uniform for the inner
alias or a correctly remapped conditional uniform from the chosen outer
alias interval (with empty/end intervals handled); do not reuse the outer
choice or either barycentric uniform as the inner draw without remapping.
Update both sample generation and reverse PDF on BSDF hits together.

## Actual Mirror-0 mesh emitters

Checked the schema-6 cooked Mirror-0 bundle and scene transforms. The five
opaque emissive parts were BoomBox (6,036 triangles), Lantern (872, 1,248,
3,274), and WaterBottle (4,510), with uniform scale on each model. Other models
in this bundle had zero material emissive factor. Using the cooked areas and
scene scales in the same comparison, the mesh-only payload was 318,800 → 191,420
bytes, exact TV zero, Python flat build 6.68 ms, hierarchical cold 7.62 ms,
and warm 0.006 ms. This scene has no reuse across those five parts, so expect
less gain and an extra sampling lookup after integration. The timings exclude
the scene's unchanged analytic Spot and Rect finite lights, as well as the
separately sampled directional light. GPU time and quality remain unmeasured.


A separate C++ full flat build used 60,060,800 records, matching the Vose work
and buffers but starting from precomputed object-space area vectors. Time was
1,048 ms (236 ms weights/records and 813 ms alias), peak RSS ~2.02 GiB. Run from
a scratch directory after adding `--dump-normals bench-normals.bin` to the cooked
Stress-7b command, then compile `flat_build.cpp` with `c++ -O3 -std=c++20`. This
does not time the full renderer or GPU upload. The hierarchy timings above are
from Python and should not be compared as a C++ speedup.

The experimental runtime switch is `kagami_mirror0 --two-level-emitters`;
the default remains flat. The nested mesh conditionals are stored in one
persistent device-local buffer, uploaded through the existing upload/publish
passes only when the ordered unique emissive mesh roster changes. The
outer alias and instance registry remain frame-slot uploads; transforms
or material intensity rebuild only those arrays. This does not establish
that the complete scene fits the stock 8 GB budget.

Existing M1/R-DI quality assertions can exercise the alternate path without
changing their scene or tolerances by running the corresponding cases of
`kagami_renderer_gpu_tests` with `KAGAMI_TEST_TWO_LEVEL_EMITTERS=1`.
