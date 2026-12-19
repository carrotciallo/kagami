# SPDX-License-Identifier: Apache-2.0
"""Measure the full Stress-7b lamp distribution from a cooked schema-6 asset."""
import argparse
import math
from pathlib import Path
import struct
from time import perf_counter

from compare import Alias, instance_table, prototype, variance, world_areas


def read_triangles(path):
    data = path.read_bytes()
    if data[:8] != b'KMSH\x06\0\0\0':
        raise ValueError('expected a schema-6 .kmesh')
    vertices, coarse, indices = struct.unpack_from('<III', data, 8 + 24)
    mv, cmv, mt, cmt = struct.unpack_from('<IIII', data, 8 + 140)
    page0, page1 = struct.unpack_from('<QQ', data, 8 + 168)
    points = [struct.unpack_from('<fff', data, offset + i * 48)
              for offset, count in [(page0, coarse), (page1, vertices - coarse)]
              for i in range(count)]
    offset = page1 + (vertices - coarse)*48 + (mv-cmv)*4 + 4*(mt-cmt)
    normals = []
    for a, b, c in struct.iter_unpack('<III', memoryview(data)[offset:offset+indices*4]):
        v = [points[b][k]-points[a][k] for k in range(3)]
        w = [points[c][k]-points[a][k] for k in range(3)]
        normals.append(tuple((v[(k+1)%3]*w[(k+2)%3] - v[(k+2)%3]*w[(k+1)%3])*.5
                             for k in range(3)))
    return normals


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mesh', type=Path, help='manifest entry stress7b/mesh/10')
    parser.add_argument('--dump-normals', type=Path, help='optional packed area vectors for flat_build.cpp')
    args = parser.parse_args()
    mesh = read_triangles(args.mesh)
    if args.dump_normals:
        with args.dump_normals.open('wb') as output:
            for normal in mesh:
                output.write(struct.pack('<fff', *normal))
    count = 400
    # Cooker stress7b.cpp: all 400 lamps share a model, scale, and emission.
    # Their yaw does not affect area. Therefore the flat instance marginal is
    # uniform and its conditional is exactly the same for every instance.
    stretch = (.25, .34, .25)
    radiance = math.pi * (1200*.2126 + 560*.7152 + 170*.0722)
    scene = [(0, stretch, radiance)] * count
    start = perf_counter()
    flat = Alias(world_areas(mesh, stretch))
    one_flat_ms = (perf_counter() - start)*1000
    start = perf_counter()
    nested = prototype([mesh])
    outer = instance_table(nested, scene)
    nested_ms = (perf_counter() - start)*1000
    start = perf_counter()
    for _ in range(20):
        outer = instance_table(nested, scene)
    warm_ms = (perf_counter() - start)*50
    conditional = nested[0][0].pdf
    assert all(math.isclose(p, 1/count) for p in outer.pdf)
    print(f'{len(mesh):,} triangles/lamp × {count} = {len(mesh)*count:,} entries')
    print(f'packed bytes flat {len(mesh)*count*20:,}, nested {len(mesh)*12+count*28:,}')
    print(f'flat one lamp {one_flat_ms:.2f} ms (not full build); nested cold {nested_ms:.2f} ms; '
          f'nested warm {warm_ms:.3f} ms')
    print(f'exact joint TV {math.fsum(abs(a-b) for a,b in zip(flat.pdf, conditional))/2:.8f}; '
          f'emission-only relative variance {variance(conditional, flat.pdf):.8f}')


if __name__ == '__main__':
    main()
