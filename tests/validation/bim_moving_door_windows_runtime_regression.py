"""Verify that Vulkan RGB-D and LiDAR see the same committed IFC door."""

import argparse
from copy import deepcopy
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from bim_sensor_camera_runtime_regression import Surface, hashes, ray_box, read_exr, write_json
from display_capture_test_support import validation_log_error


NAMESPACE = "rooms"
DOOR_GUID = "0000000000000000000044"
TARGET_GUID = "0000000000000000000127"
DOOR = f"bim/5:rooms/guid/22:{DOOR_GUID}"
TARGET = f"bim/5:rooms/guid/22:{TARGET_GUID}"
START = (-1.4, 0.0, 1.2)
MOUNT_HEIGHT = 0.75
ORIGIN = (-1.4, 0.0, 1.95)
HINGE = (0.0, -0.58, 1.2)
TICK_RATE = 12
LAST_TICK = 12
CAMERA_TICKS = (0, 3, 6, 9, 12)
LIDAR_TICKS = (0, 2, 4, 6, 8, 10, 12)
PAIRED_TICKS = (0, 6, 12)
SUN = (0.6, -0.8, 0.3)
WIDTH, HEIGHT = 65, 49
CX, CY = WIDTH / 2, HEIGHT / 2
FX = FY = 45.0
NEAR, FAR = 0.05, 6.0
INTRINSICS = {"width": WIDTH, "height": HEIGHT, "fx": FX, "fy": FY, "cx": CX, "cy": CY,
              "nearMeters": NEAR, "farMeters": FAR}
DEPTH_TOLERANCE_METERS = 0.001

# These are surveyed boxes in the project-owned inspection-route-rooms IFC.
# STEP coordinates map to REP-103 as (y,-x,z). The partition has a rectangular
# opening. The target and the moving leaf are labelled for both sensors.
DOOR_BOX = Surface("door", "IFCDOOR", (-0.03, -0.58, 1.2), (0.03, 0.58, 3.26), ())
TARGET_BOX = Surface("target", "IFCWALL", (2.45, -0.33, 1.65), (2.68, 0.33, 2.25), ())
STATIC_BOXES = (
    TARGET_BOX,
    Surface("partition", "IFCWALL", (-0.1, -3, 1.2), (0.1, -0.6, 3.6), ()),
    Surface("partition", "IFCWALL", (-0.1, 0.6, 1.2), (0.1, 3, 3.6), ()),
    Surface("partition", "IFCWALL", (-0.1, -0.6, 3.3), (0.1, 0.6, 3.6), ()),
    Surface("floor", "IFCSLAB", (-3, -3, 1), (3, 3, 1.2), ()),
    Surface("upper", "IFCSLAB", (-3, -3, 3.5), (3, 3, 3.7), ()),
)


def fixture(source, destination):
    # IFCSPACE bodies can draw full virtual room volumes. They are semantic
    # volumes rather than physical colliders. Preserve the rooms and their
    # relationships while omitting their Body geometry in this sensor fixture.
    lines = source.read_text(encoding="ascii").splitlines()
    for space in (87, 93, 95):
        indexes = [index for index, line in enumerate(lines) if line.startswith(f"#{space}=IFCSPACE(")]
        index, = indexes
        assert lines[index].count(",#86,") == 1, lines[index]
        lines[index] = lines[index].replace(",#86,", ",$,")
    destination.write_text("\n".join(lines) + "\n", encoding="ascii")


def scenario(moving=True):
    settings = {
        "version": 1, "initialFeet": START, "initialYaw": 0.0, "ticks": LAST_TICK,
        "ticksPerSecond": TICK_RATE, "seed": 104729,
        "lidar": {"scansPerSecondMilliHz": 6000, "firstTick": 0, "azimuthSamples": 1,
                  "azimuthStart": 0, "azimuthSpan": 0, "elevationAngles": [0],
                  "minRangeMeters": NEAR, "maxRangeMeters": FAR, "recordIdealRanges": True,
                  "mount": {"xyz": [0, 0, MOUNT_HEIGHT]}},
    }
    if moving:
        settings["doorMotions"] = [{"entityId": DOOR, "hingeMeters": HINGE,
                                    "keyframes": [{"tick": tick, "yawRadians": angle(tick)}
                                                  for tick in PAIRED_TICKS]}]
    return settings


def angle(tick):
    return -math.pi * tick / (2 * LAST_TICK)


def near(actual, expected, tolerance=1e-8):
    assert math.isclose(actual, expected, abs_tol=tolerance, rel_tol=0), (actual, expected, tolerance)


def near_vector(actual, expected, tolerance=1e-8):
    assert len(actual) == len(expected), (actual, expected)
    for left, right in zip(actual, expected, strict=True):
        near(left, right, tolerance)


def rotate(point, yaw):
    c, s = math.cos(yaw), math.sin(yaw)
    x, y, z = point
    return c * x - s * y, s * x + c * y, z


def authored_origin_from_world(yaw):
    offset = tuple(point - hinge for point, hinge in zip(ORIGIN, HINGE, strict=True))
    return tuple(value + hinge for value, hinge in zip(rotate(offset, -yaw), HINGE, strict=True))


def expected_observation(u, v, yaw):
    ray = (1, (CX - u) / FX, (CY - v) / FY)
    candidates = []
    for surface in STATIC_BOXES + (DOOR_BOX,):
        origin, direction = ((authored_origin_from_world(yaw), rotate(ray, -yaw))
                             if surface is DOOR_BOX else (ORIGIN, ray))
        intersection = ray_box(origin, direction, surface)
        if intersection and NEAR <= intersection[0] <= FAR:
            candidates.append((intersection[0], surface.key))
    depth, label = min(candidates, default=(0.0, None))
    return depth, label if label in ("target", "door") else None


def verify_rigid_transform(actual, yaw):
    translation = tuple(hinge - value for hinge, value in zip(HINGE, rotate(HINGE, yaw), strict=True))
    expected = (*[(*rotate(axis, yaw), 0.0) for axis in ((1, 0, 0), (0, 1, 0), (0, 0, 1))],
                (*translation, 1.0))
    assert len(actual) == 4, actual
    for column, wanted in zip(actual, expected, strict=True):
        near_vector(column, wanted, 2e-6)


def verify_simulation(report, model, moving=True):
    assert (report["schema"], report["version"], report["ticksPerSecond"]) == (
        "container.bim-robotics-simulation", 1, TICK_RATE), report
    assert report["sourceNamespace"] == NAMESPACE, report["sourceNamespace"]
    data = model.read_bytes()
    assert report["sceneSource"]["layers"] == [{"sha256": hashlib.sha256(data).hexdigest(),
                                                 "byteSize": len(data)}], report["sceneSource"]
    if moving:
        descriptor = report["movingBim"]
        assert (descriptor["schema"], descriptor["version"], descriptor["coordinateConvention"],
                descriptor["transformConvention"]) == ("container.bim-moving-geometry", 1, "ROS REP-103",
                                                       "worldFromAuthoredWorld-column-major"), descriptor
        assert descriptor["occurrences"] == [{"entityId": DOOR, "kind": "hinged-door"}], descriptor
    else:
        assert "movingBim" not in report, report
    assert [row["tick"] for row in report["history"]] == list(range(LAST_TICK + 1)), report
    for row in report["history"]:
        near_vector(row["base"]["position"], START, 2e-6)
        near(row["base"]["yaw"], 0)
        near(row["seconds"], row["tick"] / TICK_RATE)
        if moving:
            matrix, = row["movingBim"]
            verify_rigid_transform(matrix, angle(row["tick"]))
        else:
            assert "movingBim" not in row, row

    scans = report["lidar"]["scans"]
    assert tuple(row["tick"] for row in scans) == LIDAR_TICKS, scans
    measurements = {}
    for scan in scans:
        tick = scan["tick"]
        near(scan["seconds"], tick / TICK_RATE)
        near_vector(scan["worldFromSensor"]["xyz"], ORIGIN, 2e-6)
        near_vector(scan["worldFromSensor"]["quaternionXyzw"], (0, 0, 0, 1))
        depth, label = expected_observation(CX, CY, angle(tick) if moving else 0)
        hit, = scan["returns"]
        assert hit["status"] == "valid" and hit["entityId"] == {"door": DOOR, "target": TARGET}[label], (scan, label)
        near(hit["idealRangeMeters"], depth, DEPTH_TOLERANCE_METERS)
        near(hit["rangeMeters"], depth, DEPTH_TOLERANCE_METERS)
        measurements[tick] = {"depthMeters": hit["rangeMeters"], "entityId": hit["entityId"]}
    return measurements


def invoke(command, executable, log, *, timeout=150, env=None, failure=None, check_vulkan=False):
    with log.open("w", encoding="utf-8") as stream:
        run = subprocess.run(command, cwd=executable.parent, stdout=stream, stderr=subprocess.STDOUT,
                             timeout=timeout, env=env, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    contents = log.read_text(encoding="utf-8", errors="replace")
    if check_vulkan:
        assert not validation_log_error(contents), f"Vulkan validation failed in {log}"
    if failure is None:
        assert run.returncode == 0, f"{command[0]} returned {run.returncode}, see {log}"
        if check_vulkan:
            assert 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in contents, log
            assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in contents, log
    else:
        assert run.returncode != 0 and all(token.lower() in contents.lower() for token in failure), (failure, log)


def simulate(sim, model, request, report, *, failure=None):
    invoke([str(sim), str(model), str(report), NAMESPACE, str(request)], sim,
           report.with_suffix(".log"), timeout=90, failure=failure)
    if failure is not None:
        assert not report.exists(), report


def capture(renderer, work, model, cameras, trajectory, directory, *, namespace=NAMESPACE, scale=1, failure=None):
    command = [str(renderer), "--model", str(model), "--import-scale", str(scale), "--hidden", "--no-ui", "--validation",
               "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa", "--no-bloom",
               "--no-ray-query", "--no-ddgi", "--sky", "plain", "--sky-horizon", "0", "0", "0",
               "--environment-intensity", "0", "--bounce-intensity", "0",
               "--directional-intensity", "3", "--directional-direction", *map(str, SUN),
               "--sensor-camera", str(cameras), "--sensor-trajectory", str(trajectory),
               "--sensor-output", str(directory), "--sensor-namespace", namespace]
    invoke(command, renderer, work / f"{directory.name}.log", check_vulkan=True, failure=failure,
           env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(work), VK_LOADER_DEBUG="layer"))
    if failure is not None:
        assert not (directory / "dataset.json").exists(), directory


def verify_frame(directory, index, tick, labels, lidar, expected_pose):
    stem = directory / f"frame-{index:08}"
    meta = json.loads(stem.with_suffix(".json").read_bytes())
    assert (meta["tick"], meta["sampleIndex"]) == (tick, index), stem
    if expected_pose is None:
        assert "bimMovingWorldDeltas" not in meta, meta
    else:
        assert meta["bimMovingWorldDeltas"] == expected_pose, (stem, meta["bimMovingWorldDeltas"], expected_pose)
    near(meta["seconds"], tick / TICK_RATE)
    assert meta["intrinsics"] == INTRINSICS, meta
    for actual, expected in zip(meta["worldFromCamera"], ((0, -1, 0, 0), (0, 0, 1, 0),
                                                         (-1, 0, 0, 0), (*ORIGIN, 1)), strict=True):
        near_vector(actual, expected, 2e-6)
    pixels = read_exr(stem.with_suffix(".exr"), width=WIDTH, height=HEIGHT)
    yaw = angle(tick) if expected_pose is not None else 0
    counts = dict.fromkeys(labels, 0)
    identities = {pair: name for name, pair in labels.items()}
    for row in range(HEIGHT):
        for column in range(WIDTH):
            u, v = column + 0.5, row + 0.5
            expected_depth, expected_kind = expected_observation(u, v, yaw)
            actual_identity = pixels["InstanceID"][row][column], pixels["SemanticID"][row][column]
            depth = pixels["Z"][row][column]
            assert all(math.isfinite(pixels[channel][row][column]) for channel in "RGBZ"), (stem, row, column)
            actual_kind = identities.get(actual_identity)
            # Ignore a sub-pixel neighbourhood of each silhouette. Check
            # interior foreground as well as leaked (or stale) IDs outside it.
            if any(expected_observation(u + x, v + y, yaw)[1] != expected_kind
                   for x, y in ((-0.8, 0), (0.8, 0), (0, -0.8), (0, 0.8))):
                continue
            assert actual_kind == expected_kind, (stem, row, column, expected_kind, actual_identity, depth)
            if expected_kind:
                counts[expected_kind] += 1
                near(depth, expected_depth, DEPTH_TOLERANCE_METERS)
    expected_center_depth, center_kind = expected_observation(CX, CY, yaw)
    center_id = pixels["InstanceID"][HEIGHT // 2][WIDTH // 2], pixels["SemanticID"][HEIGHT // 2][WIDTH // 2]
    center_depth = pixels["Z"][HEIGHT // 2][WIDTH // 2]
    assert center_id == labels[center_kind], (stem, center_id, center_kind)
    near(center_depth, expected_center_depth, DEPTH_TOLERANCE_METERS)
    center_entity = {"door": DOOR, "target": TARGET}[center_kind]
    if lidar is not None:
        assert lidar["entityId"] == center_entity, (stem, lidar, center_kind)
        near(center_depth, lidar["depthMeters"], DEPTH_TOLERANCE_METERS)
    assert counts["door"] > 20, (stem, "moved door disappeared instead of rotating", counts)
    if expected_pose is not None and tick == LAST_TICK:
        assert counts["target"] > 20, (stem, "open door did not reveal the target", counts)
    return {"tick": tick, "centerDepthMeters": center_depth, "centerEntityId": center_entity,
            "sameTickLidar": lidar, "validatedInteriorPixels": counts}


def verify_capture(directory, trajectory, lidar):
    report_bytes = trajectory.read_bytes()
    report = json.loads(report_bytes)
    moving = "movingBim" in report
    dataset = json.loads((directory / "dataset.json").read_bytes())
    assert dataset["frameCount"] == len(CAMERA_TICKS), dataset
    assert dataset["simulationReportSha256"] == hashlib.sha256(report_bytes).hexdigest(), dataset
    if moving:
        assert dataset["bimMovingEntityIds"] == [DOOR], dataset
    else:
        assert "bimMovingEntityIds" not in dataset, dataset
    manifest = json.loads((directory / "labels.json").read_bytes())
    assert manifest["sourceNamespace"] == NAMESPACE, manifest
    rows = {row["entityId"]: row for row in manifest["instances"]}
    labels = {name: (rows[entity]["instanceId"], rows[entity]["semanticId"])
              for name, entity in (("door", DOOR), ("target", TARGET))}
    assert all(instance and semantic for instance, semantic in labels.values()), labels
    frames = [verify_frame(directory, index, tick, labels, lidar.get(tick), report["history"][tick].get("movingBim"))
              for index, tick in enumerate(CAMERA_TICKS)]
    assert tuple(frame["tick"] for frame in frames if frame["sameTickLidar"]) == PAIRED_TICKS, frames
    expected_center = (DOOR, DOOR, TARGET if moving else DOOR)
    assert tuple(frame["centerEntityId"] for frame in frames if frame["sameTickLidar"]) == expected_center, frames
    return frames


def verify_dataset_recording(recorder, work, camera, trajectory, report):
    dataset = work / "combined-recording"
    invoke([str(recorder), "record", str(camera), str(trajectory), str(dataset), "--ticks-per-chunk", "4"],
           recorder, work / "combined-record.log")
    verify_log = work / "combined-verify.log"
    invoke([str(recorder), "verify", str(dataset)], recorder, verify_log)
    manifest = json.loads(verify_log.read_bytes())
    assert manifest["sensors"]["camera"]["bimMovingEntityIds"] == [DOOR], manifest
    replay_log = work / "combined-replay.jsonl"
    invoke([str(recorder), "replay", str(dataset)], recorder, replay_log)
    rows = [json.loads(line) for line in replay_log.read_text(encoding="utf-8").splitlines()]
    assert [row["tick"] for row in rows] == list(range(LAST_TICK + 1)), rows
    assert tuple(row["tick"] for row in rows if row["camera"] and row["lidar"]) == PAIRED_TICKS, rows
    for row in rows:
        tick = row["tick"]
        expected = report["history"][tick]["movingBim"]
        assert row["base"]["movingBim"] == expected, row
        if row["camera"]:
            assert row["camera"]["frame"]["bimMovingWorldDeltas"] == expected, row

    missing_announcement = work / "unannounced-camera-copy"
    shutil.copytree(camera, missing_announcement)
    path = missing_announcement / "dataset.json"
    altered = json.loads(path.read_bytes())
    del altered["bimMovingEntityIds"]
    write_json(path, altered)
    invoke([str(recorder), "record", str(missing_announcement), str(trajectory), str(work / "refused-unannounced")],
           recorder, work / "refused-unannounced.log", failure=("moving",))
    assert not (work / "refused-unannounced" / "dataset.json").exists()

    shifted_pose = work / "shifted-camera-copy"
    shutil.copytree(camera, shifted_pose)
    path = shifted_pose / "frame-00000001.json"
    altered = json.loads(path.read_bytes())
    altered["bimMovingWorldDeltas"] = report["history"][6]["movingBim"]
    write_json(path, altered)
    invoke([str(recorder), "record", str(shifted_pose), str(trajectory), str(work / "refused-shifted")],
           recorder, work / "refused-shifted.log", failure=("moving",))
    assert not (work / "refused-shifted" / "dataset.json").exists()
    return {"recordedTicks": len(rows), "pairedTicks": PAIRED_TICKS, "rejectedTamperedInputs": 2}


def exercise(renderer, sim, model, work, request, cameras, recorder):
    trajectory = work / "moving-report.json"
    simulate(sim, model, request, trajectory)
    report = json.loads(trajectory.read_bytes())
    lidar = verify_simulation(report, model)
    repeated_trajectory = work / "moving-report-repeated.json"
    simulate(sim, model, request, repeated_trajectory)
    assert trajectory.read_bytes() == repeated_trajectory.read_bytes(), "same seeded simulation changed motion or LiDAR"

    output = work / "moving-camera"
    capture(renderer, work, model, cameras, trajectory, output)
    frames = verify_capture(output, trajectory, lidar)
    # Moving the IFC path without changing its bytes must preserve occurrence
    # IDs, committed transforms, replay colour, and capture metadata.
    relocated = work / "relocated-ifc"
    relocated.mkdir()
    copied_model = Path(shutil.copyfile(model, relocated / model.name))
    repeated_capture = work / "repeat-camera"
    capture(renderer, work, copied_model, cameras, repeated_trajectory, repeated_capture)
    assert hashes(output) == hashes(repeated_capture), "moving geometry replay changed camera observations"

    scaled_output = work / "scaled-camera"
    capture(renderer, work, model, cameras, trajectory, scaled_output, scale=2.5)
    scaled = verify_capture(scaled_output, trajectory, lidar)

    dataset = verify_dataset_recording(recorder, work, output, trajectory, report) if recorder else None

    # Retain version 1 pose-only playback exactly when no door motion was recorded.
    static_request = work / "legacy-scenario.json"
    static_trajectory = work / "legacy-report.json"
    write_json(static_request, scenario(moving=False))
    simulate(sim, model, static_request, static_trajectory)
    legacy_lidar = verify_simulation(json.loads(static_trajectory.read_bytes()), model, moving=False)
    static_output = work / "legacy-camera"
    capture(renderer, work, model, cameras, static_trajectory, static_output)
    legacy_frames = verify_capture(static_output, static_trajectory, legacy_lidar)

    different_model = work / "other-revision.ifc"
    different_model.write_bytes(model.read_bytes() + b"\n/* A distinct IFC source revision */\n")
    capture(renderer, work, different_model, cameras, trajectory, work / "refused-model", failure=("fingerprint",))
    capture(renderer, work, model, cameras, trajectory, work / "refused-namespace", namespace="other",
            failure=("namespace",))

    bad_request = work / "non-door-scenario.json"
    invalid = scenario()
    invalid["doorMotions"][0]["entityId"] = TARGET
    write_json(bad_request, invalid)
    simulate(sim, model, bad_request, work / "refused-non-door.json", failure=("door",))

    missing = deepcopy(report)
    del missing["history"][6]["movingBim"]
    invalid_report = work / "missing-state.json"
    write_json(invalid_report, missing)
    capture(renderer, work, model, cameras, invalid_report, work / "refused-state", failure=("requires", "movingBim"))

    nonrigid = deepcopy(report)
    nonrigid["history"][6]["movingBim"][0][0][0] = 2.0
    invalid_report = work / "nonrigid-state.json"
    write_json(invalid_report, nonrigid)
    capture(renderer, work, model, cameras, invalid_report, work / "refused-nonrigid", failure=("rigid",))

    unsupported = deepcopy(report)
    unsupported["movingBim"]["occurrences"][0]["kind"] = "slider"
    invalid_report = work / "unsupported-articulation.json"
    write_json(invalid_report, unsupported)
    capture(renderer, work, model, cameras, invalid_report, work / "refused-articulation", failure=("unsupported",))

    unmapped = deepcopy(report)
    unmapped["movingBim"]["occurrences"][0]["entityId"] = "bim/5:rooms/guid/22:0000000000000000000999"
    invalid_report = work / "unmapped-door.json"
    write_json(invalid_report, unmapped)
    capture(renderer, work, model, cameras, invalid_report, work / "refused-unmapped", failure=("door", "evidence"))

    write_json(work / "results.json", {"pairedTicks": PAIRED_TICKS, "cameraTicks": CAMERA_TICKS,
                                       "lidarTicks": LIDAR_TICKS, "moving": frames, "legacy": legacy_frames,
                                       "scaled": scaled, "dataset": dataset})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--sim", required=True, type=Path)
    parser.add_argument("--dataset", type=Path, help="optionally verify the combined dataset recorder and replay")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--fixtures", type=Path, default=Path(__file__).resolve().parents[1] / "fixtures" / "robotics")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run the moving BIM door capture")
        return 77
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        work = Path(tempfile.mkdtemp(prefix="run-", dir=work))
    print(f"Moving BIM door regression artifacts: {work}", flush=True)
    model = work / "moving-door-rooms.ifc"
    fixture((args.fixtures / "inspection-route-rooms.ifc").resolve(strict=True), model)
    request = work / "moving-scenario.json"
    write_json(request, scenario())
    cameras = work / "camera.json"
    write_json(cameras, {"schema": "container.sensor-camera", "version": 1,
                         "intrinsics": INTRINSICS, "baseFromCamera": {"xyz": [0, 0, MOUNT_HEIGHT]},
                         "timing": {"ticksPerSecond": TICK_RATE, "framesPerSecondMilliHz": 4000,
                                    "firstTick": 0, "lastTick": LAST_TICK}})
    if args.generate_only:
        return 0
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    recorder = args.dataset.resolve(strict=True) if args.dataset else None
    exercise(args.renderer.resolve(strict=True), args.sim.resolve(strict=True), model, work, request, cameras, recorder)
    print(f"PASS moving IFC door, exact camera/LiDAR ticks, source pin, and legacy playback ({work})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
