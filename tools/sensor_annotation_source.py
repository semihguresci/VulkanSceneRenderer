"""Read completed calibrated camera captures for offline annotation export."""

from dataclasses import dataclass
import json
import math
from pathlib import Path
import re

from bim_robotics_camera_exr import iter_camera_rows


_MAX_JSON_BYTES = 64 * 1024 * 1024
_MAX_FRAMES = 1024
_MAX_IMAGE_EXTENT = 8192
_MAX_IMAGE_PIXELS = 8_388_608
_UINT32_MAX = 4_294_967_295
_NORMALS = ("N.X", "N.Y", "N.Z")
_SPLITS = {"train": "train", "validation": "val", "val": "val", "test": "test"}
_FRAME_FILENAME = re.compile(r"frame-[0-9]{8}\.(?:exr|json)")


def _require(condition, path, message):
    if not condition:
        raise ValueError(f"{path}: {message}")


def read_json_object(path):
    """Read a bounded JSON object and reject duplicate keys."""
    def unique_keys(pairs):
        obj = {}
        for key, value in pairs:
            _require(key not in obj, path, f"duplicate JSON key {key!r}")
            obj[key] = value
        return obj

    def invalid_constant(value):
        raise ValueError(f"{path}: nonfinite JSON value {value}")

    _require(path.is_file(), path, "expected a JSON file")
    with path.open("rb") as stream:
        payload = stream.read(_MAX_JSON_BYTES + 1)
    _require(len(payload) <= _MAX_JSON_BYTES, path, "JSON exceeds the supported size")
    try:
        obj = json.loads(payload, object_pairs_hook=unique_keys, parse_constant=invalid_constant)
    except (UnicodeError, json.JSONDecodeError, RecursionError) as error:
        raise ValueError(f"{path}: invalid JSON: {error}") from error
    _require(isinstance(obj, dict), path, "expected a JSON object")
    return obj


def _uint(value, path, name, lower=0, upper=_UINT32_MAX):
    _require(type(value) is int and lower <= value <= upper, path,
             f"{name} must be an integer in [{lower}, {upper}]")
    return value


def _label_mapping(path, source_kind, scene_source):
    labels = read_json_object(path)
    _require(labels.get("schema") == f"container.{source_kind}-sensor-labels", path,
             f"expected the {source_kind} label manifest schema")
    _uint(labels.get("version"), path, "label manifest version", 1, 1)
    _uint(labels.get("backgroundId"), path, "backgroundId", 0, 0)
    if source_kind == "gltf":
        _require(isinstance(scene_source, dict) and labels.get("source") == scene_source, path,
                 "label source receipt does not match dataset sceneSource")

    class_rows = labels.get("classes")
    _require(isinstance(class_rows, list) and class_rows, path, "classes must contain named semantic IDs")
    name_field = "name" if source_kind == "gltf" else "ifcClass"
    class_names = {}
    names = set()
    for row in class_rows:
        _require(isinstance(row, dict), path, "expected a class object")
        semantic_id = _uint(row.get("semanticId"), path, "semanticId", 1)
        name = row.get(name_field)
        _require(isinstance(name, str) and name.strip(" ") and all(ord(char) >= 32 and ord(char) != 127 for char in name),
                 path, f"class {semantic_id} must have a nonblank name without control characters")
        try:
            name.encode("utf-8")
        except UnicodeError as error:
            raise ValueError(f"{path}: class {semantic_id} has an invalid UTF-8 name") from error
        _require(semantic_id not in class_names, path, f"duplicate semantic ID {semantic_id}")
        _require(name not in names, path, f"duplicate class name {name!r}")
        class_names[semantic_id] = name
        names.add(name)

    instance_rows = labels.get("instances")
    _require(isinstance(instance_rows, list), path, "instances must be an array")
    instance_classes = {}
    for row in instance_rows:
        _require(isinstance(row, dict), path, "expected an instance object")
        instance_id = _uint(row.get("instanceId"), path, "instanceId", 1)
        semantic_id = _uint(row.get("semanticId"), path, "semanticId", 1)
        _require(instance_id not in instance_classes, path, f"duplicate instance ID {instance_id}")
        _require(semantic_id in class_names, path, f"instance {instance_id} refers to unknown class {semantic_id}")
        instance_classes[instance_id] = semantic_id
    return dict(sorted(class_names.items())), instance_classes


def _split_name(name, path):
    _require(isinstance(name, str) and name in _SPLITS, path, f"invalid split {name!r}")
    return _SPLITS[name]


def _split_assignments(splits, path, frame_count):
    _require(isinstance(splits, dict), path, "splits must map split names to sample-index arrays")
    assignments = {}
    for name, indices in splits.items():
        name = _split_name(name, path)
        _require(isinstance(indices, list), path, f"split {name} must be an array of sample indices")
        for index in indices:
            index = _uint(index, path, "split sample index", 0, frame_count - 1)
            _require(index not in assignments, path, f"duplicate split assignment for frame {index}")
            assignments[index] = name
    return assignments


def _merge_splits(assignments, additional, path):
    for index, name in additional.items():
        previous = assignments.setdefault(index, name)
        _require(name == previous, path, f"conflicting split assignment for frame {index}: {previous} and {name}")


def _frame_receipt(path, version, source_kind, class_channel, index, has_normals):
    metadata = read_json_object(path)
    _require(metadata.get("schema") == "container.sensor-camera-frame", path, "expected the camera frame schema")
    _uint(metadata.get("version"), path, "frame version", version, version)
    _require(metadata.get("sourceKind", "bim") == source_kind, path, "frame sourceKind does not match dataset")
    _uint(metadata.get("sampleIndex"), path, "sampleIndex", index, index)
    _uint(metadata.get("backgroundId"), path, "backgroundId", 0, 0)
    _require(metadata.get("imageOrigin") == "top-left", path, "expected imageOrigin top-left")

    intrinsics = metadata.get("intrinsics")
    _require(isinstance(intrinsics, dict), path, "missing camera intrinsics")
    width = _uint(intrinsics.get("width"), path, "image width", 1, _MAX_IMAGE_EXTENT)
    height = _uint(intrinsics.get("height"), path, "image height", 1, _MAX_IMAGE_EXTENT)
    _require(width * height <= _MAX_IMAGE_PIXELS, path, "image exceeds the calibrated pixel limit")

    channels = metadata.get("channels")
    _require(isinstance(channels, dict), path, "missing channel declarations")
    pixel_types = {"R": 2, "G": 2, "B": 2, "Z": 2, "InstanceID": 0, class_channel: 0}
    _require(channels.get("InstanceID") == "UINT" and channels.get(class_channel) == "UINT", path,
             f"frame must declare UINT InstanceID and {class_channel}")
    if "GroundTruthZ" in channels:
        pixel_types["GroundTruthZ"] = 2
    if has_normals:
        pixel_types.update(dict.fromkeys(_NORMALS, 2))
    _require(channels.keys() == pixel_types.keys(), path, "frame channels do not match the camera dataset")
    _require(all(isinstance(channels[name], str) and re.search(r"\bFLOAT\b", channels[name])
                 for name, pixel_type in pixel_types.items() if pixel_type == 2), path,
             "frame must declare FLOAT RGB, depth and optional normal channels")
    split = _split_name(metadata["split"], path) if "split" in metadata else None
    return width, height, pixel_types, split


@dataclass(frozen=True)
class RecordedFrame:
    index: int
    width: int
    height: int
    split: str
    image_path: Path
    pixel_types: dict[str, int]


@dataclass(frozen=True)
class RecordedDataset:
    class_names: dict[int, str]
    instance_classes: dict[int, int]
    source_kind: str
    frames: tuple[RecordedFrame, ...]

    def read_rows(self, frame):
        """Yield linear RGB and exact instance rows, verifying every ID pair."""
        return self._validated_rows(frame)

    def read_rgbd_rows(self, frame):
        """Yield linear RGB, exact instance IDs and observed axial depth in metres."""
        return self._validated_rows(frame, ("Z",))

    def _validated_rows(self, frame, extra_channels=()):
        class_channel = "ClassID" if self.source_kind == "gltf" else "SemanticID"
        selected = ("R", "G", "B", "InstanceID", class_channel, *extra_channels)
        classes = {0: 0, **self.instance_classes}
        for row, (red, green, blue, instances, semantics, *extra) in enumerate(iter_camera_rows(
                frame.image_path, frame.width, frame.height, frame.pixel_types, selected)):
            for name, values in zip(selected[:3], (red, green, blue), strict=True):
                if not all(map(math.isfinite, values)):
                    column = next(i for i, value in enumerate(values) if not math.isfinite(value))
                    raise ValueError(f"{frame.image_path}: nonfinite EXR {name} at row {row}, column {column}")
            for column, (instance, semantic) in enumerate(zip(instances, semantics, strict=True)):
                expected = classes.get(instance)
                if expected is None:
                    raise ValueError(f"{frame.image_path}: unknown InstanceID {instance} at row {row}, column {column}")
                if semantic != expected:
                    raise ValueError(f"{frame.image_path}: InstanceID {instance} has {class_channel} {semantic}, "
                                     f"expected {expected} at row {row}, column {column}")
            yield red, green, blue, instances, *extra


def load_recorded_dataset(path: Path, split_path: Path | None = None) -> RecordedDataset:
    """Open a completed glTF v2 or BIM v1 calibrated camera dataset."""
    path = Path(path)
    manifest_path = path if path.is_file() or path.name == "dataset.json" else path / "dataset.json"
    _require(manifest_path.is_file(), manifest_path, "missing dataset.json completion manifest")
    root = manifest_path.parent
    manifest = read_json_object(manifest_path)
    _require(manifest.get("schema") == "container.sensor-camera-dataset", manifest_path,
             "expected the calibrated camera dataset schema")
    version = _uint(manifest.get("version"), manifest_path, "dataset version", 1, 2)
    source_kind = "gltf" if version == 2 else "bim"
    _require(manifest.get("sourceKind", "bim") == source_kind, manifest_path,
             f"expected dataset version {version} sourceKind {source_kind!r}")
    _require(manifest.get("colorSpace") == "linear-sRGB", manifest_path, "expected linear-sRGB camera colors")
    _require(manifest.get("labels") == "labels.json", manifest_path, "expected labels.json")
    _require(manifest.get("frameImagePattern") == "frame-%08d.exr" and
             manifest.get("frameMetadataPattern") == "frame-%08d.json", manifest_path,
             "expected the recorded frame-%08d.exr and frame-%08d.json filename patterns")
    frame_count = _uint(manifest.get("frameCount"), manifest_path, "frameCount", 1, _MAX_FRAMES)
    class_channel = "ClassID" if source_kind == "gltf" else "SemanticID"
    _require(manifest.get("pixelOrigin", "top-left" if version == 1 else None) == "top-left", manifest_path,
             "expected the top-left camera image origin")
    if version == 2 or "idChannels" in manifest:
        id_channels = manifest.get("idChannels")
        expected_channels = {"instance": "InstanceID", "class": class_channel, "type": "UINT", "background": 0}
        _require(id_channels == expected_channels and type(id_channels["background"]) is int, manifest_path,
                 f"expected UINT {class_channel} and InstanceID with background zero")
    has_normals = "normals" in manifest
    if has_normals:
        normals = manifest["normals"]
        _require(version == 2 and isinstance(normals, dict) and normals.get("channels") == list(_NORMALS) and
                 normals.get("type") == "FLOAT", manifest_path, "invalid world normal channel declaration")

    class_names, instance_classes = _label_mapping(root / "labels.json", source_kind, manifest.get("sceneSource"))
    expected = {f"frame-{index:08d}.{extension}" for index in range(frame_count) for extension in ("exr", "json")}
    unexpected = sorted(entry.name for entry in root.iterdir()
                        if _FRAME_FILENAME.fullmatch(entry.name) and entry.name not in expected)
    if unexpected:
        raise ValueError(f"{manifest_path}: unexpected recorded frame outside frameCount: {unexpected[0]}")

    explicit_splits = "splits" in manifest or split_path is not None
    assignments = _split_assignments(manifest["splits"], manifest_path, frame_count) if "splits" in manifest else {}
    if split_path is not None:
        split_path = Path(split_path)
        _merge_splits(assignments, _split_assignments(read_json_object(split_path), split_path, frame_count), split_path)

    pending = []
    for index in range(frame_count):
        stem = f"frame-{index:08d}"
        image_path, metadata_path = root / f"{stem}.exr", root / f"{stem}.json"
        _require(image_path.is_file(), image_path, "missing recorded camera image")
        width, height, pixel_types, split = _frame_receipt(metadata_path, version, source_kind, class_channel,
                                                           index, has_normals)
        if split is not None:
            explicit_splits = True
            _merge_splits(assignments, {index: split}, metadata_path)
        pending.append((index, width, height, image_path, pixel_types))

    frames = []
    for index, width, height, image_path, pixel_types in pending:
        _require(not explicit_splits or index in assignments, manifest_path, f"missing split assignment for frame {index}")
        frames.append(RecordedFrame(index, width, height, assignments.get(index, "train"), image_path, pixel_types))
    return RecordedDataset(class_names, instance_classes, source_kind, tuple(frames))
