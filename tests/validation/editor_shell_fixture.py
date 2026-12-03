"""Prepare the shared, local-only editor shell model and video fixtures."""

import argparse
import json
from pathlib import Path
import shutil

from review_scene_objects_windows_runtime_regression import fingerprint, fixture_gltf, require, write_json


INITIAL_NAME = "Shell fixture A"
REPLACEMENT_NAME = "Shell fixture B"
CONTROL_NAME = "Shell control occurrence"
EDITED_NAME = "Shell fixture edited"
VIDEO_FRAME = 4
START_SIZE = (1440, 1080)
RESIZES = ((1600, 1080), (1360, 1000), START_SIZE)
CAMERA_POSITION = (0, 0, 4)


def shell_model(path, name, color):
    fixture_gltf(path, name, 0.6, color, (0, 0, 0))
    model = json.loads(path.read_bytes())
    model["nodes"].append({"name": CONTROL_NAME, "mesh": 1, "translation": [-1.05, 0, 0], "scale": [0.55, 0.55, 1]})
    model["scenes"][0]["nodes"].append(1)
    model["meshes"].append({"primitives": [{**model["meshes"][0]["primitives"][0], "material": 1}]})
    model["materials"].append({**model["materials"][0],
        "pbrMetallicRoughness": {**model["materials"][0]["pbrMetallicRoughness"], "baseColorFactor": [0.68, 0.035, 0.72, 1]}})
    write_json(path, model)


def prepare_shell_fixture(output, video_fixture):
    output.mkdir()
    reference = json.loads((video_fixture / "manifest.json").read_bytes())
    clip = reference["clips"]["mp4"]
    require(len(clip["frames"]) > VIDEO_FRAME + 1 and clip["frames"][VIDEO_FRAME]["pts"] == 400
            and clip["frames"][VIDEO_FRAME + 1]["pts"] == 440, "Use the numbered H.264 VFR fixture from video_pts_fixtures.py")
    initial, replacement = output / "shell-initial.gltf", output / "shell-replacement.gltf"
    shell_model(initial, INITIAL_NAME, (0.05, 0.48, 0.64))
    # A square replacement frames predictably with the default camera when opened through the model dialog.
    fixture_gltf(replacement, REPLACEMENT_NAME, 0.6, (0.86, 0.40, 0.03), (0, 0, 0))
    video = output / clip["file"]
    shutil.copyfile(video_fixture / clip["file"], video)
    files = {path.name: fingerprint(path) for path in (initial, replacement, video)}
    require(files[video.name]["sha256"] == clip["sha256"], "The copied video differs from the verified numbered fixture")
    result = {"initialModel": initial.name, "replacementModel": replacement.name, "sourceNode": 0, "controlNode": 1,
              "initialName": INITIAL_NAME, "replacementName": REPLACEMENT_NAME, "controlName": CONTROL_NAME,
              "editedName": EDITED_NAME, "video": video.name, "seekFrame": VIDEO_FRAME, "videoFixture": reference,
              "files": files, "windowSize": START_SIZE, "resizes": RESIZES, "cameraPosition": CAMERA_POSITION}
    write_json(output / "editor-shell-fixture.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--video-fixture", type=Path, required=True)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    prepare_shell_fixture(args.output.resolve(), args.video_fixture.resolve(strict=True))
