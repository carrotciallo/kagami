# SPDX-License-Identifier: Apache-2.0
"""Reader for the .kdn denoiser dumps written by `kagami_mirror0 --dump-denoiser`.

A .kdn file is one line of JSON padded to a 64-byte boundary, then raw little-endian planes.
Plane offsets in the header are relative to the end of that line
(docs/rfc/0005-neural-denoising.md §4.2).
"""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np

_DTYPES = {
    "float16": np.dtype("<f2"),
    "float32": np.dtype("<f4"),
    "uint32": np.dtype("<u4"),
    "uint8": np.dtype("u1"),
}

# Rec.2020 luminance weights: the working space of every radiance plane.
LUMA_2020 = np.array([0.2627002120, 0.6779980715, 0.0593017165])  # as atrous.py


def read_header(path: str | Path) -> dict:
    """The JSON header alone, without reading the planes."""
    with Path(path).open("rb") as f:
        return json.loads(f.readline())


def read(path: str | Path) -> tuple[dict, dict[str, np.ndarray]]:
    """Returns the header and every plane as a (height, width) array, keyed by plane name."""
    raw = Path(path).read_bytes()
    end = raw.index(b"\n") + 1
    header = json.loads(raw[:end])
    if header.get("format") != "kagami-kdn" or header.get("version") != 2:
        raise ValueError(f"{path}: not a version 2 .kdn file")
    if end % header["data_alignment"] != 0:
        raise ValueError(f"{path}: data does not start at the declared alignment")
    shape = (header["height"], header["width"])
    count = shape[0] * shape[1]
    planes = {}
    for plane in header["planes"]:
        dtype = _DTYPES[plane["dtype"]]
        start = end + plane["offset"]
        planes[plane["name"]] = np.frombuffer(raw, dtype, count, start).reshape(shape)
    return header, planes


def stack(planes: dict[str, np.ndarray], group: str, channels: str = "rgb") -> np.ndarray:
    """Stacks `group.<c>` for each channel c as float32 with the channel last."""
    return np.stack([planes[f"{group}.{c}"].astype(np.float32) for c in channels], axis=-1)


def luminance(rgb: np.ndarray) -> np.ndarray:
    """Rec.2020 luminance of linear RGB with the channel last."""
    return rgb.astype(np.float64) @ LUMA_2020


def remodulate(planes: dict[str, np.ndarray], prefix: str = "") -> np.ndarray:
    """Pre-exposed radiance from the demodulated signals: the denoiser contract's remodulation
    (docs/rendering.md §6.1). `prefix="temporal_"` remodulates dn_temporal's output instead.
    Aerial perspective, fog and post effects are not applied."""
    direct = stack(planes, f"{prefix}direct")
    return (
        (stack(planes, f"{prefix}diffuse") + direct) * stack(planes, "diffuse_albedo")
        + (stack(planes, f"{prefix}specular") + direct) * stack(planes, "specular_albedo")
        + stack(planes, "emission")
    )
