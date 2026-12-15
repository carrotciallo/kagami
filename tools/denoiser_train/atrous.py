# SPDX-License-Identifier: Apache-2.0
"""Differentiable PyTorch port of the engine's dn_atrous (shaders/denoise_filter.slang).

`filter_signals` runs the three iterations (steps 1, 2, 4) on dn_temporal's output, as the
engine does, and matches the dumped `filtered_*` planes (`parity.py`). Tensors are float32,
channel first, batched (B, C, H, W). Every iteration rounds its output to fp16 toward zero, as
RADV stores to the engine's Rgba16F ping-pong targets (round-to-nearest leaves a 0.1 % bias after
three iterations); the rounding is straight-through, so gradients pass.
docs/rfc/0005-neural-denoising.md §4.3.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import torch

LUMA_2020 = (0.2627002120, 0.6779980715, 0.0593017165)
STEPS = (1, 2, 4)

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
    pixels_per_unit: float  # projectedPixels scale: 0.5 · height / tan(vertical_fov / 2)


@dataclass
class Scales:
    """Per-pixel controls of the edge-stopping terms, (B, 1, H, W) or scalars, shared by the
    three iterations. The hand-written filter is all ones; N1a's network predicts them."""

    luminance: torch.Tensor | float = 1.0  # multiplies the luminance sigma (wider when > 1)
    normal: torch.Tensor | float = 1.0  # multiplies the normal power / divides its variance
    plane: torch.Tensor | float = 1.0  # multiplies the plane-distance limit
    strength: torch.Tensor | float = 1.0  # output = centre + strength · (filtered − centre)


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


def iteration(
    diffuse: torch.Tensor,
    specular: torch.Tensor,
    g: Guides,
    step: int,
    s: Scales,
    rounding: bool = True,
) -> tuple[torch.Tensor, torch.Tensor]:
    """One dn_atrous iteration on (B, 4, H, W) signals (rgb, standard deviation)."""
    position = g.position[:, :3]
    valid = g.position[:, 3:4] > 0.0
    n = g.normal[:, :3]
    roughness = g.normal[:, 3:4]
    depth = torch.linalg.vector_norm(position, dim=1, keepdim=True)
    alpha = roughness * roughness

    radius_d = torch.clamp(projected_pixels(g, g.hit_diffuse, depth), min=1.0)
    radius_s = projected_pixels(g, g.hit_specular * alpha, depth + g.hit_specular)
    radius_s = torch.clamp(radius_s, min=1.0)
    support_s = torch.clamp(2.0 * radius_s / step - 1.0, 0.0, 1.0)
    active_d = step <= radius_d
    active_s = (roughness >= MIRROR_ROUGHNESS) & (support_s > 0.0)

    lum_d = luminance(diffuse[:, :3])
    lum_s = luminance(specular[:, :3])
    floor_d = LUMINANCE_SIGMA * diffuse[:, 3:4] + 1e-4
    floor_s = LUMINANCE_SIGMA * specular[:, 3:4] + 1e-4
    # Empty centres keep their input; the clamp only keeps their gradients finite.
    inv_plane = 1.0 / (PLANE_THRESHOLD * torch.clamp(depth, min=1e-4) * s.plane)
    spec_variance = torch.clamp(2.0 * alpha * alpha, 0.00065, 0.03125) / s.normal

    acc = {
        "d": [diffuse[:, :3] * CENTER_WEIGHT, (diffuse[:, 3:4] * CENTER_WEIGHT) ** 2,
              torch.full_like(lum_d, CENTER_WEIGHT)],
        "s": [specular[:, :3] * CENTER_WEIGHT, (specular[:, 3:4] * CENTER_WEIGHT) ** 2,
              torch.full_like(lum_s, CENTER_WEIGHT)],
    }
    for (ox, oy), base in TAPS_CROSS if step >= 2 else TAPS_3X3:
        dx, dy = ox * step, oy * step
        tp, inside = shift(g.position, dx, dy)
        tn, _ = shift(g.normal, dx, dy)
        td, _ = shift(diffuse, dx, dy)
        ts, _ = shift(specular, dx, dy)
        plane = torch.abs((n * (tp[:, :3] - position)).sum(1, keepdim=True))
        w = torch.where(inside & (tp[:, 3:4] > 0.0), base * torch.exp(-plane * inv_plane), 0.0)
        cos = (n * tn[:, :3]).sum(1, keepdim=True)
        normal_d = torch.clamp(cos, 0.0, 1.0) ** (DIFFUSE_NORMAL_POWER * s.normal)
        chord = ((n - tn[:, :3]) ** 2).sum(1, keepdim=True)
        normal_s = torch.exp(-chord / spec_variance)
        for key, tap, lc, floor, normal, support in (
            ("d", td, lum_d, floor_d, normal_d, 1.0),
            ("s", ts, lum_s, floor_s, normal_s, support_s),
        ):
            tap_scale = LUMINANCE_SIGMA * tap[:, 3:4]
            if key == "d":
                tap_scale = torch.minimum(tap_scale, 0.25 * lc)
            scale = torch.maximum(floor, tap_scale) * s.luminance
            wl = w * normal * support * torch.exp(-torch.abs(luminance(tap[:, :3]) - lc) / scale)
            acc[key][0] = acc[key][0] + tap[:, :3] * wl
            acc[key][1] = acc[key][1] + (tap[:, 3:4] * wl) ** 2
            acc[key][2] = acc[key][2] + wl

    out = []
    for key, center, active in (("d", diffuse, active_d), ("s", specular, active_s)):
        rgb, variance, weights = acc[key]
        # The clamp keeps sqrt differentiable at 0; it rounds to 0 in fp16.
        sigma = torch.sqrt(torch.clamp(variance, min=1e-20))
        filtered = torch.cat((rgb / weights, sigma / weights), dim=1)
        filtered = center + s.strength * (filtered - center)
        result = torch.where(active & valid, filtered, center)
        out.append(round_half(result) if rounding else result)
    return out[0], out[1]


def filter_signals(
    diffuse: torch.Tensor,
    specular: torch.Tensor,
    g: Guides,
    scales: Scales | None = None,
    rounding: bool = True,
) -> tuple[torch.Tensor, torch.Tensor]:
    """dn_atrous steps 1, 2 and 4 (hand-written when `scales` is omitted). `rounding=False` keeps
    float32 between iterations, for gradcheck."""
    s = scales or Scales()
    for step in STEPS:
        diffuse, specular = iteration(diffuse, specular, g, step, s, rounding)
    return diffuse, specular
