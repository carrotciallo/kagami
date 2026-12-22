# SPDX-License-Identifier: Apache-2.0
"""Local N1a smoke test on CPU (docs/rfc/0005-neural-denoising.md §4.6, step 2):

1. gradcheck of atrous.py in float64, all four controls, on a 16² patch of a full frame that
   holds sky, a mirror-like surface and a depth edge; and a non-zero gradient on every control of
   the untrained network;
2. a 100-step overfit on two crops that starts exactly at the hand-written filter's loss and must
   end at least 3 % lower (RFC 0005 §4.3 records why not more);
3. the same 100 steps interrupted at 50 and resumed from the checkpoint must land within 1 % of
   the uninterrupted run (multi-threaded CPU reductions are not bit-reproducible).

Usage: python3 smoke.py FULL_FRAME.kdn CROP.kdn CROP.kdn
"""

from __future__ import annotations

import sys
import tempfile
from pathlib import Path

import torch

import atrous
import model
import train


def find_patch(position: torch.Tensor, normal: torch.Tensor, size: int = 16) -> tuple[int, int]:
    """The patch with the most of: empty pixels, mirror roughness, depth edges (each needed)."""
    empty = (position[0, 3] <= 0).float()
    mirror = (normal[0, 3] < atrous.MIRROR_ROUGHNESS).float()
    depth = position[0, 3]
    edge = (torch.abs(torch.diff(depth, dim=1, prepend=depth[:, :1])) > 0.1 * depth).float()
    best, where = -1.0, (0, 0)
    h, w = depth.shape
    for y in range(0, h - size, size // 2):
        for x in range(0, w - size, size // 2):
            counts = [m[y : y + size, x : x + size].sum().item() for m in (empty, mirror, edge)]
            score = min(counts)
            if score > best:
                best, where = score, (y, x)
    return where


def gradcheck(full: Path) -> bool:
    header, a = train.load_crop(full)
    b = train.batch([(header, a)])
    y, x = find_patch(b.guides.position, b.guides.normal)
    window = (slice(None), slice(None), slice(y, y + 16), slice(x, x + 16))

    def patch(t: torch.Tensor) -> torch.Tensor:
        return t[window].double().contiguous()

    g = atrous.Guides(patch(b.guides.position), patch(b.guides.normal), patch(b.guides.hit_diffuse),
                      patch(b.guides.hit_specular), b.guides.pixels_per_unit)
    signals = [patch(x).requires_grad_() for x in b.signals]
    # Interior values of every control, away from the hand-written ones.
    controls = [torch.full_like(signals[0][:, :1], v, requires_grad=True)
                for v in (1.2, 0.7, 1.5, 0.8)]

    def f(d, s, e, *c):
        return atrous.filter_signals((d, s, e), g, atrous.Scales(*c), rounding=False)

    empty = int((g.position[0, 3] <= 0).sum())
    mirror = int((g.normal[0, 3] < atrous.MIRROR_ROUGHNESS).sum())
    print(f"gradcheck patch at ({x}, {y}): {empty} empty, {mirror} mirror pixels")
    # Direct light's deviations are near 1e-4: a larger step crosses the min() between two of them.
    ok = torch.autograd.gradcheck(f, (*signals, *controls), eps=1e-8, atol=1e-5, rtol=1e-3,
                                  raise_exception=False)
    print(f"gradcheck: {'pass' if ok else 'FAIL'}")
    return ok


def live_controls(crops: list[Path]) -> bool:
    """The untrained network's last layer gets a gradient on every control (a control clamped at
    its hand-written value would never train)."""
    net = model.Net()
    train.loss(net, train.batch([train.load_crop(p) for p in crops])).backward()
    grads = net.out.bias.grad[: model.CONTROLS].abs()
    ok = bool((grads > 0).all())
    print(f"control gradients at init {grads.tolist()}: {'pass' if ok else 'FAIL'}")
    return ok


def overfit(crops: list[Path]) -> bool:
    data = [train.load_crop(p) for p in crops]
    every = train.batch(data)

    def evaluate(checkpoint: Path | None) -> float:
        with torch.no_grad():
            net = train.load_model(checkpoint) if checkpoint else model.Net()
            return train.loss(net, every).item()

    with torch.no_grad():
        hand = train.loss(None, every).item()
    untrained = evaluate(None)
    print(f"hand-written loss {hand:.6f}, untrained network {untrained:.6f}")
    ok = untrained == hand
    with tempfile.TemporaryDirectory(prefix="kagami-n1a-") as tmp:
        straight = Path(tmp) / "straight.pt"
        resumed = Path(tmp) / "resumed.pt"
        train.train(crops, [], straight, 100, 2, 1e-2, every=1e9)
        # A run of 100 steps, stopped after 50: the learning-rate schedule spans all 100.
        train.train(crops, [], resumed, 100, 2, 1e-2, every=1e9, stop=50)
        rest = train.train(crops, [], resumed, 100, 2, 1e-2, every=1e9)
        final = evaluate(straight)
        again = evaluate(resumed)
    drop = 1.0 - final / hand
    # Multi-threaded CPU reductions are not bit-reproducible, so two uninterrupted runs differ in
    # the fourth digit; the resumed run must land within 1 % of the straight one.
    gap = abs(again - final) / final
    print(f"after 100 steps: loss {final:.6f} ({drop:.1%} below hand-written); resumed after 50: "
          f"{again:.6f} ({gap:.2%} apart, {len(rest)} steps after the resume)")
    ok &= drop >= 0.03 and gap <= 0.01 and len(rest) == 50
    print(f"overfit and resume: {'pass' if ok else 'FAIL'}")
    return ok


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    torch.use_deterministic_algorithms(True)
    torch.set_num_threads(8)
    ok = gradcheck(Path(sys.argv[1]))
    ok &= live_controls([Path(sys.argv[2]), Path(sys.argv[3])])
    ok &= overfit([Path(sys.argv[2]), Path(sys.argv[3])])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
