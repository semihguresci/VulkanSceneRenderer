"""Verify calibrated fixture captures and compare their complete native EXR rasters."""

from __future__ import annotations

from collections import Counter
from dataclasses import dataclass
import json
import math
from pathlib import Path
import struct
import sys


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
from bim_sensor_camera_runtime_regression import read_exr


RGB = ("R", "G", "B")
NORMAL = ("N.X", "N.Y", "N.Z")
IDS = ("InstanceID", "ClassID")
UINT32_MAX = (1 << 32) - 1
# Match the existing single-sample headless/windowed Vulkan regression.
FLOAT_TOLERANCES = {**dict.fromkeys(RGB, 0.003), "Z": 0.0003, **dict.fromkeys(NORMAL, 0.003)}
EXR_CHANNELS = {**dict.fromkeys(FLOAT_TOLERANCES, 2), **dict.fromkeys(IDS, 0)}
MANIFEST_FIELDS = {
    "schema": "container.sensor-camera-dataset", "version": 2, "sourceKind": "gltf",
    "labels": "labels.json", "frameImagePattern": "frame-%08d.exr", "frameMetadataPattern": "frame-%08d.json",
    "colorSpace": "linear-sRGB", "depthUnits": "metres", "pixelOrigin": "top-left",
    "surfacePolicy": "opaque-and-alpha-mask",
    "idChannels": {"instance": "InstanceID", "class": "ClassID", "type": "UINT", "background": 0},
}
FRAME_FIELDS = {
    "schema": "container.sensor-camera-frame", "version": 2, "sourceKind": "gltf",
    "worldFrame": "REP-103 metres", "cameraAxes": "+X right, +Y up, -Z forward", "matrixLayout": "column-major",
    "imageOrigin": "top-left", "pixelCenters": "i+0.5,j+0.5", "normalSpace": "REP-103 world", "backgroundId": 0,
}
# Host build and capture target are provenance rather than calibration.
PROVENANCE_FIELDS = ("build", "captureTarget")


def require(condition, path, detail):
    if not condition:
        raise ValueError(f"{path}: {detail}")


def read_object(path):
    def reject_constant(value):
        raise ValueError(f"{value} is outside the JSON number format")

    try:
        document = json.loads(path.read_bytes(), parse_constant=reject_constant)
    except (OSError, ValueError) as error:
        raise ValueError(f"{path}: could not read JSON object: {error}") from error
    require(isinstance(document, dict), path, "expected a JSON object")
    return document


def require_fields(document, expected, path):
    for key, value in expected.items():
        require(key in document and document[key] == value, path, f"{key} expected {value!r}, got {document.get(key)!r}")


def is_number(value):
    return type(value) in (int, float) and math.isfinite(value)


def is_id(value):
    return type(value) is int and 0 < value <= UINT32_MAX


def read_label_pairs(labels, path):
    require_fields(labels, {"schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0}, path)
    class_ids = set()
    require(isinstance(labels.get("classes"), list), path, "missing classes")
    require(isinstance(labels.get("instances"), list), path, "missing instances")
    for entry in labels["classes"]:
        require(isinstance(entry, dict), path, f"invalid class row {entry!r}")
        semantic = entry.get("semanticId")
        require(is_id(semantic) and semantic not in class_ids, path, f"invalid or duplicate UINT32 semanticId {semantic!r}")
        class_ids.add(semantic)
    pairs = {0: 0}
    for entry in labels["instances"]:
        require(isinstance(entry, dict), path, f"invalid instance row {entry!r}")
        semantic, instance = entry.get("semanticId"), entry.get("instanceId")
        require(is_id(semantic) and semantic in class_ids and is_id(instance) and instance not in pairs,
                path, f"invalid or duplicate instance/class pair {instance!r}, {semantic!r}")
        pairs[instance] = semantic
    return pairs


def read_intrinsics(metadata, path):
    intrinsics = metadata.get("intrinsics")
    require(isinstance(intrinsics, dict), path, "missing camera intrinsics")
    width, height = intrinsics.get("width"), intrinsics.get("height")
    require(type(width) is int and type(height) is int and 0 < width <= 8192 and 0 < height <= 8192
            and width * height <= 8_388_608, path, f"invalid raster dimensions {width!r}x{height!r}")
    for key in ("fx", "fy", "cx", "cy", "nearMeters", "farMeters"):
        require(is_number(intrinsics.get(key)), path, f"invalid camera intrinsics field {key}")
    require(intrinsics["fx"] > 0 and intrinsics["fy"] > 0 and 0 < intrinsics["nearMeters"] < intrinsics["farMeters"],
            path, "invalid focal length or sensor depth range")
    return intrinsics


def read_pose(metadata, path):
    matrix = metadata.get("worldFromCamera")
    require(isinstance(matrix, list) and len(matrix) == 4, path, "expected a 4-column camera pose")
    for column in matrix:
        require(isinstance(column, list) and len(column) == 4 and all(map(is_number, column)),
                path, "expected finite 4-vector columns in worldFromCamera")
    return matrix


@dataclass(frozen=True)
class Capture:
    directory: Path
    manifest: dict
    labels: dict
    label_pairs: dict
    frames: list[dict]

    def raster(self, index):
        image = self.directory / f"frame-{index:08d}.exr"
        intrinsics = self.frames[index]["intrinsics"]
        try:
            return read_exr(image, expected_channels=EXR_CHANNELS, width=intrinsics["width"], height=intrinsics["height"])
        except (AssertionError, OSError, IndexError, KeyError, ValueError, struct.error) as error:
            raise ValueError(f"{image}: invalid calibrated FLOAT/UINT scanline EXR: {error}") from error


def open_capture(directory):
    directory = Path(directory)
    manifest_path = directory / "dataset.json"
    manifest = read_object(manifest_path)
    require_fields(manifest, MANIFEST_FIELDS, manifest_path)
    count = manifest.get("frameCount")
    require(type(count) is int and count > 0, manifest_path, f"invalid frame count {count!r}")
    normals = manifest.get("normals")
    require(isinstance(normals, dict), manifest_path, "missing world normal declaration")
    require_fields(normals, {"channels": list(NORMAL), "type": "FLOAT", "space": "REP-103 world"}, manifest_path)
    labels_path = directory / "labels.json"
    labels = read_object(labels_path)
    label_pairs = read_label_pairs(labels, labels_path)
    require(isinstance(manifest.get("sceneSource"), dict) and labels.get("source") == manifest["sceneSource"],
            labels_path, "label source differs from the calibrated dataset manifest")

    for suffix in ("json", "exr"):
        actual = {path.name for path in directory.glob(f"frame-*.{suffix}")}
        require(len(actual) == count, directory, f"expected {count} {suffix} frames, found {len(actual)}")
        expected = {f"frame-{index:08d}.{suffix}" for index in range(count)}
        require(actual == expected, directory, f"{suffix} frame inventory: missing {sorted(expected - actual)[:8]}, "
                f"unexpected {sorted(actual - expected)[:8]}")
    frames = []
    for index in range(count):
        path = directory / f"frame-{index:08d}.json"
        metadata = read_object(path)
        require_fields(metadata, FRAME_FIELDS | {"sampleIndex": index}, path)
        require(type(metadata.get("tick")) is int and metadata["tick"] >= 0 and is_number(metadata.get("seconds")),
                path, "invalid frame timestamp or tick")
        read_intrinsics(metadata, path)
        read_pose(metadata, path)
        channels = metadata.get("channels")
        require(isinstance(channels, dict) and set(channels) == set(EXR_CHANNELS), path, "unexpected frame channel declarations")
        require_fields(channels, dict.fromkeys(IDS, "UINT"), path)
        frames.append(metadata)
    return Capture(directory, manifest, labels, label_pairs, frames)


def check_raster(planes, intrinsics, label_pairs, image):
    counts = Counter()
    near, far = intrinsics["nearMeters"], intrinsics["farMeters"]
    names = (*IDS, "Z", *RGB, *NORMAL)
    for y, rows in enumerate(zip(*(planes[name] for name in names), strict=True)):
        for x, pixel in enumerate(zip(*rows, strict=True)):
            instance, category, depth, red, green, blue, nx, ny, nz = pixel
            if not all(map(math.isfinite, (depth, red, green, blue, nx, ny, nz))):
                raise ValueError(f"{image} ({x}, {y}): non-finite depth, RGB, or normal in {pixel!r}")
            if label_pairs.get(instance) != category:
                raise ValueError(f"{image} ({x}, {y}): unknown UINT32 instance/class pair {(instance, category)!r}")
            if depth == 0:
                if instance or nx or ny or nz:
                    raise ValueError(f"{image} ({x}, {y}): invalid depth must have zero IDs and normals, got {pixel!r}")
                counts["background"] += 1
            else:
                if not near <= depth <= far:
                    raise ValueError(f"{image} ({x}, {y}): depth {depth} outside calibrated range [{near}, {far}]")
                counts["labelled" if instance else "unlabelled"] += 1
    return {kind: counts[kind] for kind in ("background", "labelled", "unlabelled")}


def verify_probe(planes, probe, intrinsics, image):
    x, y = probe["x"], probe["y"]
    require(type(x) is int and type(y) is int and 0 <= x < intrinsics["width"] and 0 <= y < intrinsics["height"],
            image, f"probe {probe['name']} outside the raster: {(x, y)!r}")
    address = f"{image} ({x}, {y}) {probe['name']}"
    instance, category = (planes[name][y][x] for name in IDS)
    require((instance, category) == (probe["instanceId"], probe["classId"]), address,
            f"expected UINT32 IDs {(probe['instanceId'], probe['classId'])}, got {(instance, category)}")
    actual = {
        "Z": planes["Z"][y][x], **{name: planes[name][y][x] for name in (*RGB, *NORMAL)},
    }
    expected = {"Z": probe["depthMeters"], **dict(zip(RGB, probe["rgb"], strict=True)),
                **dict(zip(NORMAL, probe["normal"], strict=True))}
    for name in FLOAT_TOLERANCES:
        value, target = actual[name], expected[name]
        tolerance = 0 if expected["Z"] == 0 and name in ("Z", *NORMAL) else FLOAT_TOLERANCES[name]
        require(abs(value - target) <= tolerance, address,
                f"{name} expected {target} ± {tolerance}, got {value} (absolute error {abs(value - target)})")
    return {"name": probe["name"], "x": x, "y": y, "instanceId": instance, "classId": category,
            "depthMeters": actual["Z"], "normal": [actual[name] for name in NORMAL], "rgb": [actual[name] for name in RGB]}


def verify_capture(directory, expected):
    """Validate one completed native capture against the independently authored fixture."""
    capture = open_capture(directory)
    require_fields(capture.manifest, {"frameCount": expected["frameCount"], "sceneSource": expected["sceneSource"]},
                   capture.directory / "dataset.json")
    require(len(capture.label_pairs) - 1 == expected["instanceCount"], capture.directory / "labels.json",
            f"expected {expected['instanceCount']} positive instance IDs")
    require(len(expected["ticks"]) == len(capture.frames) and bool(expected["probes"]), "fixture",
            "expected one tick per frame and at least one analytic probe")
    frames = []
    for index, (metadata, tick) in enumerate(zip(capture.frames, expected["ticks"], strict=True)):
        path = capture.directory / f"frame-{index:08d}.json"
        intrinsics = expected["intrinsics"]
        require_fields(metadata, {"tick": tick, "seconds": tick / expected["ticksPerSecond"], "intrinsics": intrinsics,
                                  "normalSpace": expected["normalSpace"], "distortion": None,
                                  "unmappedPixelCount": 0, "rangeRejectedPixelCount": 0}, path)
        for column, authored in zip(metadata["worldFromCamera"], expected["worldFromCamera"], strict=True):
            require(all(abs(a - b) <= 1e-12 for a, b in zip(column, authored, strict=True)), path,
                    f"worldFromCamera expected {expected['worldFromCamera']!r}, got {metadata['worldFromCamera']!r}")
        planes = capture.raster(index)
        image = path.with_suffix(".exr")
        counts = check_raster(planes, intrinsics, capture.label_pairs, image)
        probes = [verify_probe(planes, probe, intrinsics, image) for probe in expected["probes"]]
        frames.append({"frame": index, "pixelsBySurface": counts, "probes": probes})
    return {"passed": True, "directory": str(capture.directory), "frameCount": len(frames),
            "intrinsics": expected["intrinsics"], "frames": frames}


def exact_ids(first, second):
    compared, mismatches = 0, 0
    difference = None
    for y, (a_row, b_row) in enumerate(zip(first, second, strict=True)):
        for x, (a, b) in enumerate(zip(a_row, b_row, strict=True)):
            compared += 1
            if a != b:
                mismatches += 1
                if difference is None:
                    difference = {"x": x, "y": y, "reference": a, "candidate": b}
    return {"samples": compared, "mismatches": mismatches, "firstMismatch": difference}


def float_errors(first, second, tolerance):
    compared, finite, invalid, above = 0, 0, 0, 0
    total, squares, maximum = 0.0, 0.0, 0.0
    first_invalid, worst = None, None
    for y, (a_row, b_row) in enumerate(zip(first, second, strict=True)):
        for x, (a, b) in enumerate(zip(a_row, b_row, strict=True)):
            compared += 1
            if not math.isfinite(a) or not math.isfinite(b):
                invalid += 1
                if first_invalid is None:
                    first_invalid = {"x": x, "y": y, "reference": repr(a), "candidate": repr(b)}
                continue
            finite += 1
            delta = abs(a - b)
            total += delta
            squares += delta * delta
            above += delta > tolerance
            if delta > maximum:
                maximum = delta
                worst = {"x": x, "y": y, "reference": a, "candidate": b, "absoluteError": delta}
    return {"samples": compared, "absoluteTolerance": tolerance, "aboveTolerance": above, "nonFinitePairs": invalid,
            "maxAbsoluteError": maximum if finite else None, "meanAbsoluteError": total / finite if finite else None,
            "rootMeanSquareError": math.sqrt(squares / finite) if finite else None,
            "worstDifference": worst, "firstNonFinite": first_invalid}


def record_differences(reference, candidate, context, *, ignore=()):
    return [
        {"field": f"{context}.{key}", "reference": reference.get(key), "candidate": candidate.get(key),
         "presentInReference": key in reference, "presentInCandidate": key in candidate}
        for key in sorted((reference.keys() | candidate.keys()) - set(ignore))
        if key not in reference or key not in candidate or reference[key] != candidate[key]
    ]


def compare_captures(reference, candidate):
    """Compare every aligned pixel. Build provenance is retained separately from calibration."""
    first, second = open_capture(reference), open_capture(candidate)
    differences = record_differences(first.manifest, second.manifest, "dataset", ignore=PROVENANCE_FIELDS)
    differences += record_differences(first.labels, second.labels, "labels")
    frames = []
    for index, (a_meta, b_meta) in enumerate(zip(first.frames, second.frames)):
        metadata = record_differences(a_meta, b_meta, f"frame-{index:08d}")
        a_size = a_meta["intrinsics"]["width"], a_meta["intrinsics"]["height"]
        b_size = b_meta["intrinsics"]["width"], b_meta["intrinsics"]["height"]
        if a_size != b_size:
            frames.append({"frame": index, "passed": False, "metadataDifferences": metadata, "comparedPixels": 0,
                           "reason": f"calibrated raster dimensions differ: {a_size} versus {b_size}"})
            continue
        a, b = first.raster(index), second.raster(index)
        ids = {name: exact_ids(a[name], b[name]) for name in IDS}
        errors = {name: float_errors(a[name], b[name], tolerance) for name, tolerance in FLOAT_TOLERANCES.items()}
        passed = (not metadata and all(not row["mismatches"] for row in ids.values())
                  and all(not (row["aboveTolerance"] or row["nonFinitePairs"]) for row in errors.values()))
        frames.append({"frame": index, "passed": passed, "metadataDifferences": metadata,
                       "comparedPixels": math.prod(a_size), "ids": ids, "floatChannels": errors})
    return {"passed": not differences and all(row["passed"] for row in frames),
            "reference": str(first.directory), "candidate": str(second.directory),
            "referenceProvenance": {key: first.manifest.get(key) for key in PROVENANCE_FIELDS},
            "candidateProvenance": {key: second.manifest.get(key) for key in PROVENANCE_FIELDS},
            "metadataDifferences": differences, "edgeMaskPixels": 0,
            "comparedPixels": sum(row["comparedPixels"] for row in frames), "frames": frames}
