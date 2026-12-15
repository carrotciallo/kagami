# SPDX-License-Identifier: Apache-2.0
"""Checks atrous.py against the engine: runs the three iterations on a dump's dn_temporal output
and compares them with the dumped `filtered_*` planes (docs/rfc/0005-neural-denoising.md §4.3).

Usage: python3 parity.py FULL_FRAME.kdn [...]; needs full frames (crops lack the image border).
Exits 1 when a plane's 99.9th-percentile error exceeds `--ulps` fp16 ulps of the engine value.
"""

from __future__ import annotations

import argparse
import sys

import numpy as np
import torch

import atrous
import kdn


def tensor(planes: dict[str, np.ndarray], group: str, channels: tuple[str, ...]) -> torch.Tensor:
    data = np.stack([planes[f"{group}.{c}"].astype(np.float32) for c in channels])
    return torch.from_numpy(data).unsqueeze(0)


def load(path: str) -> tuple[torch.Tensor, torch.Tensor, atrous.Guides, torch.Tensor, torch.Tensor]:
    header, planes = kdn.read(path)
    rgbs = ("r", "g", "b", "sigma")
    guides = atrous.Guides(
        position=tensor(planes, "position", ("x", "y", "z", "distance")),
        normal=tensor(planes, "normal", ("x", "y", "z", "roughness")),
        hit_diffuse=tensor(planes, "fast", ("diffuse_hit_distance",)),
        hit_specular=tensor(planes, "fast", ("specular_hit_distance",)),
        pixels_per_unit=atrous.pixels_per_unit(header["vertical_fov"], header["image_height"]),
    )
    return (
        tensor(planes, "temporal_diffuse", rgbs),
        tensor(planes, "temporal_specular", rgbs),
        guides,
        tensor(planes, "filtered_diffuse", rgbs),
        tensor(planes, "filtered_specular", rgbs),
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="atrous.py against the dumped filtered_* planes")
    parser.add_argument("dumps", nargs="+")
    parser.add_argument("--ulps", type=float, default=2.0, help="p99.9 limit in fp16 ulps")
    args = parser.parse_args()
    failed = False
    for path in args.dumps:
        diffuse, specular, guides, want_d, want_s = load(path)
        image = (guides.position.shape[2], guides.position.shape[3])
        if kdn.read(path)[0]["image_height"] != image[0]:
            print(f"{path}: crops lack the image border; use full frames")
            failed = True
            continue
        with torch.no_grad():
            got_d, got_s = atrous.filter_signals(diffuse, specular, guides)
        for name, got, want in (("diffuse", got_d, want_d), ("specular", got_s, want_s)):
            # One fp16 ulp at the engine value (subnormal floor 2^-24).
            ulp = torch.clamp(torch.abs(want), min=2.0**-14) * 2.0**-10
            error = (torch.abs(got - want) / ulp).flatten()
            p999 = torch.quantile(error[:: max(1, error.numel() // 1_000_000)], 0.999).item()
            exact = (error == 0).float().mean().item()
            print(f"{path} {name}: exact {exact:.4f}, p99.9 {p999:.2f} ulp, "
                  f"max {error.max():.1f} ulp")
            failed |= p999 > args.ulps
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
