# SPDX-License-Identifier: Apache-2.0
"""Temporal64 versus Converge metrics of the hand-written denoiser per gallery view
(docs/rfc/0005-neural-denoising.md §4.2).

Reads the .kdn dumps of `kagami_mirror0 --capture DIR --dump-denoiser SEED` (see
capture_views.py) and prints a Markdown table; --json also writes the numbers.

    python3 tools/denoiser_train/eval_baseline.py CAPTURE_DIR [--json OUT] [--floor DIR]

--floor names a second capture of the same views with fewer Converge frames: the table then
adds the SDR RMSE between the two references, the reference's own noise floor.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kdn  # noqa: E402  (sibling module, path set above)
import ldr_flip  # noqa: E402

FULL = "f064_full.kdn"


def display(planes: dict[str, np.ndarray], name: str) -> np.ndarray:
    return np.stack([planes[f"{name}.{c}"] for c in "rgb"], axis=-1)


def sdr_luma(rgb8: np.ndarray) -> np.ndarray:
    """8-bit luma as Pillow's convert("L") computes it, which the earlier gallery RMSE used."""
    r, g, b = (rgb8[..., c].astype(np.int64) for c in range(3))
    return ((r * 19595 + g * 38470 + b * 7471 + 0x8000) >> 16).astype(np.float64)


def sdr_rmse(a: np.ndarray, b: np.ndarray) -> float:
    return float(np.sqrt(np.mean((sdr_luma(a) - sdr_luma(b)) ** 2)))


def relative_mse(planes: dict[str, np.ndarray]) -> float:
    """Mean of (x - y)^2 / (y^2 + 1e-2) on pre-exposed luminance."""
    x = kdn.luminance(kdn.stack(planes, "output"))
    y = kdn.luminance(kdn.stack(planes, "target_final"))
    return float(np.mean((x - y) ** 2 / (y * y + 1e-2)))


def flicker(view_dir: Path) -> float | None:
    """Mean absolute frame-to-frame change of the output luminance over the dumped crop
    sequences, relative to the target's mean luminance. None when the view moves."""
    crops = sorted({p.name.split("_")[1] for p in view_dir.glob("f*_c*.kdn")})
    deltas, means = [], []
    for crop in crops:
        frames = sorted(view_dir.glob(f"f*_{crop}"))
        previous = None
        for path in frames:
            header, planes = kdn.read(path)
            if header["pan_rate"] != 0 or header["animate"]:
                return None
            y = kdn.luminance(kdn.stack(planes, "output"))
            if previous is not None:
                deltas.append(np.mean(np.abs(y - previous)))
            previous = y
            means.append(np.mean(kdn.luminance(kdn.stack(planes, "target_final"))))
    return float(np.mean(deltas) / max(np.mean(means), 1e-6)) if deltas else None


def evaluate(view_dir: Path, floor_dir: Path | None) -> dict:
    header, planes = kdn.read(view_dir / FULL)
    out, ref = display(planes, "display_output"), display(planes, "display_target")
    _, flip_mean, flip_p95 = ldr_flip.compare(ref, out)
    row = {
        "scene": header["scene"],
        "target_matches": header["target_matches"],
        "sdr_rmse": sdr_rmse(out, ref),
        "rel_mse": relative_mse(planes),
        "flip_mean": flip_mean,
        "flip_p95": flip_p95,
        "flicker": flicker(view_dir),
    }
    if floor_dir is not None:
        _, floor = kdn.read(floor_dir / view_dir.name / FULL)
        row["reference_floor_sdr_rmse"] = sdr_rmse(display(floor, "display_target"), ref)
    return row


def markdown(rows: list[dict]) -> str:
    floor = any("reference_floor_sdr_rmse" in r for r in rows)
    head = "| View | SDR RMSE | rel. MSE | FLIP mean | FLIP p95 | Flicker |"
    rule = "| :--- | ---: | ---: | ---: | ---: | ---: |"
    if floor:
        head += " Ref. floor |"
        rule += " ---: |"
    lines = [head, rule]
    for r in rows:
        mark = "" if r["target_matches"] else " †"
        f = "—" if r["flicker"] is None else f"{r['flicker']:.4f}"
        line = (
            f"| `{r['scene']}`{mark} | {r['sdr_rmse']:.2f} | {r['rel_mse']:.4f} | "
            f"{r['flip_mean']:.4f} | {r['flip_p95']:.4f} | {f} |"
        )
        if floor:
            line += f" {r.get('reference_floor_sdr_rmse', float('nan')):.2f} |"
        lines.append(line)
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("capture", type=Path, help="directory holding <scene>.dn/ dumps")
    parser.add_argument("--json", type=Path, help="also write the rows as JSON")
    parser.add_argument("--floor", type=Path, help="capture with fewer Converge frames")
    args = parser.parse_args()
    views = sorted(p for p in args.capture.glob("*.dn") if (p / FULL).exists())
    if not views:
        print(f"no {FULL} under {args.capture}/*.dn", file=sys.stderr)
        return 1
    rows = []
    for view in views:
        rows.append(evaluate(view, args.floor))
        print(f"evaluated {rows[-1]['scene']}", file=sys.stderr)
    print(markdown(rows))
    if args.json:
        args.json.write_text(json.dumps(rows, indent=2) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
