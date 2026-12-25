# SPDX-License-Identifier: Apache-2.0
"""CLI regressions for #235; --gpu checks cuts, --upscalers checks mode selection."""
import argparse
import csv
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("mirror0", type=Path)
    cli.add_argument("--assets", type=Path)
    gpu_modes = cli.add_mutually_exclusive_group()
    gpu_modes.add_argument("--gpu", action="store_true")
    gpu_modes.add_argument("--upscalers", action="store_true")
    cli.add_argument("--validation", choices=("core", "sync", "gpuav"), default="core")
    cli.add_argument("--quality", choices=("low", "medium", "high", "ultra"), default="high")
    cli.add_argument("--artifacts", type=Path, help="Preserve the first PNG sequence and timings")
    args = cli.parse_args()
    track = Path(__file__).resolve().parents[1] / "fixtures/camera-sequence.json"
    original = json.loads(track.read_text())

    def run(p, *options):
        cmd = [str(args.mirror0.resolve()), "--sequence", str(p), *map(str, options)]
        cmd += ["--quality", args.quality]
        if args.assets:
            cmd += ["--assets", str(args.assets)]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        assert "Validation Error" not in result.stderr and "VUID-" not in result.stderr, result.stderr
        return result

    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        broken = root / "invalid.json"
        cases = [
            ({"version": 2}, "sequence.version"),
            ({"version": 1, "shots": [{"frames": []}]}, "shots[0].frames"),
            ({"version": 1, "shots": [{"frames": [{}]}]}, "shots[0].frames[0].position"),
        ]
        invalid_lens = json.loads(track.read_text())
        invalid_lens["shots"][1]["frames"][1]["fNumber"] = .25
        cases.append((invalid_lens, "shots[1].frames[1].fNumber"))
        for value, message in cases:
            broken.write_text(json.dumps(value))
            result = run(broken, "--benchmark", "--assets", "/path-that-does-not-exist")
            assert result.returncode and message in result.stderr, result.stderr
        for extra in ("--drt", "hdr1000-rec2020"), ("--dump-denoiser", "1"):
            result = run(track, "--benchmark", *extra, "--assets", "/path-that-does-not-exist")
            assert result.returncode and "other playback or capture option" in result.stderr, (
                result.stderr
            )
        result = run(track, "--benchmark", "--exr", "--assets", "/path-that-does-not-exist")
        assert result.returncode and "--exr requires --out" in result.stderr, result.stderr
        for vendor in ("dlss", "dlss-rr", "fsr4", "xess"):
            for playback in ("--benchmark", "--out"):
                mode = [playback] if playback == "--benchmark" else [playback, root / vendor]
                result = run(track, *mode, "--upscaler", vendor,
                             "--assets", "/path-that-does-not-exist")
                assert result.returncode and "--sequence supports --upscaler" in result.stderr, (
                    result.stderr
                )
        occupied = root / "occupied"
        occupied.mkdir()
        (occupied / "keep").write_text("untouched")
        result = run(track, "--out", occupied)
        assert result.returncode and "new or empty directory" in result.stderr, result.stderr
        if args.upscalers:
            for name, pass_name in ((None, "taau"), ("taau", "taau"), ("fsr3", "fsr3_accumulate")):
                selection = [] if name is None else ["--upscaler", name]
                target = (args.artifacts if name is None and args.artifacts else
                          root / (name or "default"))
                result = run(track, "--out", target, *selection, "--validation", args.validation)
                assert not result.returncode, result.stderr
                assert f"sequence observed {pass_name} pass, pixel readback: yes" in result.stderr, (
                    result.stderr
                )
                assert sorted(p.name for p in target.glob("*.png")) == [
                    f"{n:06}.png" for n in range(1, 5)
                ]
                with (target / "timings.csv").open() as src:
                    rows = list(csv.DictReader(src))
                assert [r["frame"] for r in rows] == ["1", "2", "3", "4"], rows
                assert all(float(r["gpu_span_ms"]) > 0 for r in rows), rows
                print(result.stderr)
                result = run(track, "--benchmark", *selection, "--validation", args.validation)
                assert not result.returncode, result.stderr
                assert f"sequence observed {pass_name} pass, pixel readback: no" in result.stderr, (
                    result.stderr
                )
                assert "0 of 4 frames missing" in result.stderr, result.stderr
                print(result.stderr)
            return
        if not args.gpu:
            return

        normal = args.artifacts or root / "normal"
        result = run(track, "--out", normal, "--validation", args.validation)
        assert not result.returncode, result.stderr
        print(result.stderr)
        assert "sequence observed taau pass, pixel readback: yes" in result.stderr, result.stderr
        assert sorted(p.name for p in normal.glob("*.png")) == [
            f"{n:06}.png" for n in range(1, 5)
        ]
        with (normal / "timings.csv").open() as src:
            rows = list(csv.DictReader(src))
        assert [r["frame"] for r in rows] == ["1", "2", "3", "4"], rows
        assert all(float(r["gpu_span_ms"]) > 0 for r in rows), rows

        # Use an independently launched renderer, with the cut at the same submitted
        # sample index but different preceding poses. Identical cut pixels cannot
        # have depended on the previous shot.
        cut = root / "cut.json"
        alt = json.loads(track.read_text())
        alt["shots"][0]["frames"] = [original["shots"][1]["frames"][0]] * 2
        alt["shots"][1]["frames"] = original["shots"][1]["frames"][:1]
        cut.write_text(json.dumps(alt))
        second = root / "cut"
        result = run(cut, "--out", second, "--validation", args.validation)
        assert not result.returncode, result.stderr
        assert (normal / "000003.png").read_bytes() == (second / "000003.png").read_bytes(), (
            "same-index cut pixels depend on the previous shot"
        )

        # Same pose/sample index as the continuous fourth frame; add a cut so
        # that it cannot use the third frame's history.
        alt = json.loads(track.read_text())
        alt["shots"].append({"frames": [alt["shots"][1]["frames"].pop()]})
        cut.write_text(json.dumps(alt))
        third = root / "reset-four"
        result = run(cut, "--out", third, "--validation", args.validation)
        assert not result.returncode, result.stderr
        assert (normal / "000004.png").read_bytes() != (third / "000004.png").read_bytes(), (
            "continuous frame did not retain history"
        )
        result = run(track, "--benchmark", "--validation", args.validation)
        assert not result.returncode, result.stderr
        assert "0 of 4 frames missing" in result.stderr, result.stderr
        assert "sequence observed taau pass, pixel readback: no" in result.stderr, result.stderr
        print(result.stderr)


if __name__ == "__main__":
    main()
