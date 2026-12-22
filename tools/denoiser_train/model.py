# SPDX-License-Identifier: Apache-2.0
"""N1a: a per-pixel 32 → 16 → 16 MLP that steers the hand-written À-Trous filter
(docs/rfc/0005-neural-denoising.md §4.3, the shape the N2 probe measured).

The network sees only what dn_temporal has at its end, per pixel, and writes the four controls
of one Rgba8Snorm parameter plane, shared by the À-Trous iterations: luminance, normal,
plane and centre-weight scales, each 16^t for t = tanh(o) stored as snorm8. Training rounds t to
the snorm8 grid with a straight-through gradient, as the engine will store it. The last layer
starts at zero, so an untrained network reproduces the hand-written filter exactly, and every
control has a non-zero gradient there.

`Constant` learns four global scales instead: the ablation that shows how much of the gain needs
per-pixel inputs at all.
"""

from __future__ import annotations

import torch

import atrous

FEATURES = 32
HIDDEN = 16
OUTPUTS = 16
CONTROLS = 4  # luminance, normal, plane, centre; outputs 4..15 are unused padding.
# Scales span 1/16..16. The hand-written filter is too narrow on most pixels; with 1/4..4 the
# luminance and normal scales sat at their bounds after 100 overfit steps.
SCALE_RANGE = 16.0


def features(
    signals: atrous.Signals,
    g: atrous.Guides,
    albedo_d: torch.Tensor,
    albedo_s: torch.Tensor,
    fast_lum_d: torch.Tensor,
    fast_lum_s: torch.Tensor,
) -> torch.Tensor:
    """(B, 32, H, W) inputs: log-compressed signal statistics and geometry, zero-padded."""
    diffuse, specular, direct = signals
    lum_d = atrous.luminance(diffuse[:, :3]).clamp(min=0.0)
    lum_s = atrous.luminance(specular[:, :3]).clamp(min=0.0)
    lum_e = atrous.luminance(direct[:, :3]).clamp(min=0.0)
    position = g.position[:, :3]
    depth = torch.linalg.vector_norm(position, dim=1, keepdim=True)
    view = -position / depth.clamp(min=1e-4)
    n = g.normal[:, :3]  # world space: only n·v enters, so the inputs are pose-invariant
    roughness = g.normal[:, 3:4]
    alpha = roughness * roughness
    # The filter reads only whether a radius reaches the step (at most 16); sky misses reach 1e4.
    radius_d = atrous.projected_pixels(g, g.hit_diffuse, depth).clamp(max=16.0)
    radius_s = atrous.projected_pixels(g, g.hit_specular * alpha, depth + g.hit_specular)
    radius_s = radius_s.clamp(max=16.0)
    eps = 1e-3
    columns = [
        torch.log1p(lum_d),
        torch.log1p(lum_s),
        torch.log1p(diffuse[:, 3:4] / (lum_d + eps)),
        torch.log1p(specular[:, 3:4] / (lum_s + eps)),
        torch.log1p(diffuse[:, 3:4]),
        torch.log1p(specular[:, 3:4]),
        roughness,
        torch.log1p(depth),
        torch.log1p(g.hit_diffuse),
        torch.log1p(g.hit_specular),
        torch.log1p(fast_lum_d.clamp(min=0.0)),
        torch.log1p(fast_lum_s.clamp(min=0.0)),
        torch.log1p(fast_lum_d.clamp(min=0.0)) - torch.log1p(lum_d),
        torch.log1p(fast_lum_s.clamp(min=0.0)) - torch.log1p(lum_s),
        atrous.luminance(albedo_d),
        atrous.luminance(albedo_s),
        torch.log1p(radius_d),
        torch.log1p(radius_s),
        torch.log1p(lum_e),
        torch.log1p(direct[:, 3:4] / (lum_e + eps)),
        torch.log1p(direct[:, 3:4]),
        (n * view).sum(1, keepdim=True),
        (g.position[:, 3:4] > 0.0).float(),
    ]
    valid = (g.position[:, 3:4] > 0.0).float()
    # Empty pixels keep their input whatever the network says: give them all-zero features.
    x = torch.nan_to_num(torch.cat(columns, dim=1), nan=0.0, posinf=0.0, neginf=0.0) * valid
    pad = FEATURES - x.shape[1]
    return torch.nn.functional.pad(x, (0, 0, 0, 0, 0, pad))


def snorm8(t: torch.Tensor) -> torch.Tensor:
    """t in [-1, 1] rounded to the Rgba8Snorm grid, with a straight-through gradient."""
    return t + (torch.round(t * 127.0) / 127.0 - t).detach()


def controls(t: torch.Tensor) -> atrous.Scales:
    """The scales of (B, 4, H, W) or (4,) pre-scale values t in [-1, 1]."""
    scale = torch.pow(SCALE_RANGE, snorm8(t))
    if scale.dim() == 1:
        return atrous.Scales(*scale.unbind())
    return atrous.Scales(scale[:, 0:1], scale[:, 1:2], scale[:, 2:3], scale[:, 3:4])


class Net(torch.nn.Module):
    def __init__(self) -> None:
        super().__init__()
        self.hidden = torch.nn.Conv2d(FEATURES, HIDDEN, 1)
        self.out = torch.nn.Conv2d(HIDDEN, OUTPUTS, 1)
        torch.nn.init.zeros_(self.out.weight)
        torch.nn.init.zeros_(self.out.bias)

    def forward(self, x: torch.Tensor) -> atrous.Scales:
        o = self.out(torch.relu(self.hidden(x)))
        return controls(torch.tanh(o[:, :CONTROLS]))


class Constant(torch.nn.Module):
    def __init__(self) -> None:
        super().__init__()
        self.o = torch.nn.Parameter(torch.zeros(CONTROLS))

    def forward(self, x: torch.Tensor) -> atrous.Scales:
        del x
        return controls(torch.tanh(self.o))
