# SPDX-License-Identifier: Apache-2.0
"""Differentiable PyTorch port of the engine's dn_atrous (shaders/denoise_filter.slang).

`filter_signals` runs the five iterations (steps 1 to 16) on dn_temporal's output, as the engine
does, and matches the dumped `filtered_*` planes (`parity.py`). Tensors are float32,
channel first, batched (B, C, H, W). Every iteration rounds its output to fp16 toward zero, as
RADV stores to the engine's Rgba16F ping-pong targets (round-to-nearest leaves a 0.1 % bias);
the rounding is straight-through, so gradients pass.
docs/rfc/0005-neural-denoising.md §4.3.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import torch

LUMA_2020 = (0.2627002120, 0.6779980715, 0.0593017165)
STEPS = (1, 2, 4, 8, 16)
NARROW_MAX_STEP = 4  # wider steps filter diffuse only, with the 3×3 kernel

LUMINANCE_SIGMA = 4.0
DIFFUSE_NORMAL_POWER = 64.0
CENTER_WEIGHT = 0.25
PLANE_THRESHOLD = 0.01
MIRROR_ROUGHNESS = 0.035

TAPS_3X3 = (
    ((-1, -1), 0.0625), ((0, -1), 0.125), ((1, -1), 0.0625), ((-1, 0), 0.125),
    ((1, 0), 0.125), ((-1, 1), 0.0625), ((0, 1), 0.125), ((1, 1), 0.0625),
)
TAPS_CROSS = (((0, -1), 0.1875), ((-1, 0), 0.1875), ((1, 0), 0.1875), ((0, 1), 0.1875))


@dataclass
class Guides:
    """The G-buffer and fast-history guides of one frame, batched (B, C, H, W)."""

    position: torch.Tensor  # xyz camera-relative, w distance (0 = empty); float32
    normal: torch.Tensor  # xyz shading normal, w roughness
    hit_diffuse: torch.Tensor  # (B, 1, H, W) fast-history diffuse hit distance
    hit_specular: torch.Tensor
    # projectedPixels scale, 0.5 · height / tan(vertical_fov / 2): a float, or (B, 1, 1, 1) when
    # the batch mixes fields of view.
    pixels_per_unit: torch.Tensor | float


@dataclass
class Scales:
    """Per-pixel controls of the edge-stopping terms, (B, 1, H, W) or scalars, shared by all
    iterations. The hand-written filter is all ones; N1a's network predicts them."""

    luminance: torch.Tensor | float = 1.0  # multiplies the luminance sigma (wider when > 1)
    normal: torch.Tensor | float = 1.0  # multiplies the normal power / divides its variance
    plane: torch.Tensor | float = 1.0  # multiplies the plane-distance limit
    center: torch.Tensor | float = 1.0  # multiplies the centre tap's weight (sharper when > 1)


def pixels_per_unit(vertical_fov: float, image_height: int) -> float:
    """frame.viewProjection[1].xyz length · 0.5 · extent.y; the jitter term is below 1e-6."""
    return 0.5 * image_height / math.tan(0.5 * vertical_fov)


def luminance(rgb: torch.Tensor) -> torch.Tensor:
    r, g, b = rgb.unbind(1)
    return (LUMA_2020[0] * r + LUMA_2020[1] * g + LUMA_2020[2] * b).unsqueeze(1)


def round_half(x: torch.Tensor) -> torch.Tensor:
    """fp16 storage of an Rgba16F target, rounded toward zero, with a straight-through gradient."""
    h = x.detach().to(torch.float16)
    over = h.to(torch.float32).abs() > x.detach().abs()
    bits = h.view(torch.int16)
    h = torch.where(over, bits - 1, bits).view(torch.float16).to(torch.float32)
    return x + (h - x).detach()


def shift(x: torch.Tensor, dx: int, dy: int) -> tuple[torch.Tensor, torch.Tensor]:
    """x at (px + dx, py + dy) for every pixel p, and the mask of taps inside the image."""
    _, _, h, w = x.shape
    pad = max(abs(dx), abs(dy))
    padded = torch.nn.functional.pad(x, (pad, pad, pad, pad))
    shifted = padded[:, :, pad + dy : pad + dy + h, pad + dx : pad + dx + w]
    inside = torch.zeros((1, 1, h, w), dtype=torch.bool, device=x.device)
    inside[:, :, max(0, -dy) : h - max(0, dy), max(0, -dx) : w - max(0, dx)] = True
    return shifted, inside


def projected_pixels(g: Guides, size: torch.Tensor, depth: torch.Tensor) -> torch.Tensor:
    return size * g.pixels_per_unit / torch.clamp(depth, min=1e-4)


Signals = tuple[torch.Tensor, torch.Tensor, torch.Tensor]  # diffuse, specular, direct


def iteration(signals: Signals, g: Guides, step: int, s: Scales, rounding: bool = True) -> Signals:
    """One dn_atrous iteration on (B, 4, H, W) signals (rgb, standard deviation). The wide steps
    filter diffuse only."""
    diffuse, specular, direct = signals
    position = g.position[:, :3]
    valid = g.position[:, 3:4] > 0.0
    n = g.normal[:, :3]
    roughness = g.normal[:, 3:4]
    depth = torch.linalg.vector_norm(position, dim=1, keepdim=True)
    alpha = roughness * roughness
    # Empty centres keep their input; the clamp only keeps their gradients finite.
    inv_plane = 1.0 / (PLANE_THRESHOLD * torch.clamp(depth, min=1e-4) * s.plane)

    radius_d = torch.clamp(projected_pixels(g, g.hit_diffuse, depth), min=1.0)
    radius_s = projected_pixels(g, g.hit_specular * alpha, depth + g.hit_specular)
    radius_s = torch.clamp(radius_s, min=1.0)
    support_s = torch.clamp(2.0 * radius_s / step - 1.0, 0.0, 1.0)
    spec_variance = torch.clamp(2.0 * alpha * alpha, 0.00065, 0.03125) / s.normal
    active = {
        "d": step <= radius_d,
        "s": (roughness >= MIRROR_ROUGHNESS) & (support_s > 0.0),
        "e": torch.ones_like(valid),
    }
    centers = {"d": diffuse}
    if step <= NARROW_MAX_STEP:
        centers |= {"s": specular, "e": direct}

    cw = CENTER_WEIGHT * s.center * torch.ones_like(depth)
    # rgb, variance, geometric weight, and the range-rejected weight returned to the centre.
    zero = torch.zeros_like(cw)
    acc = {k: [torch.zeros_like(c[:, :3]), zero, cw, cw] for k, c in centers.items()}
    for (ox, oy), base in TAPS_CROSS if 2 <= step <= NARROW_MAX_STEP else TAPS_3X3:
        dx, dy = ox * step, oy * step
        tp, inside = shift(g.position, dx, dy)
        tn, _ = shift(g.normal, dx, dy)
        plane = torch.abs((n * (tp[:, :3] - position)).sum(1, keepdim=True))
        w = torch.where(inside & (tp[:, 3:4] > 0.0), base * torch.exp(-plane * inv_plane), 0.0)
        cos = (n * tn[:, :3]).sum(1, keepdim=True)
        normal_d = torch.clamp(cos, 0.0, 1.0) ** (DIFFUSE_NORMAL_POWER * s.normal)
        chord = ((n - tn[:, :3]) ** 2).sum(1, keepdim=True)
        normal_s = torch.exp(-chord / spec_variance) * support_s
        for key, center in centers.items():
            tap, _ = shift(center, dx, dy)
            # Direct light takes the smaller deviation, so a penumbra stays out of the umbra.
            pick = torch.minimum if key == "e" else torch.maximum
            scale = (LUMINANCE_SIGMA * pick(center[:, 3:4], tap[:, 3:4]) + 1e-4) * s.luminance
            difference = torch.abs(luminance(tap[:, :3]) - luminance(center[:, :3]))
            wg = w * (normal_s if key == "s" else normal_d)
            wl = wg * torch.exp(-difference / scale)
            rgb, variance, weights, kept = acc[key]
            acc[key] = [rgb + tap[:, :3] * wl, variance + (tap[:, 3:4] * wl) ** 2, weights + wg,
                        kept + wg - wl]

    out = {"s": specular, "e": direct}
    for key, center in centers.items():
        rgb, variance, weights, kept = acc[key]
        # The clamp keeps sqrt differentiable at 0; it rounds to 0 in fp16.
        sigma = torch.sqrt(torch.clamp(variance + (kept * center[:, 3:4]) ** 2, min=1e-20))
        filtered = torch.cat((rgb + kept * center[:, :3], sigma), dim=1) / weights
        result = torch.where(active[key] & valid, filtered, center)
        out[key] = round_half(result) if rounding else result
    return out["d"], out["s"], out["e"]


def filter_signals(
    signals: Signals, g: Guides, scales: Scales | None = None, rounding: bool = True
) -> Signals:
    """All dn_atrous steps (hand-written when `scales` is omitted). `rounding=False` keeps float32
    between iterations, for gradcheck."""
    s = scales or Scales()
    for step in STEPS:
        signals = iteration(signals, g, step, s, rounding)
    return signals
