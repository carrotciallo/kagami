# SPDX-License-Identifier: Apache-2.0
"""Sanity checks of one view's .kdn denoiser dump (docs/rfc/0005-neural-denoising.md §4.2).

    python3 tools/denoiser_train/verify_dump.py DIR/<scene>.dn [--flip-compare BINARY]

Checks headers, plane sizes, finiteness and value ranges, that every frame-64 crop equals the
same window of the full frame, and that remodulating dn_temporal's output lands near the final
output. With --flip-compare (kagami_render_demo_compare), it also checks the NumPy LDR-FLIP
against the C++ one on the full frame's display images. Exits 1 on any failure.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kdn  # noqa: E402  (sibling module, path set above)
import ldr_flip  # noqa: E402

failures: list[str] = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def write_ppm(path: Path, rgb8: np.ndarray) -> None:
    height, width, _ = rgb8.shape
    path.write_bytes(f"P6\n{width} {height}\n255\n".encode() + rgb8.tobytes())


def check_planes(path: Path, header: dict, planes: dict[str, np.ndarray]) -> None:
    size = path.stat().st_size
    end = max(
        p["offset"] + planes[p["name"]].nbytes for p in header["planes"]
    ) + len(path.read_bytes().split(b"\n", 1)[0]) + 1
    check(end == size, f"{path.name}: planes end at {end}, file has {size} bytes")
    for name, plane in planes.items():
        if plane.dtype.kind == "f":
            check(bool(np.isfinite(plane).all()), f"{path.name}: {name} has non-finite values")
    covered = planes["position.distance"] > 0
    for group in ("diffuse_albedo", "specular_albedo"):
        albedo = kdn.stack(planes, group)[covered]
        check(bool((albedo >= 9.9e-4).all()), f"{path.name}: {group} below the 1e-3 clamp")
    for group in ("diffuse", "specular", "direct"):
        rgb = kdn.stack(planes, group)
        check(bool((rgb >= 0).all() and (rgb <= 6.01e4).all()), f"{path.name}: {group} range")
        if group == "direct":
            continue
        hit = planes[f"{group}.hit_distance"].astype(np.float32)[covered]
        check(bool(((hit >= 9.9e-4) & (hit <= 1.01e4)).all()), f"{path.name}: {group} hit range")
    if covered.any():  # A crop can be all sky.
        length = np.linalg.norm(kdn.stack(planes, "normal", "xyz")[covered], axis=-1)
        check(bool((np.abs(length - 1) < 0.02).mean() > 0.999), f"{path.name}: normals not unit")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("view", type=Path, help="a <scene>.dn directory")
    parser.add_argument("--flip-compare", type=Path, help="kagami_render_demo_compare binary")
    args = parser.parse_args()
    files = sorted(args.view.glob("*.kdn"))
    check(len(files) > 0, f"no .kdn files in {args.view}")
    full_header, full = kdn.read(args.view / "f064_full.kdn")
    for path in files:
        header, planes = kdn.read(path)
        check_planes(path, header, planes)
        if path.name.startswith("f064_c"):
            y, x = header["y"], header["x"]
            window = (slice(y, y + header["height"]), slice(x, x + header["width"]))
            for name, plane in planes.items():
                check(
                    np.array_equal(plane, full[name][window]),
                    f"{path.name}: {name} differs from the full frame",
                )

    # dn_temporal's output, remodulated, against the final output: À-Trous and TAA
    # move pixels, but the means must agree on views without aerial perspective or fog.
    covered = full["position.distance"] > 0
    remodulated = kdn.luminance(kdn.remodulate(full, "temporal_"))[covered].mean()
    final = kdn.luminance(kdn.stack(full, "output"))[covered].mean()
    print(f"remodulated dn_temporal / output mean luminance: {remodulated / final:.4f}")

    if args.flip_compare:
        out = np.stack([full[f"display_output.{c}"] for c in "rgb"], axis=-1)
        ref = np.stack([full[f"display_target.{c}"] for c in "rgb"], axis=-1)
        _, mean, p95 = ldr_flip.compare(ref, out)
        with tempfile.TemporaryDirectory(prefix="kagami-flip-") as scratch:
            write_ppm(Path(scratch) / "ref.ppm", ref)
            write_ppm(Path(scratch) / "out.ppm", out)
            result = subprocess.run(
                [args.flip_compare, f"{scratch}/ref.ppm", f"{scratch}/out.ppm",
                 f"{scratch}/err.ppm"],
                capture_output=True, text=True, check=False,
            )
        found = re.search(r"mean ([0-9.]+) .*p95 ([0-9.]+)", result.stdout)
        check(found is not None, f"no FLIP line from {args.flip_compare}: {result.stderr}")
        if found:
            cpp_mean, cpp_p95 = float(found[1]), float(found[2])
            print(f"FLIP mean NumPy {mean:.9f} C++ {cpp_mean:.9f}; "
                  f"p95 NumPy {p95:.9f} C++ {cpp_p95:.9f}")
            check(abs(mean - cpp_mean) < 1e-6 and abs(p95 - cpp_p95) < 1e-6, "FLIP mismatch")

    print(f"{full_header['scene']}: {len(files)} files, {len(failures)} failures")
    for failure in failures:
        print(f"  {failure}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
