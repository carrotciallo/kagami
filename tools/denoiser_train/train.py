# SPDX-License-Identifier: Apache-2.0
"""N1a training loop (docs/rfc/0005-neural-denoising.md §4.3): the model steers atrous.py, the loss
compares remodulated, tone-mapped radiance with the Converge target.

Usage: python3 train.py DATASET_DIR --checkpoint PATH [--steps N] [--views a,b] [--batch B]
DATASET_DIR holds `<view>.dn/` directories from capture_views.py. Training resumes from PATH when
it exists; checkpoints are written atomically every `--checkpoint-every` seconds and at the end.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import random
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

import numpy as np
import torch

import atrous
import kdn
import model

# §4.2: the opaque subset trains, except the held-out views.
OPAQUE = ("mirror0", "anisotropy", "clearcoat", "foliage", "iridescence", "metals", "night",
          "sheen", "spotlights", "sss_decals", "sunset")
HELD_OUT = ("iridescence", "spotlights", "clearcoat")
BORDER = 7  # 1 + 2 + 4: the reach of the three iterations; crops lack those taps.


@dataclass
class Batch:
    diffuse: torch.Tensor
    specular: torch.Tensor
    guides: atrous.Guides
    albedo_d: torch.Tensor
    albedo_s: torch.Tensor
    emission: torch.Tensor
    fast_lum_d: torch.Tensor
    fast_lum_s: torch.Tensor
    target: torch.Tensor


def _planes(planes: dict[str, np.ndarray], group: str, channels: tuple[str, ...]) -> np.ndarray:
    return np.stack([planes[f"{group}.{c}"].astype(np.float32) for c in channels])


def load_crop(path: Path) -> tuple[dict, dict[str, np.ndarray]]:
    header, planes = kdn.read(path)
    rgb, rgbs = ("r", "g", "b"), ("r", "g", "b", "sigma")
    arrays = {
        "diffuse": _planes(planes, "temporal_diffuse", rgbs),
        "specular": _planes(planes, "temporal_specular", rgbs),
        "position": _planes(planes, "position", ("x", "y", "z", "distance")),
        "normal": _planes(planes, "normal", ("x", "y", "z", "roughness")),
        "hit_d": _planes(planes, "fast", ("diffuse_hit_distance",)),
        "hit_s": _planes(planes, "fast", ("specular_hit_distance",)),
        "fast_lum_d": _planes(planes, "fast", ("diffuse_luminance",)),
        "fast_lum_s": _planes(planes, "fast", ("specular_luminance",)),
        "albedo_d": _planes(planes, "diffuse_albedo", rgb),
        "albedo_s": _planes(planes, "specular_albedo", rgb),
        "emission": _planes(planes, "emission", rgb),
        "target": _planes(planes, "target", rgb),
    }
    return header, arrays


def crops(dataset: Path, views: tuple[str, ...]) -> list[Path]:
    """Every crop of `views` whose target matches its pose (§4.2), sorted."""
    paths = []
    for view in views:
        name = view if view == "mirror0" else f"gallery_{view}"
        for path in sorted((dataset / f"{name}.dn").glob("f*_c*.kdn")):
            if kdn.read(path)[0]["target_matches"]:
                paths.append(path)
    return paths


def dataset_hash(paths: list[Path]) -> str:
    h = hashlib.sha256()
    for path in paths:
        h.update(f"{path.parent.name}/{path.name}:{path.stat().st_size}\n".encode())
    return h.hexdigest()[:16]


def batch(items: list[tuple[dict, dict[str, np.ndarray]]]) -> Batch:
    """Stacks crops of one image size (their pixels_per_unit must agree)."""
    header = items[0][0]
    t = {k: torch.from_numpy(np.stack([a[k] for _, a in items])) for k in items[0][1]}
    guides = atrous.Guides(
        position=t["position"],
        normal=t["normal"],
        hit_diffuse=t["hit_d"],
        hit_specular=t["hit_s"],
        pixels_per_unit=atrous.pixels_per_unit(header["vertical_fov"], header["image_height"]),
    )
    return Batch(t["diffuse"], t["specular"], guides, t["albedo_d"], t["albedo_s"], t["emission"],
                 t["fast_lum_d"], t["fast_lum_s"], t["target"])


def tone(x: torch.Tensor) -> torch.Tensor:
    x = torch.clamp(x, min=0.0)
    return x / (1.0 + x)


def loss(net: model.Net | None, b: Batch) -> torch.Tensor:
    """L1 of tone-mapped radiance on pixels and 2×2 block means, plus an L1 gradient term,
    inside the crop border. `net=None` scores the hand-written filter."""
    scales = None
    if net is not None:
        x = model.features(b.diffuse, b.specular, b.guides, b.albedo_d, b.albedo_s,
                           b.fast_lum_d, b.fast_lum_s)
        scales = net(x)
    d, s = atrous.filter_signals(b.diffuse, b.specular, b.guides, scales)
    radiance = d[:, :3] * b.albedo_d + s[:, :3] * b.albedo_s + b.emission
    got = tone(radiance)[:, :, BORDER:-BORDER, BORDER:-BORDER]
    want = tone(b.target)[:, :, BORDER:-BORDER, BORDER:-BORDER]
    pixel = torch.mean(torch.abs(got - want))
    block = torch.mean(torch.abs(torch.nn.functional.avg_pool2d(got - want, 2)))
    gx = torch.mean(torch.abs(torch.diff(got, dim=3) - torch.diff(want, dim=3)))
    gy = torch.mean(torch.abs(torch.diff(got, dim=2) - torch.diff(want, dim=2)))
    return pixel + block + 0.5 * (gx + gy)


def save(path: Path, state: dict) -> None:
    """Atomic: a reader never sees a partial checkpoint."""
    tmp = path.with_name(path.name + ".tmp")
    torch.save(state, tmp)
    os.replace(tmp, path)


def commit() -> str:
    result = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True,
                            text=True, cwd=Path(__file__).parent, check=False)
    return result.stdout.strip() or "unknown"


def load_model(checkpoint: Path) -> model.Net:
    net = model.Net()
    net.load_state_dict(torch.load(checkpoint, weights_only=False)["model"])
    return net


def train(paths: list[Path], checkpoint: Path, steps: int, batch_size: int, lr: float,
          every: float, seed: int = 1) -> list[float]:
    """Runs until `steps`, resuming from `checkpoint`; returns the per-step losses of this run."""
    data = [load_crop(p) for p in paths]
    net = model.Net()
    opt = torch.optim.Adam(net.parameters(), lr=lr)
    step = 0
    rng = random.Random(seed)
    torch.manual_seed(seed)
    digest = dataset_hash(paths)
    if checkpoint.exists():
        state = torch.load(checkpoint, weights_only=False)
        if state["dataset"] != digest:
            raise SystemExit(f"{checkpoint}: trained on dataset {state['dataset']}, not {digest}")
        net.load_state_dict(state["model"])
        opt.load_state_dict(state["optimizer"])
        step = state["step"]
        rng.setstate(state["python_rng"])
        torch.set_rng_state(state["torch_rng"])

    def snapshot() -> dict:
        return {"model": net.state_dict(), "optimizer": opt.state_dict(), "step": step,
                "python_rng": rng.getstate(), "torch_rng": torch.get_rng_state(),
                "commit": commit(), "dataset": digest}

    losses = []
    last = time.monotonic()
    while step < steps:
        picks = [data[rng.randrange(len(data))] for _ in range(batch_size)]
        value = loss(net, batch(picks))
        opt.zero_grad()
        value.backward()
        opt.step()
        step += 1
        losses.append(value.item())
        if time.monotonic() - last >= every:
            save(checkpoint, snapshot())
            last = time.monotonic()
    save(checkpoint, snapshot())
    return losses


def main() -> int:
    parser = argparse.ArgumentParser(description="N1a training (RFC 0005 §4.3)")
    parser.add_argument("dataset", type=Path)
    parser.add_argument("--checkpoint", type=Path, required=True)
    parser.add_argument("--steps", type=int, default=10_000)
    parser.add_argument("--batch", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1e-3)
    parser.add_argument("--checkpoint-every", type=float, default=900.0, help="seconds")
    parser.add_argument("--views", default=",".join(v for v in OPAQUE if v not in HELD_OUT))
    args = parser.parse_args()
    paths = crops(args.dataset, tuple(args.views.split(",")))
    if not paths:
        print("no crops with a matching target", file=sys.stderr)
        return 1
    losses = train(paths, args.checkpoint, args.steps, args.batch, args.lr, args.checkpoint_every)
    if losses:
        print(f"{len(paths)} crops; steps done {len(losses)}; last loss {losses[-1]:.5f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
