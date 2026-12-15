# SPDX-License-Identifier: Apache-2.0
"""Captures the denoiser dataset dumps of the 19 gallery views
(docs/rfc/0005-neural-denoising.md §4.2), one kagami_mirror0 process per view.

    python3 tools/denoiser_train/capture_views.py BUILD_DIR OUT_DIR [--seed N] [--frames N]
        [--views a,b,...]

BUILD_DIR is a configured build tree with kagami_mirror0 and kagami_gallery_assets built.
Each run holds /tmp/kagami-gpu.lock and runs with explicit-layer-only Vulkan loading.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

# Per-view flags, as docs/rendering.md §15 captures them. Every view uses the 12 GB memory tier,
# which raises only the transient-target budget: transmissive scenes need it (§15), and it
# changes no rendering.
VIEWS: dict[str, list[str]] = {
    "mirror0": [],
    "gallery_anisotropy": [],
    "gallery_clearcoat": [],
    "gallery_fog": [],
    "gallery_foliage": [],
    "gallery_glass": [],
    "gallery_iridescence": [],
    "gallery_metals": [],
    "gallery_night": [],
    "gallery_particles": ["--animate"],
    "gallery_post_bloom": ["--bloom", "0.04", "--flare", "0.002"],
    "gallery_post_dof": [],
    "gallery_post_motion": ["--pan", "1", "--bloom", "0.04"],
    "gallery_post_tiltshift": [],
    "gallery_prism": [],
    "gallery_sheen": [],
    "gallery_spotlights": [],
    "gallery_sss_decals": [],
    "gallery_sunset": [],
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--seed", type=int, default=1, help="crop placement seed")
    parser.add_argument("--frames", type=int, default=4096, help="Converge frames")
    parser.add_argument("--views", help="comma-separated subset of the views")
    args = parser.parse_args()
    names = args.views.split(",") if args.views else list(VIEWS)
    unknown = [n for n in names if n not in VIEWS]
    if unknown:
        print(f"unknown views: {', '.join(unknown)}", file=sys.stderr)
        return 1
    binary = args.build / "apps" / "kagami_mirror0"
    gallery = args.build / "assets" / "gallery"
    env = dict(os.environ, VK_LOADER_LAYERS_DISABLE="~implicit~", KAGAMI_REQUIRE_GPU="1")
    args.out.mkdir(parents=True, exist_ok=True)
    for name in names:
        command = [
            "flock", "/tmp/kagami-gpu.lock", str(binary),
            "--capture", str(args.out), "--frames", str(args.frames),
            "--dump-denoiser", str(args.seed), "--memory", "12gb", "--scene", name,
            *VIEWS[name],
        ]
        if name != "mirror0":
            command += ["--assets", str(gallery)]
        start = time.monotonic()
        log = args.out / f"{name}.log"
        with log.open("w") as stream:
            result = subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                    check=False)
        print(f"{name}: exit {result.returncode} in {time.monotonic() - start:.0f} s",
              file=sys.stderr)
        if result.returncode != 0:
            print(f"see {log}", file=sys.stderr)
            return result.returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
