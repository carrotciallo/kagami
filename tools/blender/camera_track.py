# SPDX-License-Identifier: Apache-2.0
"""Writes the camera of a Blender scene as a track for `kagami_mirror0 --sequence`.

    blender -b film.blend --python tools/blender/camera_track.py -- --out track.json --ev100 9

Every frame of the scene's range becomes one frame of the track (docs/prototype.md, "Deterministic
camera sequence"). A shot starts where a marker binds a camera or the active camera changes.
"""
import argparse
import json
import math
from pathlib import Path
import sys

import bpy
from mathutils import Matrix

MIN_F_NUMBER = 0.5
MAX_BLADES = 16
# Blender is right-handed with +Z up, Kagami with +Y up. Cameras look along their local -Z in both.
TO_KAGAMI = Matrix.Rotation(math.radians(-90.0), 4, "X")


def rounded(values):
    return [round(v, 9) for v in values]


def focus_distance(camera, pose, depsgraph):
    """Along the view axis, in scene units."""
    target = camera.data.dof.focus_object
    if target is None:
        return camera.data.dof.focus_distance
    offset = target.evaluated_get(depsgraph).matrix_world.translation - pose.translation
    return abs(offset.dot(pose.to_quaternion() @ type(offset)((0.0, 0.0, -1.0))))


def camera_frame(scene, ev100):
    depsgraph = bpy.context.evaluated_depsgraph_get()
    camera = scene.camera.evaluated_get(depsgraph)
    lens = camera.data
    if lens.type != "PERSP":
        raise ValueError(f"camera {camera.name} is not a perspective camera")
    if lens.shift_x != 0.0 or lens.shift_y != 0.0:
        raise ValueError(f"camera {camera.name} has a lens shift, which a track cannot hold")
    pose = camera.matrix_world
    location, rotation, _ = (TO_KAGAMI @ pose).decompose()
    meters = scene.unit_settings.scale_length
    corners = lens.view_frame(scene=scene)  # Of the image, at some depth in camera space.
    height = max(c.y for c in corners) - min(c.y for c in corners)
    blurred = scene.render.use_motion_blur
    frame = {
        "position": rounded(location * meters),
        "rotation": rounded((rotation.x, rotation.y, rotation.z, rotation.w)),
        "verticalFov": 2.0 * math.atan(0.5 * height / -corners[0].z),
        "focalLength": lens.lens * 1e-3,
        "focusDistance": focus_distance(camera, pose, depsgraph) * meters,
        "fNumber": lens.dof.aperture_fstop if lens.dof.use_dof else 0.0,
        "shutterAngle": 2.0 * math.pi * scene.render.motion_blur_shutter if blurred else 0.0,
        "ev100": ev100 - scene.view_settings.exposure,
    }
    if 0.0 < frame["fNumber"] < MIN_F_NUMBER:
        raise ValueError(f"camera {camera.name}: the f-number is below {MIN_F_NUMBER}")
    if frame["shutterAngle"] > 2.0 * math.pi:
        raise ValueError("the shutter is open for more than one frame")
    if lens.dof.use_dof and lens.dof.aperture_blades >= 3:
        frame["bladeCount"] = min(lens.dof.aperture_blades, MAX_BLADES)
    return frame


def track(scene, ev100):
    cuts = {marker.frame for marker in scene.timeline_markers if marker.camera}
    shots = []
    previous = None
    for number in range(scene.frame_start, scene.frame_end + 1):
        scene.frame_set(number)
        if scene.camera is None:
            raise ValueError(f"frame {number} has no active camera")
        if not shots or number in cuts or scene.camera != previous:
            shots.append({"frames": []})
        previous = scene.camera
        shots[-1]["frames"].append(camera_frame(scene, ev100))
    return {"version": 1, "fps": scene.render.fps / scene.render.fps_base, "shots": shots}


def main():
    cli = argparse.ArgumentParser(prog="camera_track.py", description=__doc__.splitlines()[0])
    cli.add_argument("--out", type=Path, required=True)
    cli.add_argument("--ev100", type=float, required=True,
                     help="manual exposure of the frames whose Blender exposure is 0")
    args = cli.parse_args(sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    result = track(bpy.context.scene, args.ev100)
    args.out.write_text(json.dumps(result, indent=1) + "\n")
    frames = sum(len(shot["frames"]) for shot in result["shots"])
    print(f"{args.out}: {frames} frames in {len(result['shots'])} shots")


try:
    main()
except (OSError, ValueError) as error:
    sys.exit(f"camera_track.py: {error}")  # Blender alone would exit with 0.
