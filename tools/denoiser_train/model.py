# SPDX-License-Identifier: Apache-2.0
"""N1a: a per-pixel 32 → 16 → 16 MLP that steers the hand-written À-Trous filter
(docs/rfc/0005-neural-denoising.md §4.3, the shape the N2 probe measured).

The network sees only what dn_temporal has at its end, per pixel, and writes the four controls
of one Rgba8 parameter plane, shared by the three À-Trous iterations: luminance, normal and
plane scales (16^tanh, so 1/16..16) and a filter strength (clamped to 0..1). Its last layer
starts at zero, so an untrained network reproduces the hand-written filter exactly.
"""

from __future__ import annotations

import torch

import atrous

FEATURES = 32
HIDDEN = 16
OUTPUTS = 16
CONTROLS = 4  # luminance, normal, plane, strength; outputs 4..15 are unused padding.
# Scales span 1/16..16. The hand-written filter is too narrow on most pixels; with 1/4..4 the
# luminance and normal scales sat at their bounds after 100 overfit steps.
SCALE_RANGE = 16.0


def features(
    diffuse: torch.Tensor,
    specular: torch.Tensor,
    g: atrous.Guides,
    albedo_d: torch.Tensor,
    albedo_s: torch.Tensor,
    fast_lum_d: torch.Tensor,
    fast_lum_s: torch.Tensor,
) -> torch.Tensor:
    """(B, 32, H, W) inputs: log-compressed signal statistics and geometry, zero-padded."""
    lum_d = atrous.luminance(diffuse[:, :3]).clamp(min=0.0)
    lum_s = atrous.luminance(specular[:, :3]).clamp(min=0.0)
    position = g.position[:, :3]
    depth = torch.linalg.vector_norm(position, dim=1, keepdim=True)
    view = -position / depth.clamp(min=1e-4)
    n = g.normal[:, :3]
    roughness = g.normal[:, 3:4]
    alpha = roughness * roughness
    radius_d = atrous.projected_pixels(g, g.hit_diffuse, depth)
    radius_s = atrous.projected_pixels(g, g.hit_specular * alpha, depth + g.hit_specular)
    eps = 1e-3
    columns = [
        torch.log1p(lum_d),
        torch.log1p(lum_s),
        torch.log1p(diffuse[:, 3:4] / (lum_d + eps)),
        torch.log1p(specular[:, 3:4] / (lum_s + eps)),
        torch.log1p(diffuse[:, 3:4]),
        torch.log1p(specular[:, 3:4]),
        n,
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
        (n * view).sum(1, keepdim=True),
        (g.position[:, 3:4] > 0.0).float(),
    ]
    x = torch.cat(columns, dim=1)
    x = torch.nan_to_num(x, nan=0.0, posinf=0.0, neginf=0.0)
    pad = FEATURES - x.shape[1]
    return torch.nn.functional.pad(x, (0, 0, 0, 0, 0, pad))


class Net(torch.nn.Module):
    def __init__(self) -> None:
        super().__init__()
        self.hidden = torch.nn.Conv2d(FEATURES, HIDDEN, 1)
        self.out = torch.nn.Conv2d(HIDDEN, OUTPUTS, 1)
        torch.nn.init.zeros_(self.out.weight)
        torch.nn.init.zeros_(self.out.bias)

    def forward(self, x: torch.Tensor) -> atrous.Scales:
        o = self.out(torch.relu(self.hidden(x)))
        scale = torch.pow(SCALE_RANGE, torch.tanh(o[:, :3]))
        return atrous.Scales(
            luminance=scale[:, 0:1],
            normal=scale[:, 1:2],
            plane=scale[:, 2:3],
            strength=torch.clamp(1.0 + o[:, 3:4], 0.0, 1.0),
        )
