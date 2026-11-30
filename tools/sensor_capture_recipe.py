"""Validate and sample portable, seeded glTF sensor capture recipes."""

from copy import deepcopy
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path, PurePosixPath
import posixpath
import re
import struct
from urllib.parse import unquote


SCHEMA = "container.sensor-capture-recipe"
VERSION = 1
_DOMAIN = b"container.sensor-capture-recipe.v1\0"
_MAX_UINT64 = (1 << 64) - 1
_MAX_INDEX = (1 << 31) - 1
_MAX_FLOAT = 3.4028234663852886e38
_MIN_NORMAL_FLOAT = 1.1754943508222875e-38
_MAX_METADATA = 16 * 1024 * 1024
_MAX_GLTF_JSON = 128 * 1024 * 1024
_MAX_SAMPLES = 1_000_000
_UNITS = {"length": "meters", "angle": "radians", "worldFrame": "REP-103"}
_CHANNELS = ("RGB", "Z", "InstanceID", "ClassID")
_SPLITS = {"train": "train", "validation": "val", "val": "val", "test": "test"}
_IDENTIFIER = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")


def _require(condition, key, message):
    if not condition:
        raise ValueError(f"{key}: {message}")


def _strict_object(pairs):
    result = {}
    for name, value in pairs:
        _require(name not in result, name, "duplicate JSON field")
        result[name] = value
    return result


def _invalid_constant(value):
    raise ValueError(f"invalid JSON constant {value}")


def _decode(data, key):
    try:
        return json.loads(data.decode("utf-8-sig"), object_pairs_hook=_strict_object,
                          parse_constant=_invalid_constant)
    except (ValueError, RecursionError) as error:
        raise ValueError(f"{key}: {error}") from error


def _bounded_read(stream, size, key):
    data = stream.read(size + 1)
    _require(len(data) <= size, key, f"JSON exceeds the {size}-byte limit")
    return data


def _read_document(path):
    with path.open("rb") as stream:
        data = _bounded_read(stream, _MAX_METADATA, path)
    return _decode(data, path), {"sha256": hashlib.sha256(data).hexdigest(), "byteSize": len(data)}


def _keys(value, key, required, optional=()):
    _require(isinstance(value, dict), key, "must be an object")
    missing = set(required) - value.keys()
    unknown = value.keys() - set(required) - set(optional)
    _require(not missing, key, f"missing fields {', '.join(sorted(missing))}")
    _require(not unknown, key, f"unknown fields {', '.join(sorted(unknown))}")


def _array(value, key, minimum=0, maximum=65_536):
    _require(isinstance(value, list) and minimum <= len(value) <= maximum,
             key, f"must be an array with {minimum} to {maximum} entries")
    return value


def _integer(value, key, minimum, maximum):
    _require(type(value) is int and minimum <= value <= maximum,
             key, f"must be an integer in [{minimum}, {maximum}]")
    return value


def _number(value, key, minimum, maximum):
    _require(type(value) in (float, int) and minimum <= value <= maximum,
             key, f"must be a finite number in [{minimum}, {maximum}]")
    return float(value)


def _float32(value):
    return struct.unpack(">f", struct.pack(">f", value))[0]


def _seed(value):
    if isinstance(value, str):
        _require(re.fullmatch(r"0|[1-9][0-9]{0,19}", value), "seed", "must be a decimal uint64")
        value = int(value)
    return _integer(value, "seed", 0, _MAX_UINT64)


def _identifier(value, key):
    _require(isinstance(value, str) and _IDENTIFIER.fullmatch(value), key,
             "must be 1 to 64 ASCII letters, digits, hyphens or underscores, starting with a letter or digit")
    return value


def _name(value, key):
    _require(isinstance(value, str) and value.strip() and len(value) <= 512 and
             all(ord(char) >= 32 and ord(char) != 127 and not 0xD800 <= ord(char) <= 0xDFFF for char in value),
             key, "must be nonblank text without control characters")
    return value


def _file(root, base, name, key, allow_parent=False):
    _require(isinstance(name, str) and 0 < len(name) <= 4096 and
             not any(char in name for char in "\\:") and
             all(ord(char) >= 32 and ord(char) != 127 and not 0xD800 <= ord(char) <= 0xDFFF for char in name),
             key, "must be a relative path using forward slashes")
    parts = name.split("/")
    _require(parts[0] and parts[-1] not in ("", ".", "..") and
             (allow_parent or all(part not in ("", ".", "..") for part in parts)),
             key, "must name a relative file")
    path = base.joinpath(*parts).resolve()
    _require(path.is_relative_to(root) and path.is_file(), key, "must resolve to a file inside the recipe directory")
    return path


def fingerprint(path):
    """Return the SHA-256 and byte size of a file without retaining its contents."""
    hasher = hashlib.sha256()
    byte_size = 0
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            hasher.update(chunk)
            byte_size += len(chunk)
    return {"sha256": hasher.hexdigest(), "byteSize": byte_size}


def _check_fingerprint(expected, actual, key):
    _require(isinstance(expected, dict), key, "must contain a source fingerprint")
    _integer(expected.get("byteSize"), f"{key}.byteSize", 0, _MAX_UINT64)
    _require(expected == actual, key, "SHA-256 or byte size does not match the labelled file")


def _version(document, schema, key):
    _require(isinstance(document, dict) and document.get("schema") == schema,
             key, f"expected {schema}")
    _integer(document.get("version"), f"{key}.version", VERSION, VERSION)


def _classes(entries, key):
    ids, names = {}, set()
    for index, entry in enumerate(_array(entries, key, 1)):
        item = f"{key}[{index}]"
        _keys(entry, item, ("semanticId", "name"))
        semantic_id = _integer(entry["semanticId"], f"{item}.semanticId", 1, (1 << 32) - 1)
        name = _name(entry["name"], f"{item}.name")
        _require(semantic_id not in ids and name not in names, item, "duplicate class ID or name")
        ids[semantic_id] = name
        names.add(name)
    return ids


def _class_map(root, reference):
    path = _file(root, root, reference, "classMap")
    document, fingerprint = _read_document(path)
    _version(document, "container.sensor-class-map", "classMap")
    _keys(document, "classMap", ("schema", "version", "classes"))
    return _classes(document["classes"], "classMap.classes"), {"path": reference, **fingerprint}


def _camera(document):
    _keys(document, "camera", ("intrinsics", "worldFromBase"), ("depthNoise", "rgbNoise"))
    intrinsics = document["intrinsics"]
    dimensions = ("width", "height")
    _keys(intrinsics, "camera.intrinsics", (*dimensions, "fx", "fy", "cx", "cy", "nearMeters", "farMeters"))
    for axis in dimensions:
        _integer(intrinsics[axis], f"camera.intrinsics.{axis}", 1, 8192)
    _require(intrinsics["width"] * intrinsics["height"] <= 8_388_608,
             "camera.intrinsics", "image exceeds the 8388608 pixel limit")
    for focal, principal, extent in (("fx", "cx", "width"), ("fy", "cy", "height")):
        lower, upper = 0, _MAX_FLOAT * (intrinsics[extent] / 2)
        value = _number(intrinsics[focal], f"camera.intrinsics.{focal}", lower, upper)
        _require(_float32(2 * (value / intrinsics[extent])) > 0,
                 f"camera.intrinsics.{focal}", "projection scale must be positive in float32")
        offset = _number(intrinsics[principal], f"camera.intrinsics.{principal}", -upper, upper)
        _require(abs(2 * (offset / intrinsics[extent]) - 1) <= _MAX_FLOAT,
                 f"camera.intrinsics.{principal}", "must produce a finite projection offset")
    near = _number(intrinsics["nearMeters"], "camera.intrinsics.nearMeters", 0, _MAX_FLOAT)
    far = _number(intrinsics["farMeters"], "camera.intrinsics.farMeters", 0, _MAX_FLOAT)
    _require(0 < _float32(near) < _float32(far), "camera.intrinsics",
             "require 0 < nearMeters < farMeters in float32")
    # Both depth coefficients must survive the renderer's float matrix upload.
    coefficient = near / (far - near)
    for value in (coefficient, near * (1 + coefficient)):
        _require(value <= _MAX_FLOAT and _float32(value) > 0, "camera.intrinsics",
                 "nearMeters and farMeters must produce a finite projection")
    noise = {}
    for name, limits in (("depthNoise", {"stdDevMeters": 10, "dropoutProbability": 1}),
                         ("rgbNoise", {"stdDevLinear": 1})):
        if name not in document:
            continue
        key = f"camera.{name}"
        _keys(document[name], key, limits)
        noise[name] = {field: _range(document[name][field], f"{key}.{field}", 0, maximum)
                       for field, maximum in limits.items()}
    return intrinsics, _pose(document["worldFromBase"], "camera.worldFromBase"), noise


def _range(value, key, minimum, maximum):
    low, high = _array(value, key, 2, 2)
    low = _number(low, f"{key}[0]", minimum, maximum)
    high = _number(high, f"{key}[1]", minimum, maximum)
    _require(low <= high, key, "range minimum exceeds maximum")
    return low, high


def _pose(document, key, allow_node=False):
    _keys(document, key, ("xyz", "rpy"), ("nodeIndex",) if allow_node else ())
    pose = {}
    for name, limit in (("xyz", 1e6), ("rpy", math.tau)):
        pose[name] = [_range(axis, f"{key}.{name}[{index}]", -limit, limit)
                      for index, axis in enumerate(_array(document[name], f"{key}.{name}", 3, 3))]
    if "nodeIndex" in document:
        pose["nodeIndex"] = _integer(document["nodeIndex"], f"{key}.nodeIndex", 0, _MAX_INDEX)
    return pose


def _vector(value, key, minimum, maximum):
    vector = [_number(component, f"{key}[{index}]", minimum, maximum)
              for index, component in enumerate(_array(value, key, 3, 3))]
    _require(all(axis == 0 or abs(axis) >= _MIN_NORMAL_FLOAT for axis in vector), key,
             "nonzero components must fit normal float32 values")
    return vector


def _appearance(document):
    _keys(document, "appearance", ("lighting", "backgrounds"))
    lighting, seen = [], set()
    for index, entry in enumerate(_array(document["lighting"], "appearance.lighting", 1)):
        key = f"appearance.lighting[{index}]"
        _keys(entry, key, ("name",), ("direction", "color", "intensity", "environmentIntensity"))
        name = _name(entry["name"], f"{key}.name")
        _require(name not in seen, f"{key}.name", "duplicate light choice name")
        seen.add(name)
        selected = {"name": name}
        if "direction" in entry:
            vector = _vector(entry["direction"], f"{key}.direction", -1, 1)
            _require(math.hypot(*vector) >= 0.001,
                     f"{key}.direction", "must have length of at least 0.001")
            selected["direction"] = vector
        if "color" in entry:
            selected["color"] = _vector(entry["color"], f"{key}.color", 0, 1)
        for field in ("intensity", "environmentIntensity"):
            if field in entry:
                selected[field] = _number(entry[field], f"{key}.{field}", 0, 16)
        lighting.append(selected)
    backgrounds = [None if color is None else _vector(color, f"appearance.backgrounds[{index}]", 0, 1)
                   for index, color in enumerate(_array(document["backgrounds"], "appearance.backgrounds", 1))]
    return lighting, backgrounds


def _gltf_json(path, byte_size):
    with path.open("rb") as stream:
        if path.suffix.lower() == ".glb":
            header = stream.read(20)
            _require(len(header) == 20, path, "incomplete GLB header")
            magic, version, length, json_length, kind = struct.unpack("<4sIII4s", header)
            _require(magic == b"glTF" and version == 2 and length == byte_size and kind == b"JSON" and
                     0 < json_length <= min(byte_size - 20, _MAX_GLTF_JSON) and json_length % 4 == 0,
                     path, "invalid or oversized GLB JSON chunk")
            data = stream.read(json_length)
            _require(len(data) == json_length, path, "truncated GLB JSON chunk")
        else:
            data = _bounded_read(stream, _MAX_GLTF_JSON, path)
    document = _decode(data, path)
    _require(isinstance(document, dict) and isinstance(document.get("asset"), dict) and
             document["asset"].get("version") == "2.0", path, "expected glTF 2.0 asset")
    return document


def _check_scene(document, scene_index, poses, variants, key):
    scenes = _array(document.get("scenes"), f"{key}.asset.scenes", 1, _MAX_INDEX)
    _require(scene_index < len(scenes), f"{key}.sceneIndex", "does not exist in the glTF asset")
    extensions = document.get("extensions", {})
    _require(isinstance(extensions, dict), f"{key}.asset.extensions", "must be an object")
    variants_extension = extensions.get("KHR_materials_variants", {})
    _require(isinstance(variants_extension, dict), f"{key}.asset.KHR_materials_variants", "must be an object")
    available_variants = _array(variants_extension.get("variants", []), f"{key}.asset.variants", 0, _MAX_INDEX)
    for variant in variants:
        _require(variant < len(available_variants), f"{key}.materialVariants", f"variant {variant} is unavailable")

    targets = {pose["nodeIndex"] for pose in poses if "nodeIndex" in pose}
    if not targets:
        return
    nodes = _array(document.get("nodes"), f"{key}.asset.nodes", 1, _MAX_INDEX)
    scene = scenes[scene_index]
    _require(isinstance(scene, dict), f"{key}.asset.scenes[{scene_index}]", "must be an object")
    pending = [(node, False) for node in _array(scene.get("nodes", []), f"{key}.asset.scene.nodes", 0, _MAX_INDEX)]
    visited = set()
    while pending:
        index, ancestor_targeted = pending.pop()
        index = _integer(index, f"{key}.asset.node index", 0, len(nodes) - 1)
        _require(index not in visited, f"{key}.asset.nodes[{index}]", "must have one path from the active scene root")
        visited.add(index)
        targeted = index in targets
        _require(not (ancestor_targeted and targeted), f"{key}.objectPoses",
                 f"node {index} overlaps an ancestor pose target")
        _require(isinstance(nodes[index], dict), f"{key}.asset.nodes[{index}]", "must be an object")
        children = _array(nodes[index].get("children", []), f"{key}.asset.nodes[{index}].children", 0, _MAX_INDEX)
        pending.extend((child, ancestor_targeted or targeted) for child in children)
    _require(targets <= visited, f"{key}.objectPoses", f"nodes {sorted(targets - visited)} are outside the active scene")


def _check_gltf_resources(root, asset_path, gltf, dependencies, key):
    # These top-level tables are the standard file references read by the importer.
    # The renderer additionally compares the full inventory for extension-owned reads.
    for table in ("buffers", "images"):
        entries = _array(gltf.get(table, []), f"{key}.asset.{table}", 0, _MAX_INDEX)
        for index, entry in enumerate(entries):
            field = f"{key}.asset.{table}[{index}]"
            _require(isinstance(entry, dict), field, "must be an object")
            if "uri" not in entry:
                continue
            uri = entry["uri"]
            _require(isinstance(uri, str) and uri, f"{field}.uri", "must be a nonempty URI")
            if uri.startswith("data:"):
                continue
            path = _file(root, asset_path.parent, unquote(uri, errors="strict"), f"{field}.uri", allow_parent=True)
            _require(path in dependencies, f"{field}.uri", f"missing label dependency fingerprint for {uri!r}")


def _label_receipt(root, path, asset_path, asset, scene_index, scale, class_map, key):
    labels, labels_digest = _read_document(path)
    _version(labels, "container.gltf-sensor-labels", key)
    label_classes = _classes(labels.get("classes"), f"{key}.classes")
    _require(all(class_map.get(class_id) == name for class_id, name in label_classes.items()),
             f"{key}.classes", "every label class must match the recipe class map")
    source = labels.get("source")
    _keys(source, f"{key}.source", ("primary", "dependencies", "metersPerSourceUnit", "sceneIndex"))
    _check_fingerprint(source["primary"], asset, f"{key}.source.primary")
    label_scene = _integer(source["sceneIndex"], f"{key}.source.sceneIndex", 0, _MAX_INDEX)
    _require(scene_index == label_scene, f"{key}.source.sceneIndex", "does not match the recipe scene")
    label_scale = _number(source["metersPerSourceUnit"], f"{key}.source.metersPerSourceUnit", 0, _MAX_FLOAT)
    _require(_float32(scale) == _float32(label_scale),
             f"{key}.source.metersPerSourceUnit", "does not match the recipe import scale")

    dependencies, seen = [], set()
    for index, entry in enumerate(_array(source["dependencies"], f"{key}.source.dependencies")):
        field = f"{key}.source.dependencies[{index}]"
        _keys(entry, field, ("path", "sha256", "byteSize"))
        path = _file(root, asset_path.parent, entry["path"], f"{field}.path", allow_parent=True)
        _require(path not in seen, field, "duplicate dependency file")
        seen.add(path)
        actual = fingerprint(path)
        _check_fingerprint({"sha256": entry["sha256"], "byteSize": entry["byteSize"]}, actual,
                           f"{field} ({entry['path']})")
        dependencies.append({"path": posixpath.normpath(entry["path"]), **actual})
    dependencies.sort(key=lambda entry: PurePosixPath(entry["path"]).parts)
    return labels_digest, {**source, "dependencies": dependencies}, seen


@dataclass(frozen=True)
class _Source:
    asset_path: Path
    labels_path: Path
    group: str
    count: int
    scene_index: int
    meters_per_source_unit: float
    poses: list
    variants: list
    receipt: dict
    scene_source: dict


def _source(root, document, class_map, key):
    _keys(document, key, ("id", "group", "asset", "labels", "sceneIndex", "metersPerSourceUnit", "sampleCount"),
          ("materialVariants", "objectPoses"))
    source_id = _identifier(document["id"], f"{key}.id")
    group = _identifier(document["group"], f"{key}.group")
    count = _integer(document["sampleCount"], f"{key}.sampleCount", 1, _MAX_SAMPLES)
    scene_index = _integer(document["sceneIndex"], f"{key}.sceneIndex", 0, _MAX_INDEX)
    scale = _number(document["metersPerSourceUnit"], f"{key}.metersPerSourceUnit", _MIN_NORMAL_FLOAT, _MAX_FLOAT)
    variants = [_integer(variant, f"{key}.materialVariants", -1, _MAX_INDEX)
                for variant in _array(document.get("materialVariants", [-1]), f"{key}.materialVariants", 1)]
    _require(len(set(variants)) == len(variants), f"{key}.materialVariants", "must not contain duplicates")
    poses, targets = [], set()
    for index, value in enumerate(_array(document.get("objectPoses", []), f"{key}.objectPoses", 0, 1024)):
        field = f"{key}.objectPoses[{index}]"
        pose = _pose(value, field, allow_node=True)
        target = pose.get("nodeIndex")
        _require(target not in targets, field, "duplicate root or node target")
        targets.add(target)
        poses.append(pose)
    _require(None not in targets or len(poses) == 1, f"{key}.objectPoses",
             "cannot combine the assembly root with node targets")
    poses.sort(key=lambda pose: pose.get("nodeIndex", -1))

    asset_path = _file(root, root, document["asset"], f"{key}.asset")
    _require(asset_path.suffix.lower() in (".gltf", ".glb"), f"{key}.asset", "must be a glTF or GLB file")
    labels_path = _file(root, root, document["labels"], f"{key}.labels")
    asset = fingerprint(asset_path)
    labels, scene_source, dependencies = _label_receipt(root, labels_path, asset_path, asset, scene_index, scale,
                                                       class_map, f"{key}.labels")
    gltf = _gltf_json(asset_path, asset["byteSize"])
    _check_scene(gltf, scene_index, poses, variants, key)
    _check_gltf_resources(root, asset_path, gltf, dependencies, key)
    receipt = {"id": source_id, "group": group, "sceneIndex": scene_index, "metersPerSourceUnit": scale,
               "asset": {"path": document["asset"], **asset}, "labels": {"path": document["labels"], **labels},
               "dependencies": scene_source["dependencies"]}
    return source_id, _Source(asset_path, labels_path, group, count, scene_index, scale, poses, variants, receipt,
                              scene_source)


def _draw(key, domain, label):
    value = hashlib.sha256(_DOMAIN + domain + b"\0" + key.to_bytes(8, "big") + label.encode("ascii")).digest()
    return int.from_bytes(value[:8], "big")


def _sample_pose(pose, seed, label):
    result = {parameter: [_sample_range(bounds, seed, f"{label}.{parameter}.{axis}")
                          for axis, bounds in enumerate(pose[parameter])]
              for parameter in ("xyz", "rpy")}
    if "nodeIndex" in pose:
        result["nodeIndex"] = pose["nodeIndex"]
    return result


def _sample_range(bounds, seed, label):
    lower, upper = bounds
    fraction = (_draw(seed, b"range", label) >> 11) * (2 ** -53)
    return lower + (upper - lower) * fraction


def _choice(seed, label, values):
    return values[(_draw(seed, b"choice", label) * len(values)) >> 64]


@dataclass(frozen=True)
class Sample:
    """One validated renderer job and its portable input receipt."""

    asset_path: Path
    labels_path: Path
    scene_index: int
    meters_per_source_unit: float
    include_normals: bool
    camera_spec: dict
    object_pose_spec: dict | None
    lighting: dict
    material_variant: int
    background: list | None
    receipt: dict

    @property
    def scene_source(self):
        return self.receipt["sceneSource"]


@dataclass(frozen=True)
class Recipe:
    """A fully preflighted recipe. Sampling a job does not read files."""

    _seed: int
    _receipt: dict
    _class_receipt: dict
    _sources: dict
    _splits: dict
    _intrinsics: dict
    _camera_pose: dict
    _noise: dict
    _lighting: list
    _backgrounds: list
    _channels: tuple

    def batch_inputs(self):
        """Identify all validated inputs and the ordered source ranges without materializing jobs."""
        return {
            "recipe": dict(self._receipt),
            "classMap": dict(self._class_receipt),
            "sources": [{**deepcopy(source.receipt), "sampleCount": source.count,
                         "split": self._splits[source.group]}
                        for source in self._sources.values()],
            "sampleCount": sum(source.count for source in self._sources.values()),
        }

    def sample_ids(self):
        for source_id, source in self._sources.items():
            for index in range(source.count):
                yield f"{source_id}:{index}"

    def sample(self, sample_id):
        source_id, _, index = sample_id.partition(":")
        source = self._sources.get(source_id)
        _require(source is not None and re.fullmatch(r"0|[1-9][0-9]{0,6}", index) and int(index) < source.count,
                 "sampleId", f"unknown sample {sample_id!r}")
        seed = _draw(self._seed, b"sample", sample_id)
        camera = {"schema": "container.sensor-camera", "version": 1, "intrinsics": dict(self._intrinsics),
                  "worldFromBase": _sample_pose(self._camera_pose, seed, "camera"),
                  "timing": {"ticksPerSecond": 60, "framesPerSecondMilliHz": 1000, "firstTick": 0, "lastTick": 0}}
        for name, fields in self._noise.items():
            camera[name] = {field: _sample_range(bounds, seed, f"{name}.{field}") for field, bounds in fields.items()}
            camera[name]["seed"] = _draw(seed, b"noise", name)
        object_pose = None
        if source.poses:
            poses = [_sample_pose(pose, seed, f"object.{pose.get('nodeIndex', 'root')}") for pose in source.poses]
            object_pose = {"schema": "container.sensor-gltf-object-pose", "version": 1, "poses": poses}
        lighting = deepcopy(_choice(seed, "lighting", self._lighting))
        material = _choice(seed, "material", source.variants)
        background = deepcopy(_choice(seed, "background", self._backgrounds))
        channels = list(self._channels)
        if camera.get("rgbNoise", {}).get("stdDevLinear", 0) > 0 or camera.get("depthNoise", {}).get("dropoutProbability", 0) > 0:
            channels.append("GroundTruthZ")
        receipt = {"sampleId": sample_id, "sampleIndex": int(index), "sampleSeed": str(seed),
                   "recipe": dict(self._receipt), "classMap": dict(self._class_receipt),
                   "source": deepcopy(source.receipt), "sceneSource": deepcopy(source.scene_source),
                   "camera": camera, "objectPose": object_pose, "lighting": lighting, "materialVariant": material,
                   "background": background, "channels": channels, "split": self._splits[source.group]}
        return Sample(source.asset_path, source.labels_path, source.scene_index, source.meters_per_source_unit,
                      "N" in self._channels, camera, object_pose, lighting, material, background, receipt)


def load_recipe(path):
    """Load a version-1 recipe, checking every source before returning any job."""
    path = Path(path).resolve()
    document, digest = _read_document(path)
    _version(document, SCHEMA, "recipe")
    _keys(document, "recipe", ("schema", "version", "units", "seed", "classMap", "camera", "channels",
                                "sources", "splits", "appearance"))
    _require(document["units"] == _UNITS, "units", f"must be {_UNITS}")
    seed = _seed(document["seed"])
    class_map, class_receipt = _class_map(path.parent, document["classMap"])
    intrinsics, pose, noise = _camera(document["camera"])
    lighting, backgrounds = _appearance(document["appearance"])
    channels = _array(document["channels"], "channels", len(_CHANNELS), len(_CHANNELS) + 1)
    _require(all(isinstance(channel, str) for channel in channels) and
             sorted(channels) in (sorted(_CHANNELS), sorted((*_CHANNELS, "N"))),
             "channels", "must contain RGB, Z, InstanceID and ClassID, optionally N, without duplicates")
    channels = (*_CHANNELS, "N") if "N" in channels else _CHANNELS

    sources, source_ids, groups, asset_groups = {}, set(), set(), {}
    count = 0
    for index, value in enumerate(_array(document["sources"], "sources", 1)):
        key = f"sources[{index}]"
        source_id, source = _source(path.parent, value, class_map, key)
        _require(source_id.lower() not in source_ids, f"{key}.id", "duplicate source ID")
        source_ids.add(source_id.lower())
        group = asset_groups.setdefault(source.receipt["asset"]["sha256"], source.group)
        _require(group == source.group, f"{key}.group", "identical glTF source files must use the same group")
        groups.add(source.group)
        sources[source_id] = source
        count += source.count
        _require(count <= _MAX_SAMPLES, "sources", f"total sample count exceeds {_MAX_SAMPLES}")

    _require(len({group.lower() for group in groups}) == len(groups), "sources", "group names must differ by more than case")
    splits = document["splits"]
    _keys(splits, "splits", groups)
    for group, split in splits.items():
        _require(isinstance(split, str) and split in _SPLITS, f"splits.{group}",
                 f"must be one of {', '.join(_SPLITS)}")
        splits[group] = _SPLITS[split]
    receipt = {"schema": SCHEMA, "version": VERSION, **digest, "seed": str(seed)}
    return Recipe(seed, receipt, class_receipt, dict(sorted(sources.items())), splits, intrinsics, pose, noise, lighting,
                  backgrounds, channels)
