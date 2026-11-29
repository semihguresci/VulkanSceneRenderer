"""Publish a native BIM simulator's RGB-D and telemetry as live viewport snapshots."""

import argparse
import base64
import json
import math
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
import uuid


REPO_ROOT = Path(__file__).resolve().parents[1]
FIXTURES = REPO_ROOT / "tests/fixtures/robotics"
INSPECTION_FIXTURE = FIXTURES / "live-inspection"
sys.path.insert(0, str(REPO_ROOT / "ros2/bim_ros_bridge"))
from bim_ros_bridge.transport import DriveStream, native_input_path


SCHEMA = "container.live-robot-sensors"
VERSION = 1
MAX_HEADER_BYTES = 64 * 1024
MAX_PREVIEW_HZ = 10
MAX_LIDAR_BEARINGS = 1024


def read_json(path):
    with path.open("rb") as source:
        data = source.read(MAX_HEADER_BYTES + 1)
    if len(data) > MAX_HEADER_BYTES:
        raise ValueError(f"JSON input exceeds {MAX_HEADER_BYTES} bytes: {path}")
    result = json.loads(data)
    if not isinstance(result, dict):
        raise ValueError(f"Expected a JSON object: {path}")
    return result


def write_snapshot(path, packet):
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".robot-sensors-", delete=False) as output:
        staged = Path(output.name)
    try:
        staged.write_bytes(packet)
        for attempt in range(6):
            try:
                os.replace(staged, path)
                return
            except PermissionError:
                # A reader may hold the old name open while Windows replaces it.
                if attempt == 5:
                    raise
                time.sleep(.01)
    finally:
        staged.unlink(missing_ok=True)


def validate_output(path):
    if path.is_symlink():
        raise ValueError(f"Choose a regular snapshot file: {path}")
    if not path.exists():
        return
    try:
        with path.open("rb") as existing:
            header = existing.readline(MAX_HEADER_BYTES + 1)
        if len(header) <= MAX_HEADER_BYTES and header.endswith(b"\n"):
            value = json.loads(header)
            if isinstance(value, dict) and value.get("schema") == SCHEMA and value.get("version") == VERSION:
                return
    except (OSError, ValueError):
        pass
    raise ValueError(f"Output already exists and is not a live robot snapshot: {path}")


def live_camera_path(path, directory):
    source = path if path is not None else FIXTURES / "doorway-ros2-camera.json"
    spec = read_json(source)
    if path is None:
        # Increase preview resolution while keeping the doorway camera's field of view.
        for field in ("width", "height", "fx", "fy", "cx", "cy"):
            spec["intrinsics"][field] *= 4
    timing = spec.setdefault("timing", {})
    if not isinstance(timing, dict):
        raise ValueError(f"Expected a camera timing object: {source}")
    timing["firstTick"] = 0
    if "framesPerSecondMilliHz" in timing:
        rate = timing["framesPerSecondMilliHz"]
        if type(rate) is not int or rate <= 0:
            raise ValueError(f"Expected a positive camera rate in millihertz: {source}")
        timing["framesPerSecondMilliHz"] = min(rate, MAX_PREVIEW_HZ * 1000)
    spec_path = directory / "camera.json"
    spec_path.write_text(json.dumps(spec, allow_nan=False), encoding="utf-8")
    return spec_path


def default_scenario(directory):
    scenario = read_json(FIXTURES / "doorway-ros2-drive.json")
    scenario["lidar"] = {
        "scansPerSecondMilliHz": MAX_PREVIEW_HZ * 1000,
        "azimuthSamples": 96,
        "elevationAngles": [0],
        "minRangeMeters": .05,
        "maxRangeMeters": 8,
        "mount": {"xyz": [0, 0, .7]},
    }
    path = directory / "scenario.json"
    path.write_text(json.dumps(scenario), encoding="utf-8")
    return path


def world_from_camera(base, mount):
    sine = math.sin(base["yaw"])
    cosine = math.cos(base["yaw"])
    columns = [[cosine * x - sine * y, sine * x + cosine * y, z, w] for x, y, z, w in mount]
    columns[3][:3] = [offset + position for offset, position in zip(columns[3][:3], base["position"], strict=True)]
    return columns


def lidar_row(calibration, sample):
    if calibration is None or sample is None:
        return [], 0.0, 0.0
    elevations = calibration["elevationAngles"]
    bearings = calibration["azimuthSamples"]
    row = min(range(len(elevations)), key=lambda index: abs(elevations[index]))
    ranges = sample["rangesMeters"]
    if len(ranges) != len(elevations) * bearings:
        raise ValueError("Native LiDAR sample does not match its calibration")
    stride = math.ceil(bearings / MAX_LIDAR_BEARINGS)
    selected = ranges[row * bearings:(row + 1) * bearings:stride]
    values = [value if type(value) in (int, float) else None for value in selected]
    return values, calibration["azimuthStart"], calibration["azimuthIncrement"] * stride


def make_packet(description, sample, session):
    calibration = description["camera"]
    camera = sample["camera"]
    pixels = calibration["width"] * calibration["height"]
    rgb = base64.b64decode(camera["rgb8Base64"], validate=True)
    depth = base64.b64decode(camera["depth32fc1Base64"], validate=True)
    if len(rgb) != pixels * 3 or len(depth) != pixels * 4:
        raise ValueError("Native RGB-D sample does not match its calibration")
    ranges, angle, increment = lidar_row(description["lidar"], sample["lidar"])
    base = sample["base"]
    header = {
        "schema": SCHEMA,
        "version": VERSION,
        "sequence": camera["sampleIndex"],
        "session": session,
        "robotId": description["robotId"],
        "tick": sample["tick"],
        "ticksPerSecond": description["ticksPerSecond"],
        **{name: calibration[name] for name in ("width", "height", "nearMeters", "farMeters", "fx", "fy", "cx", "cy")},
        "worldFromCamera": world_from_camera(base, calibration["baseFromCamera"]),
        "positionMeters": base["position"],
        "yawRadians": base["yaw"],
        "linearMetersPerSecond": sample["twist"]["linearMetersPerSecond"],
        "angularRadiansPerSecond": sample["twist"]["angularRadiansPerSecond"],
        "lidarRangesMeters": ranges,
        "lidarAngleMinRadians": angle,
        "lidarAngleIncrementRadians": increment,
        "contact": sample.get("blockingEntityId") or None,
        "sourceNamespace": description["sourceNamespace"],
        "sceneSource": description["sceneSource"],
    }
    encoded = json.dumps(header, separators=(",", ":"), allow_nan=False).encode("utf-8") + b"\n"
    if len(encoded) > MAX_HEADER_BYTES:
        raise ValueError("Live robot snapshot header exceeds its size limit")
    return encoded + rgb + depth


def publish(args, simulator, scenario, camera, output):
    command = [str(simulator), "--stream", native_input_path(simulator, args.scene), args.namespace,
               native_input_path(simulator, scenario), "--camera", native_input_path(simulator, camera)]
    session = uuid.uuid4().hex
    with DriveStream(command) as stream:
        description = stream.request("describe", timeout=60)
        last_tick = description["tickLimit"]
        if args.max_ticks is not None:
            last_tick = min(last_tick, args.max_ticks)
        period = 1 / description["ticksPerSecond"]
        sample = stream.request("observe")
        deadline = time.monotonic()
        last_write = -math.inf
        for tick in range(last_tick + 1):
            if tick:
                deadline = max(deadline + period, time.monotonic())
                time.sleep(max(0, deadline - time.monotonic()))
                sample = stream.request("step", tick=tick, linearMetersPerSecond=args.linear,
                                        angularRadiansPerSecond=args.angular)
            if sample["tick"] != tick:
                raise ValueError("Native drive stream returned an unexpected tick")
            if sample["camera"] is None:
                continue
            packet = make_packet(description, sample, session)
            time.sleep(max(0, last_write + 1 / MAX_PREVIEW_HZ - time.monotonic()))
            write_snapshot(output, packet)
            last_write = time.monotonic()
            if tick == 0:
                print(f"Publishing {description['robotId']} sensors to {output}", flush=True)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sim-executable", type=Path, required=True, help="Physics-enabled BimRoboticsSim executable")
    parser.add_argument("--demo", choices=("doorway", "inspection"), default="doorway",
                        help="Use the doorway or colored inspection-room demo")
    parser.add_argument("--scene", type=Path, help="Override the demo's IFC or IFCX model")
    parser.add_argument("--scenario", type=Path, help="Override the demo's native drive stream scenario JSON")
    parser.add_argument("--camera", type=Path,
                        help="Override the demo's calibrated native camera JSON")
    parser.add_argument("--namespace", help="BIM source namespace used by the scenario")
    parser.add_argument("--output", type=Path, required=True, help="Latest live snapshot path")
    parser.add_argument("--max-ticks", type=int, help="Stop early at this tick. Zero publishes only the initial frame")
    parser.add_argument("--linear", type=float, default=.35, help="Simulated constant forward speed in metres/second")
    parser.add_argument("--angular", type=float, default=0.0, help="Simulated constant yaw rate in radians/second")
    args = parser.parse_args()
    if args.max_ticks is not None and args.max_ticks < 0:
        parser.error("--max-ticks must be zero or positive")
    if not abs(args.linear) <= 10 or not abs(args.angular) <= 50:
        parser.error("--linear and --angular must be within ±10 m/s and ±50 rad/s")
    if args.demo == "inspection":
        args.scene = args.scene or INSPECTION_FIXTURE / "inspection-room.ifc"
        args.scenario = args.scenario or INSPECTION_FIXTURE / "scenario.json"
        args.camera = args.camera or INSPECTION_FIXTURE / "camera.json"
        args.namespace = args.namespace or "live-inspection"
    else:
        args.scene = args.scene or FIXTURES / "doorway.ifc"
        args.namespace = args.namespace or "doorway"
    return args


def stop(_signum, _frame):
    raise KeyboardInterrupt


def main():
    args = parse_args()
    signal.signal(signal.SIGTERM, stop)
    if hasattr(signal, "SIGBREAK"):
        signal.signal(signal.SIGBREAK, stop)
    try:
        output = args.output.absolute()
        output.parent.mkdir(parents=True, exist_ok=True)
        validate_output(output)
        simulator = args.sim_executable.resolve(strict=True)
        with tempfile.TemporaryDirectory(prefix=".robot-sensors-", dir=output.parent) as temporary:
            directory = Path(temporary)
            scenario = args.scenario if args.scenario is not None else default_scenario(directory)
            camera = live_camera_path(args.camera, directory)
            publish(args, simulator, scenario, camera, output)
    except KeyboardInterrupt:
        return 130
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Live robot sensors: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
