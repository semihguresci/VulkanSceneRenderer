"""Measure the native editor with four offline, timestamped RGB previews."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import struct
import subprocess
from tempfile import mkdtemp
import time

import numpy as np
from PIL import Image

from bim_editor_qualification_fixture import CAMERA_FOV, CAMERA_POSITION, CAMERA_TARGET, MODEL, WINDOW_SIZE
from display_capture_test_support import validation_log_error


TILE_SIZE = (128, 80)
FRAMES = 72
COLORS = {
    "front": (221, 37, 67),
    "left": (47, 199, 101),
    "rear": (43, 107, 227),
    "right": (223, 157, 36),
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def make_feeds(folder):
    width, height = TILE_SIZE
    calibration = {
        "distortionModel": "plumb_bob", "d": [0] * 5,
        "k": [100, 0, width / 2, 0, 100, height / 2, 0, 0, 1],
        "r": [1, 0, 0, 0, 1, 0, 0, 0, 1],
        "p": [100, 0, width / 2, 0, 0, 100, height / 2, 0, 0, 0, 1, 0],
        "binningX": 0, "binningY": 0,
        "roi": {"xOffset": 0, "yOffset": 0, "width": width, "height": height, "doRectify": False},
    }
    feeds = []
    timestamps = {}
    for index, (camera, rgb) in enumerate(COLORS.items(), 1):
        optical_frame = camera + "_optical"
        calibration_bytes = json.dumps([optical_frame, width, height, calibration], sort_keys=True).encode("utf-8")
        stamp = index * 75_000_000
        header = {
            "schema": "container.ros-camera-snapshot", "version": 1,
            "robotId": "fixture", "cameraId": camera, "session": "01" * 16, "sequence": 1,
            "width": width, "height": height, "encoding": "rgb8", "opticalFrame": optical_frame,
            "acquisitionStamp": {"seconds": 42, "nanoseconds": stamp},
            "receivedUnixNanoseconds": time.time_ns(), "droppedImages": 0,
            "calibrationId": hashlib.sha256(calibration_bytes).hexdigest(), "calibration": calibration,
        }
        encoded = json.dumps(header, separators=(",", ":")).encode("utf-8")
        snapshot = folder / (camera + ".rgb")
        snapshot.write_bytes(b"VSRCAM1\0" + struct.pack("<I", len(encoded)) + encoded + bytes(rgb) * width * height)
        feeds.append({"robotId": "fixture", "cameraId": camera, "source": "ros2", "snapshot": snapshot.name,
                      "opticalFrame": optical_frame, "staleMs": 60000})
        timestamps[camera] = 42_000_000_000 + stamp
    config = folder / "camera-feeds.json"
    write_json(config, {"version": 1, "feeds": feeds})
    return config, timestamps


def working_set(process):
    if os.name == "nt":
        from camera_workspace_windows_runtime_regression import working_set as windows_working_set
        return windows_working_set(process)["workingSetBytes"]
    content = Path(f"/proc/{process.pid}/status").read_text(encoding="utf-8")
    return next(int(line.split()[1]) * 1024 for line in content.splitlines() if line.startswith("VmRSS:"))


def percentiles(values):
    ordered = sorted(values)
    require(ordered and all(math.isfinite(value) and value >= 0 for value in ordered), "Invalid frame samples")
    return {f"p{percent}": ordered[math.ceil(len(ordered) * percent / 100) - 1] for percent in (50, 95, 99)}


def run_phase(renderer, directory, timeout, feeds=None):
    directory.mkdir()
    schedule = directory / "sequence.json"
    write_json(schedule, {"schemaVersion": 1, "frames": FRAMES, "sampleFrames": [FRAMES],
                          "telemetryFrames": [1, FRAMES - 1]})
    screenshot = directory / "editor.png"
    first_telemetry = directory / "editor.frame-0001.telemetry.json"
    warm_telemetry = directory / f"editor.frame-{FRAMES - 1:04d}.telemetry.json"
    (directory / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    environment = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(directory), "VK_LOADER_DEBUG": "layer"}
    command = [str(renderer), "--model", str(MODEL), "--hidden", "--validation", "--msaa", "1",
               "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--sky", "plain",
               "--render-technique", "deferred-raster", "--width", str(WINDOW_SIZE[0]), "--height", str(WINDOW_SIZE[1]),
               "--camera-position", *map(str, CAMERA_POSITION), "--camera-target", *map(str, CAMERA_TARGET),
               "--camera-fov", str(CAMERA_FOV), "--editor-layout", str(directory / "editor.ini"),
               "--capture-sequence", str(schedule), "--screenshot", str(screenshot)]
    if feeds:
        command.extend(("--live-cameras", str(feeds)))
    first_seconds = None
    resident_near_capture = 0
    peak_resident = 0
    log_path = directory / "renderer.log"
    with log_path.open("wb") as log:
        start = time.monotonic()
        with subprocess.Popen(command, cwd=directory, env=environment, stdin=subprocess.DEVNULL, stdout=log,
                              stderr=subprocess.STDOUT, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            try:
                while process.poll() is None:
                    now = time.monotonic()
                    require(now - start <= timeout, f"Renderer exceeded timeout. See {log_path}")
                    if first_seconds is None and first_telemetry.is_file():
                        first_seconds = now - start
                    try:
                        resident = working_set(process)
                    except (OSError, StopIteration):
                        resident = 0
                    if resident:
                        peak_resident = max(peak_resident, resident)
                        if warm_telemetry.is_file() and not resident_near_capture:
                            resident_near_capture = resident
                    time.sleep(.015)
                require(process.returncode == 0, f"Renderer exited {process.returncode}. See {log_path}")
            finally:
                if process.poll() is None:
                    process.kill()
    report = log_path.read_text(encoding="utf-8", errors="replace")
    require('Inserted device layer "VK_LAYER_KHRONOS_validation"' in report and not validation_log_error(report),
            f"Missing or failing Vulkan validation. See {log_path}")
    require(first_seconds is not None and resident_near_capture > 0, f"Timing or memory observation missing in {directory}")
    warm = json.loads(warm_telemetry.read_bytes())
    capture = json.loads(screenshot.with_suffix(".png.capture.json").read_bytes())
    require(capture["includesUi"] and (capture["width"], capture["height"]) == WINDOW_SIZE, capture)
    recent = [row for row in warm["frameHistory"] if row["frameIndex"] >= FRAMES - 41]
    require(len(recent) >= 38, f"Only {len(recent)} warm frame samples")
    return warm, screenshot, {
        "renderer": warm["build"], "gpu": warm["gpu"], "firstObservedFrameSeconds": first_seconds,
        "residentNearCaptureBytes": resident_near_capture, "sampledPeakResidentBytes": peak_resident,
        "warmFrames": recent,
        "cpuFrameMs": percentiles([row["cpuPhasesMs"]["Frame"] for row in recent]),
        "cpuReadbackPhaseMs": percentiles([row["cpuPhasesMs"]["Readbacks"] for row in recent]),
        "pngReadback": {"copies": 1, "rawRgbaBytes": math.prod(WINDOW_SIZE) * 4},
        "command": command, "screenshot": screenshot.name,
    }


def verify_tiles(active, inactive_png, active_png, timestamps):
    player = active["cameraPlayer"]
    require(player["tileCount"] == len(COLORS) and all(tile["visible"] for tile in player["tiles"]), player)
    expected_copies = len(COLORS) * active["framesInFlight"]
    expected_bytes = expected_copies * math.prod(TILE_SIZE) * 4
    require(player["previewUpload"] == {"copies": expected_copies, "rgbaBytes": expected_bytes}, player)

    def camera_half(path):
        with Image.open(path) as image:
            return np.asarray(image.convert("RGB"), dtype=np.int16)[:, WINDOW_SIZE[0] // 2:]

    before, after = camera_half(inactive_png), camera_half(active_png)
    witnesses = {}
    for tile in player["tiles"]:
        camera = tile["cameraId"]
        rgb = COLORS[camera]
        require(tile["frameTimeNs"] == timestamps[camera] and tile["centerRgb"] == list(rgb) and
                tile["retainedRgbaBytes"] == math.prod(TILE_SIZE) * 4 and tile["presentedSerial"] > 0, tile)
        old_count = np.count_nonzero(np.max(np.abs(before - rgb), axis=2) <= 8)
        new_count = np.count_nonzero(np.max(np.abs(after - rgb), axis=2) <= 8)
        require(new_count - old_count > 1000, f"No visible Vulkan texture for {camera}: {old_count} → {new_count}")
        witnesses[camera] = {"presentedTimestampNs": tile["frameTimeNs"], "rgb": rgb,
                             "matchingPixels": int(new_count), "idleMatchingPixels": int(old_count)}
    return {"upload": player["previewUpload"], "retainedCpuRgbaBytes": player["retainedRgbaBytes"],
            "allocatedPreviewBytes": player["gpuBytes"], "tileWitnesses": witnesses}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="bim-editor-cameras-", dir=args.output.resolve()))
    print(f"BIM editor camera evidence {work}", flush=True)
    model_sha = hashlib.sha256(MODEL.read_bytes()).hexdigest()
    _, idle_png, idle = run_phase(renderer, work / "idle", args.timeout)
    feed_directory = work / "feeds"
    feed_directory.mkdir()
    feeds, timestamps = make_feeds(feed_directory)
    active_state, active_png, active = run_phase(renderer, work / "active", args.timeout, feeds)
    require(idle["renderer"] == active["renderer"], "Benchmark phases report different builds")
    if args.expected_revision:
        require(active["renderer"]["revision"] == args.expected_revision, active["renderer"])
    require(hashlib.sha256(MODEL.read_bytes()).hexdigest() == model_sha, "Editor changed the authored IFC fixture")
    textures = verify_tiles(active_state, idle_png, active_png, timestamps)
    write_json(work / "results.json", {"schema": "container.bim-editor-camera-qualification", "version": 1,
                                     "host": platform.platform(), "fixtureSha256": model_sha,
                                     "idle": idle, "fourPreviews": active, "textures": textures})
    print("PASS four timestamped Vulkan previews and idle/active frame, readback and memory observations", flush=True)


if __name__ == "__main__":
    main()
