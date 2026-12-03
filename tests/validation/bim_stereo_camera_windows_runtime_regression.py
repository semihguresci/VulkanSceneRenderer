"""Verify calibrated stereo disparity and visibility against metric IFC geometry."""

import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import tempfile

from bim_sensor_camera_runtime_regression import (
    IDS, NAMESPACE, REAR, WALL, capture, fixture, hashes, ray_box, read_exr, write_json,
)


WIDTH, HEIGHT = 49, 59
FX, FY, CX, CY = 72.0, 64.0, 24.5, 29.5
BASELINE = 1.0 / 3.0
NEAR, FAR = 0.1, 6.0
INTRINSICS = {"width": WIDTH, "height": HEIGHT, "fx": FX, "fy": FY, "cx": CX, "cy": CY,
              "nearMeters": NEAR, "farMeters": FAR}
TICK_RATE = 12
TICKS = (0, 3, 6)
DEPTH_TOLERANCE = 0.001
DISPARITY_TOLERANCE = 0.002
VALID, INVALID_SOURCE, OUT_OF_IMAGE, OCCLUDED, INVALID_TARGET, UNRESOLVED = range(6)
PAIR_CHANNELS = {"LeftDisparity": 2, "LeftStatus": 0, "RightDisparity": 2, "RightStatus": 0}
EYES = ("left", "right")


def base_pose(tick):
    return (0.015 * tick, 0.25 + 0.005 * tick, 0.003 * tick), 0.004 * tick


def camera_pose(tick, eye):
    (x, y, z), yaw = base_pose(tick)
    sine, cosine = math.sin(yaw), math.cos(yaw)
    offset = BASELINE if eye == "right" else 0
    return ((sine, -cosine, 0, 0), (0, 0, 1, 0), (-cosine, -sine, 0, 0),
            (x + offset * sine, y - offset * cosine, z, 1))


def write_inputs(work):
    model = work / "stereo-golden.ifc"
    fixture(model)
    trajectory = work / "trajectory.json"
    history = []
    for tick in range(TICKS[-1] + 1):
        position, yaw = base_pose(tick)
        history.append({"tick": tick, "seconds": tick / TICK_RATE,
                        "base": {"position": position, "yaw": yaw}})
    write_json(trajectory, {"schema": "container.bim-robotics-simulation", "version": 1,
                            "coordinateConvention": "ROS REP-103",
                            "ticksPerSecond": TICK_RATE, "history": history})
    mono = {"schema": "container.sensor-camera", "version": 1, "intrinsics": INTRINSICS,
            "timing": {"ticksPerSecond": TICK_RATE, "framesPerSecondMilliHz": 4000,
                       "firstTick": TICKS[0], "lastTick": TICKS[-1]}}
    stereo_spec = work / "stereo.json"
    write_json(stereo_spec, {**mono, "stereo": {"baselineMeters": BASELINE}})
    mono_spec = work / "mono.json"
    write_json(mono_spec, mono)
    zero_cx = CX + FX * BASELINE / REAR.lower[0]
    zero_spec = work / "zero-disparity.json"
    write_json(zero_spec, {**mono, "timing": {**mono["timing"], "lastTick": 0},
                          "stereo": {"baselineMeters": BASELINE, "rightCx": zero_cx}})
    return model, trajectory, stereo_spec, mono_spec, zero_spec, zero_cx


def read_json(path):
    return json.loads(path.read_bytes())


def approximately(actual, expected, tolerance=1e-9):
    assert math.isclose(actual, expected, rel_tol=0, abs_tol=tolerance), (actual, expected)


def check_matrix(actual, expected):
    assert len(actual) == len(expected) == 4, actual
    for actual_column, expected_column in zip(actual, expected, strict=True):
        assert len(actual_column) == len(expected_column) == 4, actual
        for value, reference in zip(actual_column, expected_column, strict=True):
            approximately(value, reference)


def dot(lhs, rhs):
    return sum(a * b for a, b in zip(lhs, rhs, strict=True))


def pixel_ray(u, v, pose, cx):
    right, up, back, origin = pose
    return origin[:3], tuple(-back[i] + (u - cx) * right[i] / FX + (CY - v) * up[i] / FY
                             for i in range(3))


def trace(u, v, pose, cx):
    origin, ray = pixel_ray(u, v, pose, cx)
    intersections = []
    for surface in (REAR, WALL):
        hit = ray_box(origin, ray, surface)
        if hit and NEAR <= hit[0] <= FAR:
            intersections.append((hit[0], surface.key, hit[1]))
    return min(intersections, default=(0.0, None, False))


def stable_hit(u, v, pose, cx, observation):
    # Leave the physical silhouette and its sampled neighbours to the
    # renderer's discrete coverage convention.
    return all(trace(u + du, v + dv, pose, cx)[1:] == observation[1:]
               for du, dv in ((-1.05, 0), (1.05, 0), (0, -.85), (0, .85)))


def reproject(u, v, depth, source_pose, target_pose, source_cx, target_cx):
    origin, ray = pixel_ray(u, v, source_pose, source_cx)
    target_right, target_up, target_back, target_origin = target_pose
    delta = tuple(origin[i] + depth * ray[i] - target_origin[i] for i in range(3))
    target_z = -dot(delta, target_back[:3])
    return (target_cx + FX * dot(delta, target_right[:3]) / target_z,
            CY - FY * dot(delta, target_up[:3]) / target_z, target_z)


def read_eye(directory, sample, tick, intrinsics, pose):
    stem = directory / f"frame-{sample:08}"
    meta = read_json(stem.with_suffix(".json"))
    assert (meta["schema"], meta["version"]) == ("container.sensor-camera-frame", 1), meta
    assert (meta["sampleIndex"], meta["tick"]) == (sample, tick), meta
    approximately(meta["seconds"], tick / TICK_RATE)
    assert meta["intrinsics"] == intrinsics, meta
    check_matrix(meta["worldFromCamera"], pose)
    return read_exr(stem.with_suffix(".exr"), width=WIDTH, height=HEIGHT)


def verify_eye(eye, tick, eyes, statuses, disparities, poses, principal_points, label_ids):
    source, target = EYES.index(eye), 1 - EYES.index(eye)
    cx, target_cx = principal_points[source], principal_points[target]
    pose, target_pose = poses[source], poses[target]
    rgbd = eyes[source]
    counts = Counter()
    for row in range(HEIGHT):
        for column in range(WIDTH):
            status, disparity = statuses[row][column], disparities[row][column]
            depth = rgbd["Z"][row][column]
            assert status in (VALID, INVALID_SOURCE, OUT_OF_IMAGE, OCCLUDED, INVALID_TARGET, UNRESOLVED), status
            assert math.isfinite(disparity) if status == VALID else math.isnan(disparity), (status, disparity)
            u, v = column + .5, row + .5
            if status == VALID:
                # Check every valid result against its measured source depth,
                # independently of the ideal classification near silhouettes.
                assert NEAR <= depth <= FAR, (eye, tick, column, row, depth)
                u_other, v_other, z_other = reproject(u, v, depth, pose, target_pose, cx, target_cx)
                approximately(disparity, u - u_other, DISPARITY_TOLERANCE)
                approximately(v_other, v)
                approximately(z_other, depth)
                assert 0 <= u_other < WIDTH and 0 <= v_other < HEIGHT, (eye, tick, u_other, v_other)

            observation = trace(u, v, pose, cx)
            if not stable_hit(u, v, pose, cx, observation):
                continue
            expected_depth, surface, is_front = observation
            location = (eye, tick, column, row, surface)
            assert rgbd["InstanceID"][row][column] == label_ids.get(surface, 0), location
            assert math.isclose(depth, expected_depth, rel_tol=0, abs_tol=DEPTH_TOLERANCE), (location, depth, expected_depth)
            if surface is None:
                assert status == INVALID_SOURCE, (location, status)
                counts["invalidSource"] += 1
                continue

            u_other, v_other, z_other = reproject(u, v, expected_depth, pose, target_pose, cx, target_cx)
            # A calibrated coordinate within a tenth of a pixel of the
            # boundary can round across it when using the measured depth.
            if min(abs(u_other), abs(u_other - WIDTH)) < .1:
                continue
            if not 0 <= u_other < WIDTH:
                assert status == OUT_OF_IMAGE, (location, status, u_other)
                counts["outOfImage"] += 1
                continue
            # At the outer half pixel, a second depth sample is unavailable
            # for subpixel reconstruction on a slanted surface.
            if not .5 <= u_other <= WIDTH - .5:
                continue
            other_hit = trace(u_other, v_other, target_pose, target_cx)
            if not stable_hit(u_other, v_other, target_pose, target_cx, other_hit):
                continue
            if other_hit[0] and other_hit[0] < z_other - .03:
                assert status == OCCLUDED, (location, status, other_hit)
                counts["occluded"] += 1
            elif other_hit[1] == surface and is_front and other_hit[2]:
                assert status == VALID, (location, status, other_hit)
                approximately(disparity, u - u_other, DISPARITY_TOLERANCE)
                counts[surface] += 1
                if tick == 0:
                    bias = cx - target_cx
                    signed_baseline = BASELINE if eye == "left" else -BASELINE
                    expected = bias + FX * signed_baseline / expected_depth
                    approximately(disparity, expected, DISPARITY_TOLERANCE)
                    if abs(expected) < 1e-9:
                        counts["validZero"] += 1
    assert counts["wall"] >= 100 and counts["rear"] >= 30, (eye, tick, counts)
    assert counts["invalidSource"] >= 100, (eye, tick, counts)
    if tick == 0 and principal_points[0] == principal_points[1]:
        assert counts["occluded"] >= 30 and counts["outOfImage"] >= 30, (eye, counts)
    return dict(counts)


def verify_dataset(directory, trajectory, ticks=TICKS, right_cx=CX, expected_revision=None):
    manifest = read_json(directory / "dataset.json")
    assert (manifest["schema"], manifest["version"], manifest["frameCount"]) == (
        "container.stereo-camera-dataset", 1, len(ticks)), manifest
    assert manifest["labels"] == "labels.json", manifest
    assert manifest["sourceKind"] == "bim", manifest
    assert manifest["timing"] == {"ticksPerSecond": TICK_RATE, "framesPerSecondMilliHz": 4000,
                                    "firstTick": ticks[0], "lastCapturedTick": ticks[-1]}, manifest
    assert (manifest["pixelOrigin"], manifest["pixelCenters"], manifest["worldFrame"], manifest["matrixLayout"]) == (
        "top-left", "i+0.5,j+0.5", "REP-103 metres", "column-major"), manifest
    assert manifest["cameraAxes"] == "+X right, +Y up, -Z forward", manifest
    assert manifest["statusCodes"] == {"valid": VALID, "invalidSourceDepth": INVALID_SOURCE,
                                        "outOfImage": OUT_OF_IMAGE, "occluded": OCCLUDED,
                                        "invalidTargetDepth": INVALID_TARGET, "unresolved": UNRESOLVED}, manifest
    assert manifest["disparityConvention"] == "source-minus-target-pixels", manifest
    assert (manifest["pairImagePattern"], manifest["pairMetadataPattern"]) == (
        "pair-%08d.exr", "pair-%08d.json"), manifest
    assert manifest["simulationReportSha256"] == hashlib.sha256(trajectory.read_bytes()).hexdigest(), manifest
    if expected_revision:
        assert manifest["build"]["revision"] == expected_revision, manifest["build"]
    approximately(manifest["baselineMeters"], BASELINE)
    check_matrix(manifest["leftFromRight"], ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (BASELINE, 0, 0, 1)))
    right_intrinsics = {**INTRINSICS, "cx": right_cx}
    for eye, intrinsics in zip(EYES, (INTRINSICS, right_intrinsics), strict=True):
        desc = manifest[eye]
        assert desc["intrinsics"] == intrinsics, desc
        assert (desc["frameImagePattern"], desc["frameMetadataPattern"]) == (
            f"{eye}/frame-%08d.exr", f"{eye}/frame-%08d.json"), desc
    labels = read_json(directory / "labels.json")
    assert labels["sourceNamespace"] == NAMESPACE, labels
    by_guid = {row["guid"]: row["instanceId"] for row in labels["instances"]}
    label_ids = {name: by_guid[IDS[name]] for name in ("wall", "rear")}
    assert len(set(label_ids.values())) == 2 and min(label_ids.values()) > 0, labels

    frames = []
    expected_files = {"dataset.json", "labels.json"}
    for index, tick in enumerate(ticks):
        stem = directory / f"pair-{index:08}"
        meta = read_json(stem.with_suffix(".json"))
        assert (meta["schema"], meta["version"], meta["tick"], meta["sampleIndex"]) == (
            "container.stereo-camera-frame", 1, tick, index), meta
        assert (meta["width"], meta["height"]) == (WIDTH, HEIGHT), meta
        approximately(meta["seconds"], tick / TICK_RATE)
        poses = tuple(camera_pose(tick, eye) for eye in EYES)
        eyes = tuple(read_eye(directory / eye, index, tick, intrinsics, pose)
                     for eye, intrinsics, pose in zip(EYES, (INTRINSICS, right_intrinsics), poses, strict=True))
        pair = read_exr(stem.with_suffix(".exr"), expected_channels=PAIR_CHANNELS, width=WIDTH, height=HEIGHT)
        checked = {}
        for eye, pose in zip(EYES, poses, strict=True):
            check_matrix(meta[f"{eye}WorldFromCamera"], pose)
            checked[eye] = verify_eye(eye, tick, eyes, pair[f"{eye.title()}Status"], pair[f"{eye.title()}Disparity"],
                                      poses, (CX, right_cx), label_ids)
        frames.append({"tick": tick, "checkedPixels": checked})
        for extension in ("exr", "json"):
            expected_files.add(f"pair-{index:08}.{extension}")
            expected_files.update(f"{eye}/frame-{index:08}.{extension}" for eye in EYES)
    assert {path.relative_to(directory).as_posix() for path in directory.rglob("*") if path.is_file()} == expected_files
    return {"build": manifest["build"], "frames": frames}


def dataset_hashes(directory):
    checksums = {}
    for folder in (directory, *(directory / eye for eye in EYES)):
        checksums.update({(folder / filename).relative_to(directory).as_posix(): digest
                          for filename, digest in hashes(folder).items()})
    return checksums


def exercise(renderer, work, inputs, expected_revision):
    model, trajectory, stereo, mono, zero, zero_cx = inputs
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    first, repeat, mono_output, zero_output = (work / name for name in ("stereo", "repeat", "mono", "zero"))
    capture(renderer, work, model, stereo, first, log_name="stereo.log", trajectory=trajectory)
    stereo_result = verify_dataset(first, trajectory, expected_revision=expected_revision)
    # Reserialize the calibration before capture and require bitwise reproducibility.
    reloaded = work / "reserialized.json"
    write_json(reloaded, read_json(stereo))
    capture(renderer, work, model, reloaded, repeat, log_name="repeat.log", trajectory=trajectory)
    assert dataset_hashes(first) == dataset_hashes(repeat), (first, repeat)

    capture(renderer, work, model, mono, mono_output, log_name="mono.log", trajectory=trajectory)
    mono_manifest = read_json(mono_output / "dataset.json")
    assert (mono_manifest["schema"], mono_manifest["version"], mono_manifest["frameCount"]) == (
        "container.sensor-camera-dataset", 1, len(TICKS)), mono_manifest
    assert (mono_output / "labels.json").read_bytes() == (first / "labels.json").read_bytes()
    mono_hashes = {name: digest for name, digest in hashes(mono_output).items()
                   if name not in ("dataset.json", "labels.json")}
    assert mono_hashes == hashes(first / "left"), "stereo changed the left-eye capture"

    capture(renderer, work, model, zero, zero_output, log_name="zero.log", trajectory=trajectory, scale=2.5)
    zero_result = verify_dataset(zero_output, trajectory, ticks=(0,), right_cx=zero_cx,
                                 expected_revision=expected_revision)
    for eye in EYES:
        assert zero_result["frames"][0]["checkedPixels"][eye].get("validZero", 0) >= 30, zero_result
    write_json(work / "results.json", {"build": stereo_result["build"], "stereo": stereo_result["frames"],
                                       "finiteZero": zero_result["frames"], "monoMatchesLeftEye": True,
                                       "repeatMatched": True})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--expected-revision", help="require the captured renderer's exact Git revision")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run the BIM stereo capture")
        return 77
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        work = Path(tempfile.mkdtemp(prefix="run-", dir=work))
    print(f"BIM stereo regression artifacts: {work}", flush=True)
    inputs = write_inputs(work)
    if not args.generate_only:
        exercise(args.renderer.resolve(strict=True), work, inputs, args.expected_revision)
        print(f"PASS native calibrated BIM stereo visibility, moving rig and mono compatibility ({work})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
