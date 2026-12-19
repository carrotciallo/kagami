# SPDX-License-Identifier: Apache-2.0
"""Offline hypothesis test for #251; does not load assets or call Vulkan."""
import argparse
import bisect
import math
import random
from time import perf_counter


class Alias:
    def __init__(self, weights):
        total = math.fsum(weights)
        self.pdf = [w / total for w in weights]
        n = len(weights)
        scaled = [p * n for p in self.pdf]
        small = [i for i, p in enumerate(scaled) if p < 1]
        large = [i for i, p in enumerate(scaled) if p >= 1]
        self.threshold = [1.0] * n
        self.alias = list(range(n))
        while small and large:
            s, l = small.pop(), large.pop()
            self.threshold[s], self.alias[s] = scaled[s], l
            scaled[l] -= 1 - scaled[s]
            (small if scaled[l] < 1 else large).append(l)

    def sample(self, rng):
        i = rng.randrange(len(self.pdf))
        return i if rng.random() < self.threshold[i] else self.alias[i]



def check_alias_residual():
    # Each nonempty outer alias interval maps back to [0,1). Compose interval
    # lengths analytically to check the same residual policy used by Slang.
    outer = Alias([1, 2, 0, 7])
    inner = Alias([0, 5, 3, 2])
    joint = [[0.0] * len(inner.pdf) for _ in outer.pdf]
    for slot, t in enumerate(outer.threshold):
        for emitter, length in ((slot, t), (outer.alias[slot], 1 - t)):
            if not length:
                continue
            for col, threshold in enumerate(inner.threshold):
                per_bin = length / (len(outer.pdf) * len(inner.pdf))
                joint[emitter][col] += per_bin * threshold
                joint[emitter][inner.alias[col]] += per_bin * (1 - threshold)
    assert all(math.isclose(mass, outer.pdf[i] * inner.pdf[j], abs_tol=1e-15)
               for i, row in enumerate(joint) for j, mass in enumerate(row))

def world_areas(mesh, scale):
    x, y, z = scale
    return [math.sqrt((a*y*z)**2 + (b*x*z)**2 + (c*x*y)**2) for a, b, c in mesh]


def prototype(meshes):
    # Cache the object-space conditional and the area-weighted second moments.
    tables = []
    for mesh in meshes:
        areas = [math.hypot(*normal) for normal in mesh]
        alias = Alias(areas)
        moments = [
            math.fsum(normal[k]**2 / area for normal, area in zip(mesh, areas) if area)
            for k in range(3)
        ]
        tables.append((alias, math.fsum(areas), moments))
    return tables


def instance_table(tables, scene):
    power = []
    for mesh, (x, y, z), radiance in scene:
        _, area, (mx, my, mz) = tables[mesh]
        # Area times the RMS area stretch; exact for uniform scale, not total world area otherwise.
        power.append(radiance * math.sqrt(area * ((y*z)**2*mx + (x*z)**2*my + (x*y)**2*mz)))
    return Alias(power)


def variance(q, integrand):
    return math.fsum(f*f/p for f, p in zip(integrand, q) if f) - math.fsum(integrand)**2


def compare(meshes, scene, draws):
    def flat():
        return Alias([radiance*a for mesh, scale, radiance in scene
                      for a in world_areas(meshes[mesh], scale)])

    t = perf_counter()
    baseline = flat()
    flat_ms = (perf_counter() - t) * 1000
    t = perf_counter()
    tables = prototype(meshes)
    instances = instance_table(tables, scene)
    setup_ms = (perf_counter() - t) * 1000
    t = perf_counter()
    for _ in range(10):
        instances = instance_table(tables, scene)
    rebuild_ms = (perf_counter() - t) * 100
    pdf = [pi*pt for pi, (m, _, _) in zip(instances.pdf, scene) for pt in tables[m][0].pdf]
    assert math.isclose(math.fsum(pdf), 1.0)
    if all(x == y == z for _, (x, y, z), _ in scene):
        assert all(math.isclose(a, b, rel_tol=1e-12) for a, b in zip(pdf, baseline.pdf))
    tv = math.fsum(abs(a-b) for a, b in zip(pdf, baseline.pdf)) / 2
    # Integral of emitted power alone (not a prediction of rendered image variance).
    penalty = max(0.0, variance(pdf, baseline.pdf))
    # Use instance marginal bins to check draws without sparse triangle histograms.
    offsets = [0]
    for mesh, _, _ in scene:
        offsets.append(offsets[-1] + len(meshes[mesh]))
    counts = [[0]*len(scene) for _ in range(2)]
    rng = random.Random(216251)
    for _ in range(draws):
        counts[0][bisect.bisect_right(offsets, baseline.sample(rng))-1] += 1
        i = instances.sample(rng)
        tables[scene[i][0]][0].sample(rng)
        counts[1][i] += 1
    from_marginals = [
        math.fsum(baseline.pdf[offsets[i]:offsets[i+1]]) for i in range(len(scene))
    ]
    def rmse(histogram, probabilities):
        return math.sqrt(math.fsum((n/draws-p)**2 for n, p in zip(histogram, probabilities))
                         / len(scene))
    flat_bytes = len(pdf) * 20
    hierarchical_bytes = sum(len(m)*12 for m in meshes) + 28*len(scene)
    return (f'packed bytes {flat_bytes} -> {hierarchical_bytes}; '
            f'flat build {flat_ms:.2f} ms, hierarchy cold {setup_ms:.2f} ms, '
            f'instance rebuild {rebuild_ms:.3f} ms; TV {tv:.6f}; '
            f'emission-only relative variance {penalty:.6f}; '
            f'empirical marginal RMSE {rmse(counts[0], from_marginals):.6f}/'
            f'{rmse(counts[1], instances.pdf):.6f}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--draws', type=int, default=200_000)
    args = parser.parse_args()
    if args.draws <= 0:
        parser.error('--draws must be positive')
    check_alias_residual()
    rng = random.Random(251)
    for label, mesh_count, triangles, count in [('small proxy', 2, 384, 4),
                                                ('repeated-mesh proxy', 20, 2000, 400)]:
        meshes = [[tuple(rng.uniform(-1, 1) for _ in range(3)) for _ in range(triangles)]
                  for _ in range(mesh_count)]
        for anisotropic in [False, True]:
            scene = [(i % mesh_count, (1.0, .5, 2.0) if anisotropic and i % 3 == 0 else (1.,)*3,
                      1.+(i % 5)) for i in range(count)]
            output = compare(meshes, scene, args.draws)
            print(f'{label}; anisotropic={anisotropic}: {output}')


if __name__ == '__main__':
    main()
