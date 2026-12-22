# SPDX-License-Identifier: Apache-2.0
"""N1a training loop (docs/rfc/0005-neural-denoising.md §4.3): the model steers atrous.py, the loss
compares remodulated, tone-mapped radiance with the Converge target on covered pixels.

Usage: python3 train.py DATASET_DIR --checkpoint PATH [--steps N] [--batch B] [--device cuda]
    [--stop S] [--model mlp|constant] [--views a,b] [--held-out a,b]
DATASET_DIR holds `<view>.dn/` directories from capture_views.py. Training resumes from PATH when
it exists. PATH is rewritten atomically every `--checkpoint-every` seconds and at the end;
`PATH.best.pt` keeps the best held-out score and `PATH.jsonl` logs losses and validations.

Each step draws 256² windows from the dumped crops and from the full frame, each flipped and
transposed at random (dn_atrous and the network inputs are symmetric under both). Validation
scores the held-out crops against the hand-written filter: `ratio` < 1 is better.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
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

# §4.2: the opaque subset trains, except the held-out views. The post-effect views qualify since
# `target` precedes post effects; post_motion pans, so only its last frame would match.
OPAQUE = ("mirror0", "anisotropy", "clearcoat", "foliage", "iridescence", "metals", "night",
          "post_bloom", "post_dof", "post_tiltshift", "sheen", "spotlights", "sss_decals",
          "sunset")
HELD_OUT = ("iridescence", "spotlights", "clearcoat")
BORDER = 31  # 1 + 2 + 4 + 8 + 16: the reach of the iterations; crops lack those taps.
WINDOW = 256  # the dumped crop size
WARMUP = 200  # steps of linear learning-rate warmup before the cosine decay


@dataclass
class Batch:
    signals: atrous.Signals
    guides: atrous.Guides
    albedo_d: torch.Tensor
    albedo_s: torch.Tensor
    emission: torch.Tensor
    fast_lum_d: torch.Tensor
    fast_lum_s: torch.Tensor
    target: torch.Tensor


Image = tuple[dict, dict[str, np.ndarray]]


def _planes(planes: dict[str, np.ndarray], group: str, channels: tuple[str, ...]) -> np.ndarray:
    return np.stack([planes[f"{group}.{c}"] for c in channels])


def load_crop(path: Path) -> Image:
    """A dump's planes, channel first. fp16 planes stay fp16 (lossless, half the memory)."""
    header, planes = kdn.read(path)
    if "target_final.r" not in planes:
        raise SystemExit(f"{path}: dumped before `target` excluded aerial perspective; recapture")
    rgb, rgbs = ("r", "g", "b"), ("r", "g", "b", "sigma")
    arrays = {
        "diffuse": _planes(planes, "temporal_diffuse", rgbs),
        "specular": _planes(planes, "temporal_specular", rgbs),
        "direct": _planes(planes, "temporal_direct", rgbs),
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


def dumps(dataset: Path, views: tuple[str, ...], pattern: str) -> list[Path]:
    """The `pattern` dumps of `views` whose target matches their pose (§4.2), sorted."""
    paths = []
    for view in views:
        name = view if view == "mirror0" else f"gallery_{view}"
        for path in sorted((dataset / f"{name}.dn").glob(pattern)):
            if kdn.read_header(path)["target_matches"]:
                paths.append(path)
    return paths


def dataset_hash(paths: list[Path]) -> str:
    """Content hash: recaptures of the same views have the same file names and sizes."""
    h = hashlib.sha256()
    for path in paths:
        h.update(f"{path.parent.name}/{path.name}\n".encode())
        with path.open("rb") as f:
            h.update(hashlib.file_digest(f, "sha256").digest())
    return h.hexdigest()[:16]


def window(image: Image, rng: random.Random) -> Image:
    """A random WINDOW² window of `image`, randomly flipped and transposed."""
    header, a = image
    h, w = a["target"].shape[1:]
    y, x = rng.randrange(h - WINDOW + 1), rng.randrange(w - WINDOW + 1)
    flip_y, flip_x, transpose = rng.random() < 0.5, rng.random() < 0.5, rng.random() < 0.5
    out = {}
    for k, v in a.items():
        v = v[:, y : y + WINDOW, x : x + WINDOW]
        v = v[:, ::-1] if flip_y else v
        v = v[:, :, ::-1] if flip_x else v
        out[k] = v.transpose(0, 2, 1) if transpose else v
    return header, out


def batch(items: list[Image], device: str = "cpu") -> Batch:
    """Stacks images of one size; each keeps its own field of view."""
    t = {k: torch.from_numpy(np.stack([a[k] for _, a in items]).astype(np.float32)).to(device)
         for k in items[0][1]}
    ppu = [atrous.pixels_per_unit(h["vertical_fov"], h["image_height"]) for h, _ in items]
    guides = atrous.Guides(
        position=t["position"],
        normal=t["normal"],
        hit_diffuse=t["hit_d"],
        hit_specular=t["hit_s"],
        pixels_per_unit=torch.tensor(ppu, device=device).view(-1, 1, 1, 1),
    )
    return Batch((t["diffuse"], t["specular"], t["direct"]), guides, t["albedo_d"],
                 t["albedo_s"], t["emission"], t["fast_lum_d"], t["fast_lum_s"], t["target"])


def tone(x: torch.Tensor) -> torch.Tensor:
    x = torch.clamp(x, min=0.0)
    return x / (1.0 + x)


def _masked_mean(x: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    return (torch.abs(x) * mask).sum() / (mask.sum() * x.shape[1]).clamp(min=1.0)


def loss(net: torch.nn.Module | None, b: Batch) -> torch.Tensor:
    """L1 of tone-mapped radiance on covered pixels and 2×2 block means, plus an L1 gradient term
    on covered pairs, inside the crop border. Empty pixels pass through dn_atrous unchanged, so
    they carry no gradient. `net=None` scores the hand-written filter."""
    scales = None
    if net is not None:
        x = model.features(b.signals, b.guides, b.albedo_d, b.albedo_s, b.fast_lum_d,
                           b.fast_lum_s)
        scales = net(x)
    d, s, e = (x[:, :3] for x in atrous.filter_signals(b.signals, b.guides, scales))
    radiance = (d + e) * b.albedo_d + (s + e) * b.albedo_s + b.emission
    inner = (slice(None), slice(None), slice(BORDER, -BORDER), slice(BORDER, -BORDER))
    got, want = tone(radiance)[inner], tone(b.target)[inner]
    mask = (b.guides.position[:, 3:4] > 0.0).float()[inner]
    error = got - want
    pool = torch.nn.functional.avg_pool2d
    block = _masked_mean(pool(error * mask, 2), (pool(mask, 2) > 0.0).float())
    gx = _masked_mean(torch.diff(got, dim=3) - torch.diff(want, dim=3),
                      mask[..., 1:] * mask[..., :-1])
    gy = _masked_mean(torch.diff(got, dim=2) - torch.diff(want, dim=2),
                      mask[..., 1:, :] * mask[..., :-1, :])
    return _masked_mean(error, mask) + block + 0.5 * (gx + gy)


def save(path: Path, state: dict) -> None:
    """Atomic and durable: a reader never sees a partial checkpoint."""
    tmp = path.with_name(path.name + ".tmp")
    with tmp.open("wb") as f:
        torch.save(state, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def commit() -> str:
    result = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True,
                            text=True, cwd=Path(__file__).parent, check=False)
    return result.stdout.strip() or os.environ.get("KAGAMI_COMMIT", "unknown")


def make_model(kind: str) -> torch.nn.Module:
    return model.Constant() if kind == "constant" else model.Net()


def load_model(checkpoint: Path) -> torch.nn.Module:
    state = torch.load(checkpoint, weights_only=False, map_location="cpu")
    net = make_model(state["kind"])
    net.load_state_dict(state["model"])
    return net


def validate(net: torch.nn.Module | None, images: list[Image], device: str) -> float:
    """Mean held-out loss of `net` (None: the hand-written filter), in batches of 8."""
    with torch.no_grad():
        values = [loss(net, batch(images[i : i + 8], device)).item() * len(images[i : i + 8])
                  for i in range(0, len(images), 8)]
    return sum(values) / len(images)


def train(paths: list[Path], val_paths: list[Path], checkpoint: Path, steps: int,
          batch_size: int, lr: float, every: float, validate_every: int = 500,
          kind: str = "mlp", device: str = "cpu", seed: int = 1,
          stop: int | None = None) -> list[float]:
    """Runs a `steps`-step schedule up to step `stop` (default: the end), resuming from
    `checkpoint`; returns the per-step losses of this run. `paths` mixes 256² crops and full
    frames; full frames are drawn half the time."""
    checkpoint.parent.mkdir(parents=True, exist_ok=True)
    images = [load_crop(p) for p in paths]
    crops = [i for i in images if i[1]["target"].shape[1:] == (WINDOW, WINDOW)]
    fulls = [i for i in images if i[1]["target"].shape[1:] != (WINDOW, WINDOW)]
    held = [load_crop(p) for p in val_paths]
    net = make_model(kind).to(device)
    opt = torch.optim.AdamW(net.parameters(), lr=lr, weight_decay=1e-4)

    def schedule(i: int) -> float:
        if i < WARMUP:
            return (i + 1) / WARMUP
        return 0.05 + 0.95 * 0.5 * (1.0 + math.cos(math.pi * min(1.0, i / max(1, steps))))

    sched = torch.optim.lr_scheduler.LambdaLR(opt, schedule)
    step, best = 0, math.inf
    rng = random.Random(seed)
    torch.manual_seed(seed)
    digest = dataset_hash(paths + val_paths)
    cuda = device.startswith("cuda")
    if checkpoint.exists():
        state = torch.load(checkpoint, weights_only=False, map_location=device)
        for key, want in (("dataset", digest), ("kind", kind), ("steps", steps), ("lr", lr)):
            if state[key] != want:
                raise SystemExit(f"{checkpoint}: {key} {state[key]}, this run {want}")
        net.load_state_dict(state["model"])
        opt.load_state_dict(state["optimizer"])
        sched.load_state_dict(state["schedule"])
        step, best = state["step"], state["best"]
        rng.setstate(state["python_rng"])
        torch.set_rng_state(state["torch_rng"].cpu())
        if cuda and state["cuda_rng"] is not None:
            torch.cuda.set_rng_state(state["cuda_rng"].cpu())

    def snapshot() -> dict:
        return {"model": net.state_dict(), "optimizer": opt.state_dict(),
                "schedule": sched.state_dict(), "step": step, "steps": steps, "lr": lr,
                "best": best, "kind": kind, "python_rng": rng.getstate(),
                "torch_rng": torch.get_rng_state(),
                "cuda_rng": torch.cuda.get_rng_state() if cuda else None,
                "commit": commit(), "dataset": digest}

    def draw() -> Image:
        if fulls and (not crops or rng.random() < 0.5):
            return window(fulls[rng.randrange(len(fulls))], rng)
        return window(crops[rng.randrange(len(crops))], rng)

    hand = validate(None, held, device) if held else math.nan
    losses = []
    last = time.monotonic()
    with checkpoint.with_name(checkpoint.name + ".jsonl").open("a", encoding="utf-8") as log:
        while step < min(steps, stop or steps):
            value = loss(net, batch([draw() for _ in range(batch_size)], device))
            opt.zero_grad()
            value.backward()
            torch.nn.utils.clip_grad_norm_(net.parameters(), 1.0)
            opt.step()
            sched.step()
            step += 1
            losses.append(value.item())
            record = {"step": step, "loss": losses[-1], "lr": sched.get_last_lr()[0]}
            if held and (step % validate_every == 0 or step == steps):
                record["ratio"] = validate(net, held, device) / hand
                if record["ratio"] < best:
                    best = record["ratio"]
                    save(checkpoint.with_name(checkpoint.name + ".best.pt"), snapshot())
            if step % 50 == 0 or "ratio" in record:
                log.write(json.dumps(record) + "\n")
                log.flush()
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
    parser.add_argument("--validate-every", type=int, default=500, help="steps")
    parser.add_argument("--stop", type=int, help="end this session at that step (resumable)")
    parser.add_argument("--model", choices=("mlp", "constant"), default="mlp")
    parser.add_argument("--device", default="cuda" if torch.cuda.is_available() else "cpu")
    parser.add_argument("--views", default=",".join(v for v in OPAQUE if v not in HELD_OUT))
    parser.add_argument("--held-out", default=",".join(HELD_OUT))
    args = parser.parse_args()
    views = tuple(args.views.split(","))
    paths = dumps(args.dataset, views, "f*_c*.kdn") + dumps(args.dataset, views, "f*_full.kdn")
    held = dumps(args.dataset, tuple(args.held_out.split(",")), "f*_c*.kdn")
    if not paths:
        print("no dumps with a matching target", file=sys.stderr)
        return 1
    losses = train(paths, held, args.checkpoint, args.steps, args.batch, args.lr,
                   args.checkpoint_every, args.validate_every, args.model, args.device,
                   stop=args.stop)
    if losses:
        print(f"{len(paths)} dumps; steps done {len(losses)}; last loss {losses[-1]:.5f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
