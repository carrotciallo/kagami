# SPDX-License-Identifier: Apache-2.0
"""LDR-FLIP in NumPy: a port of tests/support/ldr_flip.cpp.

Independently derived from Andersson et al., "FLIP: A Difference Evaluator for Alternating
Images", 2020, doi:10.1145/3406183, sections 4.1-4.3, at 67 pixels per degree with replicated
borders. No NVIDIA implementation code is used. Keep it in step with the C++ version, which
the gates use; `kagami_render_demo_compare` prints the C++ result for the same images.
"""

from __future__ import annotations

import math

import numpy as np

_PPD = 67.0
_COLOR_RADIUS = 10  # ceil(3 * sqrt(0.04 / (2 pi^2)) * 67), eq. 6.
_FEATURE_RADIUS = 9  # ceil(3 * 0.5 * 0.082 * 67), section 4.2.1.

_RGB_TO_XYZ = np.array(
    [
        [0.4124564, 0.3575761, 0.1804375],
        [0.2126729, 0.7151522, 0.0721750],
        [0.0193339, 0.1191920, 0.9503041],
    ]
)
_XYZ_TO_RGB = np.array(
    [
        [3.2404542, -1.5371385, -0.4985314],
        [-0.9692660, 1.8760108, 0.0415560],
        [0.0556434, -0.2040259, 1.0572252],
    ]
)
_WHITE_X = 0.95047
_WHITE_Z = 1.08883


def _csf_kernel(b: float) -> np.ndarray:
    distance = np.arange(-_COLOR_RADIUS, _COLOR_RADIUS + 1) / _PPD
    return np.exp(-math.pi**2 * distance * distance / b)  # Eq. 4.


def _filters():
    csf = [_csf_kernel(b) for b in (0.0047, 0.0053, 0.04, 0.025)]
    # Eq. 4's radial 2D mixture is a sum of separable Gaussians, not the outer product of a
    # mixed 1D kernel.
    mass1 = 34.1 * math.sqrt(math.pi / 0.04) * csf[2].sum() ** 2
    mass2 = 13.5 * math.sqrt(math.pi / 0.025) * csf[3].sum() ** 2
    yellow_weight = mass1 / (mass1 + mass2)
    csf = [k / k.sum() for k in csf]
    sigma = 0.5 * 0.082 * _PPD
    variance = sigma * sigma
    position = np.arange(-_FEATURE_RADIUS, _FEATURE_RADIUS + 1, dtype=np.float64)
    g = np.exp(-position * position / (2.0 * variance))
    gaussian = g / g.sum()

    def balance(kernel: np.ndarray) -> np.ndarray:
        positive = kernel[kernel > 0].sum()
        negative = kernel[kernel <= 0].sum()
        return np.where(kernel > 0, kernel / positive, kernel / -negative)

    edge = balance(-position * g)
    point = balance((position * position - variance) * g)
    return csf, yellow_weight, gaussian, edge, point


def _convolve(plane: np.ndarray, horizontal: np.ndarray, vertical: np.ndarray) -> np.ndarray:
    """Separable convolution with replicated borders: rows first, then columns."""
    radius = len(horizontal) // 2
    height, width = plane.shape
    padded = np.pad(plane, ((0, 0), (radius, radius)), mode="edge")
    rows = np.zeros_like(plane)
    for tap, weight in enumerate(horizontal):
        rows += weight * padded[:, tap : tap + width]
    padded = np.pad(rows, ((radius, radius), (0, 0)), mode="edge")
    out = np.zeros_like(plane)
    for tap, weight in enumerate(vertical):
        out += weight * padded[tap : tap + height, :]
    return out


def _hunt_lab(rgb: np.ndarray) -> np.ndarray:
    xyz = rgb @ _RGB_TO_XYZ.T
    delta = 6.0 / 29.0

    def f(value):
        return np.where(
            value > delta**3,
            np.cbrt(value),
            value / (3.0 * delta * delta) + 4.0 / 29.0,
        )

    x = f(xyz[..., 0] / _WHITE_X)
    y = f(xyz[..., 1])
    z = f(xyz[..., 2] / _WHITE_Z)
    lightness = 116.0 * y - 16.0
    return np.stack(
        [lightness, 5.0 * lightness * (x - y), 2.0 * lightness * (y - z)], axis=-1
    )  # Eq. 7.


def _hyab(a: np.ndarray, b: np.ndarray) -> np.ndarray:
    d = a - b
    return np.abs(d[..., 0]) + np.hypot(d[..., 1], d[..., 2])  # Eq. 8.


def _opponent(srgb8: np.ndarray) -> list[np.ndarray]:
    value = srgb8.astype(np.float64) / 255.0
    rgb = np.where(value <= 0.04045, value / 12.92, ((value + 0.055) / 1.055) ** 2.4)
    xyz = rgb @ _RGB_TO_XYZ.T
    # Affine-normalized Yy/cx/cz; linear filtering commutes with the omitted Lab offsets.
    return [
        xyz[..., 1],
        xyz[..., 0] / _WHITE_X - xyz[..., 1],
        xyz[..., 1] - xyz[..., 2] / _WHITE_Z,
    ]


def _filtered_lab(opponent, csf, yellow_weight) -> np.ndarray:
    filtered = [_convolve(opponent[c], csf[c], csf[c]) for c in range(3)]
    second = _convolve(opponent[2], csf[3], csf[3])
    filtered[2] = yellow_weight * filtered[2] + (1.0 - yellow_weight) * second
    y = filtered[0]
    x = (filtered[1] + y) * _WHITE_X
    z = (y - filtered[2]) * _WHITE_Z
    rgb = np.clip(np.stack([x, y, z], axis=-1) @ _XYZ_TO_RGB.T, 0.0, 1.0)
    return _hunt_lab(rgb)


def _features(luminance, gaussian, edge, point) -> list[np.ndarray]:
    out = []
    for derivative in (edge, point):
        horizontal = _convolve(luminance, derivative, gaussian)
        vertical = _convolve(luminance, gaussian, derivative)
        out.append(np.hypot(horizontal, vertical))
    return out


def compare(reference: np.ndarray, candidate: np.ndarray) -> tuple[np.ndarray, float, float]:
    """LDR-FLIP of two sRGB-encoded uint8 images (height, width, 3), Rec.709 primaries.

    Returns the per-pixel error map, its mean and its nearest-rank p95."""
    if reference.shape != candidate.shape or reference.ndim != 3 or reference.shape[2] != 3:
        raise ValueError("FLIP: images must share a (height, width, 3) shape")
    csf, yellow_weight, gaussian, edge, point = _filters()
    ref = _opponent(reference)
    test = _opponent(candidate)
    ref_lab = _filtered_lab(ref, csf, yellow_weight)
    test_lab = _filtered_lab(test, csf, yellow_weight)
    ref_features = _features(ref[0], gaussian, edge, point)
    test_features = _features(test[0], gaussian, edge, point)
    green = _hunt_lab(np.array([0.0, 1.0, 0.0]))
    blue = _hunt_lab(np.array([0.0, 0.0, 1.0]))
    maximum = float(_hyab(green, blue)) ** 0.7
    distance = _hyab(ref_lab, test_lab) ** 0.7
    color = np.where(
        distance < 0.4 * maximum,
        distance * 0.95 / (0.4 * maximum),
        0.95 + 0.05 * (distance - 0.4 * maximum) / (0.6 * maximum),
    )
    feature = np.sqrt(
        np.maximum(
            np.abs(ref_features[0] - test_features[0]),
            np.abs(ref_features[1] - test_features[1]),
        )
        / math.sqrt(2.0)
    )
    error = np.clip(color, 0.0, 1.0) ** (1.0 - np.clip(feature, 0.0, 1.0))  # Eq. 10.
    error = error.astype(np.float32)
    count = error.size
    rank = count - count // 20 - 1  # ceil(0.95 * count) - 1.
    p95 = float(np.partition(error.ravel(), rank)[rank])
    return error, float(error.mean(dtype=np.float64)), p95
