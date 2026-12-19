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
