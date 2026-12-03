"""Verify temporal optical flow with calibrated IFC planes and a simulated door."""

import argparse
from collections import Counter
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import tempfile

import bim_moving_door_windows_runtime_regression as door
import bim_sensor_camera_runtime_regression as sensor


VALID, BACKGROUND, OUT_OF_VIEW, OCCLUDED, MISSING_DEPTH, UNRESOLVED, INVALID_SOURCE_DEPTH = range(7)
STATUS_CODES = {"valid": VALID, "background": BACKGROUND, "outOfView": OUT_OF_VIEW,
                "occluded": OCCLUDED, "missingDestinationDepth": MISSING_DEPTH, "unresolved": UNRESOLVED,
                "invalidSourceDepth": INVALID_SOURCE_DEPTH}
FLOW_CHANNELS = {f"{direction}{suffix}": kind for direction in ("Forward", "Backward")
                 for suffix, kind in (("U", 2), ("V", 2), ("Status", 0))}
DEPTH_TOLERANCE_METRES = .001
REPROJECTION_TOLERANCE_PIXELS = .003
CONSISTENCY_TOLERANCE_PIXELS = .02
AXES = ((0, -1, 0, 0), (0, 0, 1, 0), (-1, 0, 0, 0))
PLANAR_INTRINSICS = {"width": 49, "height": 59, "fx": 72., "fy": 64., "cx": 24.5, "cy": 29.5,
                     "nearMeters": .05, "farMeters": 6.}
PLANAR_TICKS = (0, 3, 5)


def read_json(path):
    return json.loads(path.read_bytes())


def distance(u, v):
    return math.hypot(u[0] - v[0], u[1] - v[1])


def planar_eye(tick):
    # At axial depth 2 m these displacements are exactly four image pixels
    # right and three down. The projection axes differ from the REP-103 axes.
    return (0., 0., 0.) if tick <= PLANAR_TICKS[1] else (0., 1 / 9, 3 / 32)


def make_spec(path, intrinsics, rate, last_tick, **options):
    spec = {"schema": "container.sensor-camera", "version": 1, "intrinsics": intrinsics,
            "timing": {"ticksPerSecond": door.TICK_RATE, "framesPerSecondMilliHz": rate,
                       "firstTick": 0, "lastTick": last_tick},
            **options, "opticalFlow": True}
    sensor.write_json(path, spec)
    return spec


def write_inputs(work, fixtures):
    planar_model = work / "planar.ifc"
    sensor.fixture(planar_model)
    camera_path = work / "planar-trajectory.json"
    history = [{"tick": tick, "seconds": tick / door.TICK_RATE,
                "base": {"position": planar_eye(tick), "yaw": 0.}}
               for tick in range(PLANAR_TICKS[-1] + 1)]
    sensor.write_json(camera_path, {"schema": "container.bim-robotics-simulation", "version": 1,
                                    "coordinateConvention": "ROS REP-103", "ticksPerSecond": door.TICK_RATE,
                                    "history": history})
    planar_camera = make_spec(work / "planar-camera.json", PLANAR_INTRINSICS, 5000, PLANAR_TICKS[-1])
    sensor.write_json(work / "stereo-camera.json",
                      {**planar_camera, "stereo": {"baselineMeters": .125, "rightCx": 23.75}})
    sensor.write_json(work / "dropout-camera.json",
                      {**planar_camera, "depthNoise": {"dropoutProbability": 1.}})
    del planar_camera["opticalFlow"]
    sensor.write_json(work / "legacy-camera.json", planar_camera)

    model = work / "moving-door-rooms.ifc"
    door.fixture((fixtures / "inspection-route-rooms.ifc").resolve(strict=True), model)
    sensor.write_json(work / "moving-scenario.json", door.scenario())
    make_spec(work / "moving-camera.json", door.INTRINSICS, 4000, door.LAST_TICK,
              baseFromCamera={"xyz": [0, 0, door.MOUNT_HEIGHT]})


@dataclass(frozen=True)
class Frame:
    tick: int
    eye: tuple
    metadata: dict
    surfaces: dict


def read_frame(directory, index, tick, eye, intrinsics):
    stem = directory / f"frame-{index:08}"
    meta = read_json(stem.with_suffix(".json"))
    assert (meta["tick"], meta["sampleIndex"], meta["intrinsics"]) == (tick, index, intrinsics), meta
    door.near(meta["seconds"], tick / door.TICK_RATE)
    for column, wanted in zip(meta["worldFromCamera"], (*AXES, (*eye, 1)), strict=True):
        door.near_vector(column, wanted, 2e-6)
    pixels = sensor.read_exr(stem.with_suffix(".exr"), width=intrinsics["width"], height=intrinsics["height"])
    return Frame(tick, eye, meta, pixels)


def label_ids(directory, identities, key):
    manifest = read_json(directory / "labels.json")
    by_id = {row[key]: row["instanceId"] for row in manifest["instances"]}
    labels = {name: by_id[identity] for name, identity in identities.items()}
    assert len(set(labels.values())) == len(labels) and all(labels.values()), labels
    return labels


def ray(u, v, intrinsics):
    return (1., (intrinsics["cx"] - u) / intrinsics["fx"], (intrinsics["cy"] - v) / intrinsics["fy"])


def hinge_transform(point, yaw):
    return tuple(origin + value for origin, value in zip(
        door.HINGE, door.rotate(tuple(x - y for x, y in zip(point, door.HINGE, strict=True)), yaw), strict=True))


def project(u, v, depth, source, target, intrinsics, moving):
    world = tuple(a + depth * b for a, b in zip(source.eye, ray(u, v, intrinsics), strict=True))
    if moving:
        world = hinge_transform(world, door.angle(target.tick) - door.angle(source.tick))
    x, y, z = (value - origin for value, origin in zip(world, target.eye, strict=True))
    if not intrinsics["nearMeters"] <= x <= intrinsics["farMeters"]:
        return math.inf, math.inf, x
    return intrinsics["cx"] - intrinsics["fx"] * y / x, intrinsics["cy"] - intrinsics["fy"] * z / x, x


def trace(u, v, frame, intrinsics, boxes):
    direction = ray(u, v, intrinsics)
    visible = []
    for box in boxes:
        origin = frame.eye
        local_ray = direction
        if box is door.DOOR_BOX:
            yaw = -door.angle(frame.tick)
            origin = hinge_transform(origin, yaw)
            local_ray = door.rotate(direction, yaw)
        hit = sensor.ray_box(origin, local_ray, box)
        if hit and intrinsics["nearMeters"] <= hit[0] <= intrinsics["farMeters"]:
            visible.append((hit[0], box.key, hit[1]))
    return min(visible, default=(0., None, False))


def stable_surface(u, v, frame, reference, intrinsics, boxes):
    for dv in (-1.05, 0., 1.05):
        for du in (-1.05, 0., 1.05):
            other = trace(u + du, v + dv, frame, intrinsics, boxes)
            if reference[1:] != other[1:] or abs(reference[0] - other[0]) > .025 * reference[0]:
                return False
    return True


def inverse_at(x, y, instance, frame, images, direction, width, height):
    # Only use a complete interpolation footprint with a single foreground
    # identity. A silhouette or an occlusion must never lend flow to its neighbour.
    column, row = math.floor(x - .5), math.floor(y - .5)
    fx, fy = x - column - .5, y - row - .5
    result = [0., 0.]
    for ix, iy, weight in ((column, row, (1 - fx) * (1 - fy)), (column + 1, row, fx * (1 - fy)),
                           (column, row + 1, (1 - fx) * fy), (column + 1, row + 1, fx * fy)):
        if weight < 1e-8:
            continue
        if not (0 <= ix < width and 0 <= iy < height):
            return None
        if (frame.surfaces["InstanceID"][iy][ix] != instance
                or images[direction + "Status"][iy][ix] != VALID):
            return None
        for component, channel in enumerate(("U", "V")):
            result[component] += weight * images[direction + channel][iy][ix]
    return result


def verify_direction(source, target, images, direction, intrinsics, boxes, labels):
    width, height = intrinsics["width"], intrinsics["height"]
    opposite = "Backward" if direction == "Forward" else "Forward"
    same_camera = source.metadata["worldFromCamera"] == target.metadata["worldFromCamera"]
    counts = Counter()
    max_reprojection = max_consistency = 0.
    for row in range(height):
        for column in range(width):
            u, v = column + .5, row + .5
            x_flow, y_flow, status = (images[direction + name][row][column] for name in ("U", "V", "Status"))
            z = source.surfaces["Z"][row][column]
            identity = source.surfaces["InstanceID"][row][column]
            location = (source.tick, target.tick, direction, row, column)
            assert VALID <= status <= INVALID_SOURCE_DEPTH, (location, status)
            assert identity != labels.get("glass"), (location, "blended glass entered the flow surface")
            if status == VALID:
                assert identity and z > 0 and math.isfinite(x_flow) and math.isfinite(y_flow), location
                x, y, _ = project(u, v, z, source, target, intrinsics, identity == labels.get("door"))
                error = distance((u + x_flow, v + y_flow), (x, y))
                assert error < REPROJECTION_TOLERANCE_PIXELS, (location, "reprojection", error)
                assert 0 <= x < width and 0 <= y < height, (location, x, y)
                assert target.surfaces["InstanceID"][int(y)][int(x)] == identity, (location, x, y, identity)
                max_reprojection = max(max_reprojection, error)
                counts["validReprojection"] += 1
            else:
                assert math.isnan(x_flow) and math.isnan(y_flow), (location, status, x_flow, y_flow)
            if not z:
                assert not identity and status == BACKGROUND, (location, identity, status)
                counts["background"] += 1
                continue

            expected = trace(u, v, source, intrinsics, boxes)
            depth, name, _ = expected
            if name not in labels or not stable_surface(u, v, source, expected, intrinsics, boxes):
                continue
            assert identity == labels[name], (location, name, identity)
            door.near(z, depth, DEPTH_TOLERANCE_METRES)
            x, y, expected_z = project(u, v, depth, source, target, intrinsics, name == "door")
            if not (0 <= x < width and 0 <= y < height):
                if min(abs(x), abs(x - width), abs(y), abs(y - height)) > .08:
                    assert status == OUT_OF_VIEW, (location, name, status, x, y)
                    counts["outOfView"] += 1
                continue
            observed = trace(x, y, target, intrinsics, boxes)
            if not stable_surface(x, y, target, observed, intrinsics, boxes):
                continue
            if 0 < observed[0] < expected_z - .025:
                assert status == OCCLUDED, (location, name, status, expected_z, observed)
                counts[name + "Occluded"] += 1
            elif observed[1] == name and abs(observed[0] - expected_z) < 1e-6:
                assert status == VALID, (location, name, status, x, y, expected_z, observed)
                error = distance((u + x_flow, v + y_flow), (x, y))
                assert error < REPROJECTION_TOLERANCE_PIXELS, (location, "geometry reprojection", error)
                counts[name + "Visible"] += 1
                # The physics-backed camera can drift slightly even when the
                # authored base position is constant.
                if name in ("rear", "wall", "target") and same_camera:
                    assert (x_flow, y_flow) == (0., 0.), (location, x_flow, y_flow)
                    counts["validZero"] += 1
                if name == "wall" and source.eye != target.eye:
                    sign = 1 if direction == "Forward" else -1
                    assert distance((x_flow, y_flow), (sign * 4., sign * 3.)) < REPROJECTION_TOLERANCE_PIXELS
                    counts["translatedPlane"] += 1
                backward = inverse_at(u + x_flow, v + y_flow, identity, target, images, opposite, width, height)
                if backward is not None:
                    error = math.hypot(x_flow + backward[0], y_flow + backward[1])
                    assert error < CONSISTENCY_TOLERANCE_PIXELS, (location, "cycle consistency", error)
                    max_consistency = max(max_consistency, error)
                    counts[name + "Consistent"] += 1
    assert counts["validReprojection"] > 100, (direction, source.tick, counts)
    return {"counts": dict(counts), "maxReprojectionErrorPixels": max_reprojection,
            "maxForwardBackwardErrorPixels": max_consistency}


def verify_dataset(directory, intrinsics, ticks, eyes, boxes, labels, expected_revision, *, eye=None):
    manifest = read_json(directory / "dataset.json")
    schema = "container.stereo-camera-dataset" if eye else "container.sensor-camera-dataset"
    assert (manifest["schema"], manifest["version"], manifest["frameCount"]) == (
        schema, 1, len(ticks)), manifest
    if expected_revision:
        assert manifest["build"]["revision"] == expected_revision, manifest
    flow = manifest["opticalFlow"]
    assert (flow["version"], flow["pairCount"], flow["statusCodes"], flow["displacementConvention"]) == (
        1, len(ticks) - 1, STATUS_CODES, "destination-minus-source-pixels"), flow
    pattern = flow[eye] if eye else flow
    relative = f"flow/{eye}" if eye else "flow"
    assert (pattern["pairImagePattern"], pattern["pairMetadataPattern"]) == (
        f"{relative}/flow-%08d.exr", f"{relative}/flow-%08d.json"), flow
    folder = directory / eye if eye else directory
    frames = [read_frame(folder, index, tick, position, intrinsics)
              for index, (tick, position) in enumerate(zip(ticks, eyes, strict=True))]
    assert len(flow["pairs"]) == len(frames) - 1, flow
    verified = []
    expected_files = set()
    for index, (source, target) in enumerate(zip(frames[:-1], frames[1:], strict=True)):
        row = flow["pairs"][index]
        stem = directory / relative / f"flow-{index:08}"
        path = stem.with_suffix(".json")
        meta = read_json(path)
        assert (meta["schema"], meta["version"], meta["intrinsics"]) == ("container.optical-flow-pair", 1, intrinsics), meta
        assert (meta["imageOrigin"], meta["pixelCenters"]) == ("top-left", "i+0.5,j+0.5"), meta
        assert row["pairIndex"] == meta["pairIndex"] == index, (row, meta)
        assert row["deltaTicks"] == meta["deltaTicks"] == target.tick - source.tick > 1, row
        door.near(meta["deltaSeconds"], (target.tick - source.tick) / door.TICK_RATE)
        for field, frame in (("from", source), ("to", target)):
            timing = {key: frame.metadata[key] for key in ("sampleIndex", "tick", "seconds")}
            assert row[field] == timing, row
            assert all(meta[field][key] == value for key, value in timing.items()), meta
            assert meta[field]["worldFromCamera"] == frame.metadata["worldFromCamera"], meta
        image = stem.with_suffix(".exr")
        planes = sensor.read_exr(image, expected_channels=FLOW_CHANNELS,
                                 width=intrinsics["width"], height=intrinsics["height"])
        directions = {"forward": verify_direction(source, target, planes, "Forward", intrinsics, boxes, labels),
                      "backward": verify_direction(target, source, planes, "Backward", intrinsics, boxes, labels)}
        verified.append({"fromTick": source.tick, "toTick": target.tick, **directions})
        expected_files.update((image.name, path.name))
    assert {path.name for path in (directory / relative).iterdir()} == expected_files
    return manifest["build"], verified


def exercise(renderer, sim, work, expected_revision):
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    planar, legacy = work / "planar", work / "legacy"
    trajectory = work / "planar-trajectory.json"
    model = work / "planar.ifc"
    for camera, output in (("planar-camera.json", planar), ("legacy-camera.json", legacy)):
        sensor.capture(renderer, work, model, work / camera, output, trajectory=trajectory,
                       log_name=f"{output.name}.log")
    baseline = sensor.hashes(legacy)
    with_flow = sensor.hashes(planar)
    assert with_flow.keys() == baseline.keys()
    assert all(with_flow[name] == sha for name, sha in baseline.items() if name != "dataset.json")
    assert not (legacy / "flow").exists() and "opticalFlow" not in read_json(legacy / "dataset.json")
    labels = label_ids(planar, {name: sensor.IDS[name] for name in ("wall", "rear", "glass")}, "guid")
    positions = tuple(map(planar_eye, PLANAR_TICKS))
    boxes = (sensor.WALL, sensor.REAR)
    build, planar_pairs = verify_dataset(planar, PLANAR_INTRINSICS, PLANAR_TICKS, positions, boxes, labels,
                                         expected_revision)
    for direction in ("forward", "backward"):
        assert planar_pairs[0][direction]["counts"]["validZero"] > 100, planar_pairs[0]
        translated = planar_pairs[1][direction]["counts"]
        assert translated["translatedPlane"] > 60 and translated["wallConsistent"] > 60, translated
    assert sum(planar_pairs[1][way]["counts"].get("outOfView", 0) for way in ("forward", "backward")) > 10

    stereo = work / "stereo"
    sensor.capture(renderer, work, model, work / "stereo-camera.json", stereo, trajectory=trajectory,
                   log_name="stereo.log")
    assert (stereo / "labels.json").read_bytes() == (planar / "labels.json").read_bytes()
    assert sensor.hashes(stereo / "left") == {name: digest for name, digest in with_flow.items()
                                             if name.startswith("frame-")}
    assert sensor.hashes(stereo / "flow" / "left") == sensor.hashes(planar / "flow")
    right_positions = tuple((x, y - .125, z) for x, y, z in positions)
    stereo_build, right_pairs = verify_dataset(stereo, {**PLANAR_INTRINSICS, "cx": 23.75}, PLANAR_TICKS,
                                               right_positions, boxes, labels, expected_revision, eye="right")
    assert stereo_build == build
    stereo_flow = read_json(stereo / "dataset.json")["opticalFlow"]
    assert stereo_flow["left"] == {"pairImagePattern": "flow/left/flow-%08d.exr",
                                    "pairMetadataPattern": "flow/left/flow-%08d.json"}, stereo_flow
    assert all((stereo / f"pair-{index:08}.exr").is_file() for index in range(len(PLANAR_TICKS)))
    for direction in ("forward", "backward"):
        assert right_pairs[0][direction]["counts"]["validZero"] > 100, right_pairs[0]
        assert right_pairs[1][direction]["counts"]["translatedPlane"] > 60, right_pairs[1]

    dropout = work / "dropout"
    sensor.capture(renderer, work, model, work / "dropout-camera.json", dropout, trajectory=trajectory,
                   log_name="dropout.log")
    assert sensor.hashes(dropout / "flow") == sensor.hashes(planar / "flow")
    example = sensor.read_exr(dropout / "frame-00000001.exr", include_ground_truth=True,
                              width=PLANAR_INTRINSICS["width"], height=PLANAR_INTRINSICS["height"])
    assert all(not depth for row in example["Z"] for depth in row)
    assert any(depth > 0 for row in example["GroundTruthZ"] for depth in row)

    model, report = work / "moving-door-rooms.ifc", work / "moving-report.json"
    door.simulate(sim, model, work / "moving-scenario.json", report)
    door.verify_simulation(read_json(report), model)
    moving = work / "moving"
    door.capture(renderer, work, model, work / "moving-camera.json", report, moving)
    labels = label_ids(moving, {"door": door.DOOR, "target": door.TARGET}, "entityId")
    moving_build, moving_pairs = verify_dataset(moving, door.INTRINSICS, door.CAMERA_TICKS,
                                                 (door.ORIGIN,) * len(door.CAMERA_TICKS),
                                                 door.STATIC_BOXES + (door.DOOR_BOX,), labels, expected_revision)
    assert moving_build == build
    moving_counts = Counter()
    for pair in moving_pairs:
        for side in ("forward", "backward"):
            moving_counts.update(pair[side]["counts"])
    assert moving_counts["doorConsistent"] > 80 and moving_counts["targetOccluded"] >= 10, moving_counts
    assert moving_counts["targetConsistent"] > 20, moving_counts
    sensor.write_json(work / "results.json", {"build": build, "planar": planar_pairs, "movingDoor": moving_pairs,
                                             "stereoRight": right_pairs, "stereoLeftMatchesMono": True,
                                             "depthDropoutFlowByteIdentical": True,
                                             "legacyRgbdByteIdentical": True})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--sim", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--fixtures", type=Path, default=Path(__file__).resolve().parents[1] / "fixtures" / "robotics")
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--expected-revision", help="require the captured renderer's exact Git revision")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run the optical-flow capture")
        return 77
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        work = Path(tempfile.mkdtemp(prefix="run-", dir=work))
    print(f"BIM optical-flow regression artifacts: {work}", flush=True)
    write_inputs(work, args.fixtures)
    if not args.generate_only:
        exercise(args.renderer.resolve(strict=True), args.sim.resolve(strict=True), work, args.expected_revision)
        print(f"PASS static, translated, and rotating-door flow with visibility and inverse checks ({work})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
