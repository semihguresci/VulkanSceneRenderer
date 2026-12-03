"""Verify planned and reached inspection coverage in a two-room IFC fixture."""

import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory, mkdtemp


NAMESPACE = "rooms"
DOOR = "0000000000000000000044"
WEST = "0000000000000000000117"
EAST = "0000000000000000000127"
ENCLOSED = "0000000000000000000147"
MISSING = "0000000000000000000999"
START = [-1.4, 0.0, 1.2]
SEED = 104729
HEIGHT = 0.75
COMPLETE = {WEST, EAST}
INTRINSICS = {"width": 65, "height": 49, "fx": 45, "fy": 45, "cx": 32.5, "cy": 24.5,
              "nearMeters": 0.05, "farMeters": 1.75}

# Surveyed box bounds in the fixture's REP-103 frame. IFC stores (-Y, X, Z).
# Splitting the partition around the opening provides a check independent of
# the native triangle accelerator, aperture tessellation and visibility code.
GEOMETRY = [
    ("0000000000000000000017", (-3, -3, 1), (3, 3, 1.2)),
    ("0000000000000000000053", (-3, -3, 3.5), (3, 3, 3.7)),
    ("0000000000000000000027", (-.1, -3, 1.2), (.1, -.6, 3.6)),
    ("0000000000000000000027", (-.1, .6, 1.2), (.1, 3, 3.6)),
    ("0000000000000000000027", (-.1, -.6, 3.3), (.1, .6, 3.6)),
    ("0000000000000000000137", (-2.43, 1.52, 1.25), (-1.83, 2.12, 2.35)),
    (WEST, (-2.60, -.25, 1.65), (-2.35, .25, 2.25)),
    (EAST, (2.45, -.33, 1.65), (2.68, .33, 2.25)),
    (ENCLOSED, (-2.21, 1.73, 1.65), (-2.03, 1.91, 1.95)),
]
DOOR_BOX = (DOOR, (-.03, -.58, 1.2), (.03, .58, 3.26))


def entity(guid):
    return f"bim/{len(NAMESPACE)}:{NAMESPACE}/guid/{len(guid)}:{guid}"


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def run_tool(fleet, *args, expected=0):
    command = [str(fleet), *map(str, args)]
    result = subprocess.run(command, cwd=fleet.parent, capture_output=True, encoding="utf-8",
                            errors="replace", timeout=90)
    assert result.returncode == expected, (command, result.returncode, result.stdout, result.stderr)
    return result


def request(open_door, **overrides):
    return {
        "schema": "container.bim-inspection-request", "version": 1,
        "robotId": "robot/room-inspector", "taskId": "inspect-room-targets",
        "startFeet": START, "startYaw": 0, "robotRadiusMeters": 0.18, "robotHeightMeters": 1.35,
        "map": {"originMeters": [-2.9, -2.9], "width": 29, "height": 29, "resolutionMeters": 0.2},
        "openDoorIds": [entity(DOOR)] if open_door else [],
        "camera": {"heightMeters": HEIGHT, "intrinsics": INTRINSICS},
        "targets": [{"entityId": entity(guid), "weight": 1, "minimumVisibleFraction": 0.10,
                     "minimumPixelsPerMetre": 12} for guid in (WEST, EAST, ENCLOSED, MISSING)],
        "candidateSpacingMeters": 0.4, "maxTravelMeters": 8, "distancePenaltyPerMetre": 0.6,
        "maxStops": 2, "seed": SEED, "ticksPerSecond": 60, "maxTicks": 1800,
        "waypointToleranceMeters": 0.015, "maxLinearMetersPerSecond": 0.7,
        **overrides,
    }


def angle_near(actual, expected, tolerance):
    return abs(math.remainder(actual - expected, 2 * math.pi)) <= tolerance


def compare_plan(plan, mission, open_door):
    expected = {WEST: "planned", EAST: "planned" if open_door else "unreachable",
                ENCLOSED: "occluded", MISSING: "insufficient-evidence"}
    by_id = {row["entityId"]: row for row in plan["targets"]}
    assert set(by_id) == {entity(guid) for guid in expected}, by_id
    for guid, status in expected.items():
        row = by_id[entity(guid)]
        assert row["status"] == status and row["reason"], row

    robot, = mission["robots"]
    assert robot["initialFeet"] == START and robot["seed"] == SEED and robot["alignBeforeMoving"]
    assert robot["waypoints"] == plan["waypoints"]
    headings = robot["waypointHeadings"]
    assert len(headings) == len(robot["waypoints"])
    stops = plan["stops"]
    assert len(stops) == (2 if open_door else 1), stops
    assert set(stops[0]["targetEntityIds"]) == {entity(WEST)}
    assert math.dist(stops[0]["feet"], START) < 1e-5, stops[0]
    assert angle_near(stops[0]["headingRadians"], math.pi, 1e-6), stops[0]
    for stop in stops:
        index = stop["waypointIndex"]
        assert robot["waypoints"][index] == stop["feet"]
        assert headings[index] == stop["headingRadians"]
    assert sum(heading is not None for heading in headings) == len(stops)

    if open_door:
        # The west target is visible from spawn. At the sampled east mounts
        # x <= .4, the nearest east face exceeds the 1.75 m axial range.
        # The next mount along the centerline is x = .8 and can see its front
        # face. That straight through-door leg attains the Euclidean lower
        # bound of 2.2 m and covers both observable targets with two stops.
        assert set(stops[1]["targetEntityIds"]) == {entity(EAST)}
        assert math.dist(stops[1]["feet"], [.8, 0., 1.2]) < 1e-5, stops[1]
        assert math.isclose(plan["travelDistanceMeters"], 2.2, abs_tol=1e-5), plan
        path = [START, *plan["waypoints"]]
        assert all(abs(point[1]) < 1e-5 and abs(point[2] - 1.2) < 1e-5 for point in path), path
        assert math.isclose(sum(math.dist(first, second) for first, second in zip(path, path[1:])),
                            plan["travelDistanceMeters"], abs_tol=1e-5)
    else:
        assert math.isclose(plan["travelDistanceMeters"], 0, abs_tol=1e-5), plan
    return expected


def intersect_box(origin, ray, minimum, maximum):
    front, back = -math.inf, math.inf
    for coordinate, slope, low, high in zip(origin, ray, minimum, maximum, strict=True):
        if abs(slope) < 1e-12:
            if coordinate < low or coordinate > high:
                return None
            continue
        bounds = sorted(((low - coordinate) / slope, (high - coordinate) / slope))
        front = max(front, bounds[0])
        back = min(back, bounds[1])
        if front > back:
            return None
    depth = front if front >= INTRINSICS["nearMeters"] else back
    return depth if INTRINSICS["nearMeters"] <= depth <= INTRINSICS["farMeters"] else None


def capture_file(root, name):
    path = (root / name).resolve(strict=True)
    assert path.is_relative_to(root.resolve()) and path.is_file(), path
    return path


def read_image_planes(directory, capture):
    width, height = INTRINSICS["width"], INTRINSICS["height"]
    pixels = width * height
    ids = struct.unpack(f"<{pixels}I", capture_file(directory, capture["instanceIds"]).read_bytes())
    depth = struct.unpack(f"<{pixels}f", capture_file(directory, capture["depth"]).read_bytes())
    rgb = capture_file(directory, capture["rgb"]).read_bytes()
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    assert rgb.startswith(header) and len(rgb) == len(header) + pixels * 3
    return ids, depth


def camera_columns(capture):
    matrix = capture["worldFromCamera"]
    assert len(matrix) == 16, matrix
    return tuple(matrix[start:start + 4] for start in range(0, 16, 4))


def compare_masks(directory, capture, labels, open_door):
    boxes = GEOMETRY if open_door else [*GEOMETRY, DOOR_BOX]
    ids, depth = read_image_planes(directory, capture)
    right, up, back, origin = camera_columns(capture)
    width = INTRINSICS["width"]
    target_ids = {row["instanceId"] for row in labels if row["entityId"] in {entity(x) for x in COMPLETE}}
    by_guid = {row["entityId"]: row["instanceId"] for row in labels}
    expected_pixels = Counter()
    for index, (actual_id, actual_depth) in enumerate(zip(ids, depth, strict=True)):
        row, column = divmod(index, width)
        x = (column + .5 - INTRINSICS["cx"]) / INTRINSICS["fx"]
        y = (INTRINSICS["cy"] - row - .5) / INTRINSICS["fy"]
        ray = [right[axis] * x + up[axis] * y - back[axis] for axis in range(3)]
        hits = [(hit, guid) for guid, low, high in boxes
                if (hit := intersect_box(origin[:3], ray, low, high)) is not None]
        first = min(hits, default=None)
        expected_id = by_guid.get(entity(first[1]), 0) if first else 0
        if expected_id in target_ids:
            expected_pixels[expected_id] += 1
        if actual_id in target_ids or expected_id in target_ids:
            assert actual_id == expected_id, (index, actual_id, expected_id, capture)
            assert math.isclose(actual_depth, first[0], abs_tol=1e-5), (index, actual_depth, first)
    assert expected_pixels and max(expected_pixels.values()) >= 100, expected_pixels
    return Counter(ids)


def check_run(directory, model, plan, planned_states, open_door):
    report, telemetry = (read_json(directory / name) for name in ("report.json", "telemetry.json"))
    assert report["completed"] and report["sceneSource"] == telemetry["sceneSource"], report
    assert report["sourceNamespace"] == telemetry["sourceNamespace"] == NAMESPACE
    assert report["ticksPerSecond"] == 60 and report["clockId"] == telemetry["clockId"] == "fleet-fixed-step"
    payload = model.read_bytes()
    assert report["sceneSource"]["layers"] == [{"byteSize": len(payload),
                                               "sha256": hashlib.sha256(payload).hexdigest()}]
    robot, = report["robots"]
    assert robot["blockedTicks"] == 0 and robot["completionTick"] == report["ticks"], robot
    inspection = report["inspection"]
    assert inspection["camera"]["heightMeters"] == HEIGHT and inspection["camera"]["intrinsics"] == INTRINSICS
    poses = {row["timestampNanoseconds"]: row["payload"] for row in telemetry["events"]
             if row["entityId"] == robot["robotId"] and row["kind"] == "robot-pose"}
    times = [tick * 1_000_000_000 // 60 for tick in range(report["ticks"] + 1)]
    assert sorted(poses) == times and all("contact" not in pose for pose in poses.values()), robot
    positions = [poses[time]["position"] for time in times]
    actual_distance = sum(math.dist(a[:2], b[:2]) for a, b in zip(positions, positions[1:]))
    assert math.isclose(actual_distance, inspection["achievedTravelDistanceMeters"], abs_tol=1e-7)
    assert math.isclose(inspection["plannedTravelDistanceMeters"], plan["travelDistanceMeters"], abs_tol=1e-7)
    assert abs(actual_distance - plan["travelDistanceMeters"]) <= 2 * report["waypointToleranceMeters"]
    assert all(abs(pos[2] - START[2]) < 0.002 for pos in positions)
    if open_door:
        assert any(abs(pos[0]) < 0.1 and abs(pos[1]) < 0.2 for pos in positions), positions
    else:
        assert all(pos[0] < -1 for pos in positions)

    planned = {entity(guid): status for guid, status in planned_states.items()}
    targets = {row["entityId"]: row for row in inspection["targets"]}
    assert set(targets) == set(planned)
    assert {key: row["plannedStatus"] for key, row in targets.items()} == planned
    expected = {key for key, status in planned.items() if status == "planned"}
    assert {row["entityId"] for row in targets.values() if row["achieved"]} == expected
    assert all(row["reason"] for row in targets.values() if not row["achieved"])

    labels = inspection["instanceLabels"]
    indexes = {row["entityId"]: row["instanceId"] for row in labels}
    assert all(indexes[entity(guid)] > 0 for guid in (WEST, EAST, ENCLOSED))
    assert len(set(indexes.values())) == len(indexes) and entity(MISSING) not in indexes, labels
    arrivals = {row["waypointIndex"]: row for row in robot["arrivals"]}
    captures = inspection["captures"]
    assert len(captures) == len(plan["stops"]), captures
    for capture, stop in zip(captures, plan["stops"], strict=True):
        index = capture["waypointIndex"]
        assert index == stop["waypointIndex"] and index in arrivals
        event = arrivals[index]
        tick = event["tick"]
        assert capture["tick"] == tick > 0 and capture["timeNs"] == times[tick], capture
        pose = poses[times[tick]]
        assert pose["position"] == event["position"] == capture["feet"]
        assert pose["yaw"] == event["yaw"] == capture["headingRadians"]
        assert angle_near(pose["yaw"], stop["headingRadians"], math.pi / 180 + 1e-9)
        yaw = pose["yaw"]
        x, y, z = pose["position"]
        expected_matrix = ((math.sin(yaw), -math.cos(yaw), 0, 0), (0, 0, 1, 0),
                           (-math.cos(yaw), -math.sin(yaw), 0, 0), (x, y, z + HEIGHT, 1))
        for actual, expected_column in zip(camera_columns(capture), expected_matrix, strict=True):
            assert math.dist(actual, expected_column) < 1e-6, capture
        counts = compare_masks(directory, capture, labels, open_door)
        assert counts[indexes[entity(ENCLOSED)]] == 0
        for row in capture["targets"]:
            assert 0.0 <= row["sampledVisibleFraction"] <= 1.0
            expected_pixels = counts[row["instanceId"]] if row["instanceId"] else 0
            assert row["pixelCount"] == expected_pixels, row
            if row["entityId"] in stop["targetEntityIds"]:
                assert row["achieved"] and row["pixelCount"] >= 100, row
    return report


def snapshot(directory):
    return {path.relative_to(directory): path.read_bytes()
            for path in directory.rglob("*") if path.is_file()}


def exercise(fleet, model, work):
    original_model = model.read_bytes()
    for name, open_door in (("open", True), ("closed", False)):
        request_path = work / f"{name}-request.json"
        write_json(request_path, request(open_door))
        output = work / f"{name}-plan"
        run_tool(fleet, "plan-inspection", model, request_path, output, NAMESPACE)
        plan = read_json(output / "plan.json")
        mission_path = output / "mission.json"
        mission = read_json(mission_path)
        expected = compare_plan(plan, mission, open_door)
        run_path = work / f"{name}-run"
        run_tool(fleet, model, mission_path, run_path, NAMESPACE)
        check_run(run_path, model, plan, expected, open_door)
        if open_door:
            repeat = work / "open-repeated"
            run_tool(fleet, model, mission_path, repeat, NAMESPACE)
            check_run(repeat, model, plan, expected, True)
            assert snapshot(run_path) == snapshot(repeat), "Same-seed mission or camera output changed"
            repeated_plan = work / "open-repeated-plan"
            run_tool(fleet, "plan-inspection", model, request_path, repeated_plan, NAMESPACE)
            assert snapshot(output) == snapshot(repeated_plan), "Identical requests produced different plans"

            changed_model = work / "different-revision.ifc"
            changed_model.write_bytes(original_model + b"\n/* Inspection source revision check */\n")
            rejected = work / "revision-rejected"
            result = run_tool(fleet, changed_model, mission_path, rejected, NAMESPACE, expected=1)
            assert "different BIM source revision" in result.stderr and not rejected.exists(), result.stderr

    limited_request = work / "limited-request.json"
    write_json(limited_request, request(True, maxTravelMeters=1.0))
    limited_plan = work / "limited-plan"
    run_tool(fleet, "plan-inspection", model, limited_request, limited_plan, NAMESPACE)
    limited = read_json(limited_plan / "plan.json")
    east, = [item for item in limited["targets"] if item["entityId"] == entity(EAST)]
    assert east["status"] == "budget" and limited["travelDistanceMeters"] <= 1.0, limited
    assert model.read_bytes() == original_model
    print(f"PASS two-room BIM inspection routes, deliberate blind targets, actual-pose ID/depth, and seeded replay ({work})",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fleet", type=Path, required=True)
    parser.add_argument("--fixtures", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path)
    args = parser.parse_args()
    fleet = args.fleet.resolve(strict=True)
    model = (args.fixtures / "inspection-route-rooms.ifc").resolve(strict=True)
    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=True)
        exercise(fleet, model, Path(mkdtemp(prefix="bim-inspection-", dir=args.output_dir.resolve())))
    else:
        with TemporaryDirectory(prefix="bim-inspection-") as work:
            exercise(fleet, model, Path(work))


if __name__ == "__main__":
    main()
