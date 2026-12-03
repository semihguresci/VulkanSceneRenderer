"""Export an opted-in calibrated glTF capture as a scenewise BOP dataset."""

import argparse
from collections import Counter
from dataclasses import dataclass
import math
import os
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import zlib

import numpy as np

from export_sensor_annotations import SPLITS, write_display_image, write_json, write_png_chunk
from sensor_annotation_source import load_recorded_dataset, read_json_object


_EMPTY_BBOX = [-1, -1, -1, -1]
_MM_PER_METRE = 1000.0
_CAMERA_AXES = np.diag((1.0, -1.0, -1.0))
_MODEL_STATS = ("min_x", "min_y", "min_z", "size_x", "size_y", "size_z", "diameter")
_MASK_PATTERN = "bop/frame-%08d.json"


def _require(condition, path, message):
    if not condition:
        raise ValueError(f"{path}: {message}")


def _numeric(value, path, name):
    _require(type(value) in (int, float), path, f"{name} must be finite")
    try:
        value = float(value)
    except OverflowError as error:
        raise ValueError(f"{path}: {name} must be finite") from error
    _require(math.isfinite(value), path, f"{name} must be finite")
    return value


def _integer(value, path, name, minimum, maximum):
    _require(type(value) is int and minimum <= value <= maximum, path,
             f"{name} must be an integer in [{minimum}, {maximum}]")
    return value


def _capture_file(root, name, suffix):
    _require(isinstance(name, str) and name, root, f"expected a capture-relative {suffix} path")
    relative = Path(name)
    _require(not relative.is_absolute() and not relative.anchor and ".." not in relative.parts
             and relative.suffix.lower() == suffix, root, f"invalid capture-relative path {name!r}")
    path = (root / relative).resolve(strict=True)
    _require(path.is_relative_to(root) and path.is_file(), root, f"path is outside the capture or not a file: {name!r}")
    return path


def _matrix(columns, path, name):
    _require(isinstance(columns, list) and len(columns) == 4 and
             all(isinstance(column, list) and len(column) == 4 for column in columns),
             path, f"{name} must contain four columns of four numbers")
    matrix = np.array([[_numeric(value, path, name) for value in column] for column in columns]).T
    rotation = matrix[:3, :3]
    _require(np.allclose(matrix[3], (0., 0., 0., 1.), atol=1e-8, rtol=0.) and
             np.allclose(rotation.T @ rotation, np.eye(3), atol=1e-6, rtol=0.) and
             math.isclose(np.linalg.det(rotation), 1., abs_tol=1e-6, rel_tol=0.),
             path, f"{name} must be a proper rigid homogeneous transform")
    return matrix


@dataclass(frozen=True)
class Model:
    identifier: int
    mesh: Path
    info: dict


@dataclass(frozen=True)
class Instance:
    identifier: int
    model_id: int
    world_from_model: np.ndarray


def _read_geometry(root, manifest_path, source):
    manifest = read_json_object(manifest_path)
    path = _capture_file(root, manifest.get("bopGeometry"), ".json") if "bopGeometry" in manifest else None
    _require(path is not None, manifest_path, 'capture has no BOP geometry. Record with "bop": true')
    geometry = read_json_object(path)
    _require(geometry.get("schema") == "container.bop-geometry" and
             type(geometry.get("version")) is int and geometry["version"] == 1,
             path, "expected container.bop-geometry version 1")
    _require(geometry.get("frameMaskPattern") == _MASK_PATTERN, path, f"expected {_MASK_PATTERN}")
    _require(isinstance(geometry.get("models"), list) and geometry["models"] and
             isinstance(geometry.get("instances"), list) and geometry["instances"],
             path, "expected nonempty models and instances")

    models = {}
    for row in geometry["models"]:
        _require(isinstance(row, dict), path, "expected a model object")
        model_id = _integer(row.get("modelId"), path, "modelId", 1, 999999)
        _require(model_id not in models, path, f"duplicate modelId {model_id}")
        model_mesh = _capture_file(root, row.get("mesh"), ".ply")
        source_info = row.get("modelsInfo")
        _require(isinstance(source_info, dict), path, f"model {model_id} is missing modelsInfo")
        info = {name: _numeric(source_info.get(name), path, name) for name in _MODEL_STATS}
        _require(all(info[name] >= 0. for name in ("size_x", "size_y", "size_z")) and
                 info["diameter"] > 0., path, f"model {model_id} has invalid dimensions")
        with model_mesh.open("rb") as stream:
            _require(stream.readline(32).rstrip() == b"ply" and stream.readline(32).rstrip() == b"format ascii 1.0",
                     model_mesh, "expected an ASCII PLY model in millimetres")
        models[model_id] = Model(model_id, model_mesh, info)

    instances = {}
    for row in geometry["instances"]:
        _require(isinstance(row, dict), path, "expected an instance object")
        instance_id = _integer(row.get("instanceId"), path, "instanceId", 1, 2**32 - 1)
        model_id = _integer(row.get("modelId"), path, "modelId", 1, 999999)
        _require(instance_id not in instances, path, f"duplicate instanceId {instance_id}")
        _require(model_id in models, path, f"instance {instance_id} refers to unknown model {model_id}")
        instances[instance_id] = Instance(instance_id, model_id,
                                          _matrix(row.get("worldFromModel"), path, "worldFromModel"))
    _require(instances.keys() == source.instance_classes.keys(), path,
             "BOP instances must match the calibrated label manifest exactly")
    _require({instance.model_id for instance in instances.values()} == models.keys(), path,
             "every exported model must be referenced by an instance")
    return [models[key] for key in sorted(models)], [instances[key] for key in sorted(instances)]


def _read_camera(frame, depth_scale):
    path = frame.image_path.with_suffix(".json")
    metadata = read_json_object(path)
    _require(metadata.get("pixelCenters") == "i+0.5,j+0.5" and
             metadata.get("worldFrame") == "REP-103 metres" and
             metadata.get("cameraAxes") == "+X right, +Y up, -Z forward" and
             metadata.get("matrixLayout") == "column-major", path, "unsupported camera coordinate conventions")
    distortion = metadata.get("distortion")
    if distortion is not None:
        _require(isinstance(distortion, dict) and distortion.get("model") == "Brown-Conrady" and
                 all(_numeric(distortion.get(key), path, key) == 0. for key in ("k1", "k2", "k3", "p1", "p2")),
                 path, "BOP requires undistorted pinhole captures")
    intrinsics = metadata["intrinsics"]
    fx, fy, cx, cy = (_numeric(intrinsics.get(key), path, key) for key in ("fx", "fy", "cx", "cy"))
    _require(fx > 0. and fy > 0., path, "focal lengths must be positive")
    # BOP projects to integer-coordinate pixel centres. The capture coordinates
    # run from the top-left image edge and give the first centre as (+.5,+.5).
    cx -= .5
    cy -= .5
    world_from_camera = _matrix(metadata.get("worldFromCamera"), path, "worldFromCamera")
    world_origin = world_from_camera[:3, 3]
    camera_from_world = _CAMERA_AXES @ world_from_camera[:3, :3].T
    row = {
        "cam_K": [fx, 0., cx, 0., fy, cy, 0., 0., 1.],
        "depth_scale": depth_scale,
        "cam_R_w2c": camera_from_world.ravel().tolist(),
        "cam_t_w2c": (-_MM_PER_METRE * (camera_from_world @ world_origin)).tolist(),
    }
    return row, world_origin, camera_from_world


def _write_gray_png(path, pixels, bit_depth):
    height, width = pixels.shape
    with path.open("xb") as stream:
        stream.write(b"\x89PNG\r\n\x1a\n")
        write_png_chunk(stream, b"IHDR", struct.pack(">IIBBBBB", width, height, bit_depth, 0, 0, 0, 0))
        encoder = zlib.compressobj()
        for row in pixels:
            if encoded := encoder.compress(b"\0" + row.tobytes()):
                write_png_chunk(stream, b"IDAT", encoded)
        write_png_chunk(stream, b"IDAT", encoder.flush())
        write_png_chunk(stream, b"IEND", b"")


def _write_rgbd(scene, source, frame, depth_scale):
    depth = np.empty((frame.height, frame.width), dtype=np.float64)

    def rgb_rows():
        for row, (red, green, blue, labels, depth_row) in enumerate(source.read_rgbd_rows(frame)):
            depth[row] = depth_row
            yield red, green, blue, labels

    filename = f"{frame.index:06d}.png"
    instance_ids = write_display_image(scene / "rgb" / filename, frame, rgb_rows())
    _require(np.isfinite(depth).all() and (depth >= 0.).all(), frame.image_path,
             "observed axial depth must be finite and nonnegative")
    values = np.rint(depth * (_MM_PER_METRE / depth_scale))
    _require(np.isfinite(values).all() and (values <= 65535).all(), frame.image_path,
             "depth does not fit uint16 at the requested --depth-scale")
    valid_depth = depth > 0.
    # Preserve the zero code for missing depth even for positive samples
    # smaller than half a quantization step.
    values = np.maximum(values, valid_depth).astype(">u2")
    _write_gray_png(scene / "depth" / filename, values, 16)
    return np.frombuffer(instance_ids, dtype=np.uint32).reshape(depth.shape), valid_depth


def _read_frame_masks(root, frame, instances):
    path = _capture_file(root, _MASK_PATTERN % frame.index, ".json")
    data = read_json_object(path)
    _integer(data.get("sampleIndex"), path, "sampleIndex", frame.index, frame.index)
    rows = data.get("masks")
    _require(isinstance(rows, list) and len(rows) == len(instances), path,
             "expected one isolated mask for every annotated occurrence")
    masks = {}
    for row in rows:
        _require(isinstance(row, dict), path, "expected a mask object")
        identifier = _integer(row.get("instanceId"), path, "instanceId", 1, 2**32 - 1)
        _require(identifier not in masks, path, f"duplicate mask for instance {identifier}")
        mask_path = _capture_file(root, row.get("mask"), ".bin")
        count = _integer(row.get("pxCountAll"), path, "pxCountAll", 0, 9 * frame.width * frame.height)
        bbox = row.get("bboxObj")
        _require(isinstance(bbox, list) and len(bbox) == 4 and all(type(value) is int for value in bbox),
                 path, f"invalid bboxObj for instance {identifier}")
        if count:
            x, y, w, h = bbox
            _require(-frame.width <= x <= x + w < 2 * frame.width and
                     -frame.height <= y <= y + h < 2 * frame.height and count <= (w + 1) * (h + 1),
                     path, f"bboxObj must enclose the full 3× canvas silhouette for instance {identifier}")
        else:
            _require(bbox == _EMPTY_BBOX, path, f"expected an empty bboxObj for instance {identifier}")
        masks[identifier] = mask_path, count, bbox
    _require(masks.keys() == {instance.identifier for instance in instances}, path,
             "isolated mask IDs differ from the annotated instance IDs")
    return masks


def _load_mask(path, shape):
    size = shape[0] * shape[1]
    byte_count = (size + 7) // 8
    with path.open("rb") as stream:
        packed = stream.read(byte_count + 1)
    _require(len(packed) == byte_count and (size % 8 == 0 or packed[-1] >> (size % 8) == 0),
             path, "isolated mask byte length or padding is invalid")
    return np.unpackbits(np.frombuffer(packed, dtype=np.uint8), bitorder="little", count=size).reshape(shape).astype(bool)


def _bbox(mask):
    ys, xs = np.nonzero(mask)
    return [int(xs.min()), int(ys.min()), int(xs.max() - xs.min()), int(ys.max() - ys.min())] if xs.size else _EMPTY_BBOX


def _masks_and_info(mask_entry, visible, valid_depth):
    path, count_all, bbox_all = mask_entry
    full = _load_mask(path, visible.shape)
    count_inside = int(full.sum())
    _require(count_all >= count_inside, path, "full 3× silhouette count is below the in-frame count")
    if count_inside:
        x, y, w, h = _bbox(full)
        _require(bbox_all[0] <= x and bbox_all[1] <= y and
                 bbox_all[0] + bbox_all[2] >= x + w and bbox_all[1] + bbox_all[3] >= y + h,
                 path, "full silhouette bounding box does not enclose the in-frame mask")

    extra = visible & ~full
    adjusted = int(extra.sum())
    if adjusted:
        # CPU isolated coverage and Vulkan can round a silhouette edge
        # differently. Correct only adjacent exact-ID hits.
        height, width = visible.shape
        padded = np.pad(full, 1)
        nearby = np.zeros_like(full)
        for dy in range(3):
            for dx in range(3):
                nearby |= padded[dy:dy + height, dx:dx + width]
        _require(np.all(nearby[extra]), path, "visible IDs extend beyond a one-pixel isolated silhouette edge")
        full |= extra
        count_all += adjusted
        bx, by, bw, bh = bbox_all
        x, y, w, h = _bbox(extra)
        left, top = min(bx, x), min(by, y)
        bbox_all = [left, top, max(bx + bw, x + w) - left, max(by + bh, y + h) - top]

    count_visible = int(visible.sum())
    return full, {
        "bbox_obj": bbox_all if count_visible else _EMPTY_BBOX,
        "bbox_visib": _bbox(visible),
        "px_count_all": count_all,
        "px_count_valid": int(np.count_nonzero(full & valid_depth)),
        "px_count_visib": count_visible,
        "visib_fract": count_visible / count_all if count_all else 0.0,
    }, adjusted


def _write_scene(scene, source, frames, root, instances, depth_scale, targets=None):
    for folder in ("rgb", "depth", "mask", "mask_visib"):
        (scene / folder).mkdir(parents=True)
    cameras, poses, poses_info = {}, {}, {}
    edge_adjustments = 0
    for frame in frames:
        camera, camera_origin, camera_from_world = _read_camera(frame, depth_scale)
        masks = _read_frame_masks(root, frame, instances)
        instance_ids, valid_depth = _write_rgbd(scene, source, frame, depth_scale)
        frame_poses, frame_info = [], []
        for gt_index, instance in enumerate(instances):
            world_from_model = instance.world_from_model
            rotation = camera_from_world @ world_from_model[:3, :3]
            position = _MM_PER_METRE * (camera_from_world @ (world_from_model[:3, 3] - camera_origin))
            frame_poses.append({"obj_id": instance.model_id, "cam_R_m2c": rotation.ravel().tolist(),
                                "cam_t_m2c": position.tolist()})
            visible = instance_ids == instance.identifier
            full, info, adjusted = _masks_and_info(masks[instance.identifier], visible, valid_depth)
            frame_info.append(info)
            edge_adjustments += adjusted
            filename = f"{frame.index:06d}_{gt_index:06d}.png"
            _write_gray_png(scene / "mask" / filename, full.astype(np.uint8) * 255, 8)
            _write_gray_png(scene / "mask_visib" / filename, visible.astype(np.uint8) * 255, 8)
        cameras[frame.index] = camera
        poses[frame.index] = frame_poses
        poses_info[frame.index] = frame_info
        if targets is not None:
            # BOP19 localization requests one estimate per occurrence with
            # at least ten percent of its full silhouette visible.
            counts = Counter(pose["obj_id"] for pose, info in zip(frame_poses, frame_info, strict=True)
                             if info["px_count_all"] and 10 * info["px_count_visib"] >= info["px_count_all"])
            targets.extend({"scene_id": 0, "im_id": frame.index, "obj_id": obj_id, "inst_count": count}
                           for obj_id, count in sorted(counts.items()))
    write_json(scene / "scene_camera.json", cameras)
    write_json(scene / "scene_gt.json", poses)
    write_json(scene / "scene_gt_info.json", poses_info)
    return edge_adjustments


def _write_dataset(staging, root, source, models, instances, depth_scale):
    model_dir = staging / "models"
    model_dir.mkdir()
    for model in models:
        shutil.copyfile(model.mesh, model_dir / f"obj_{model.identifier:06d}.ply")
    write_json(model_dir / "models_info.json", {model.identifier: model.info for model in models})
    splits = {}
    adjusted = 0
    targets = []
    for split in SPLITS:
        frames = [frame for frame in source.frames if frame.split == split]
        if frames:
            scene = staging / split / "000000"
            adjusted += _write_scene(scene, source, frames, root, instances, depth_scale,
                                     targets if split == "test" else None)
            splits[split] = {"sceneId": 0, "frameCount": len(frames)}
    if "test" in splits:
        write_json(staging / "test_targets_bop19.json", targets)
    instance_map = [{"instanceId": instance.identifier, "modelId": instance.model_id, "gtIndex": gt_index,
                     "semanticId": source.instance_classes[instance.identifier],
                     "className": source.class_names[source.instance_classes[instance.identifier]]}
                    for gt_index, instance in enumerate(instances)]
    receipt = {
        "schema": "container.bop-export", "version": 1, "sourceKind": source.source_kind,
        "frameCount": len(source.frames), "modelCount": len(models), "instanceCount": len(instances),
        "depthScaleMm": depth_scale, "splits": splits, "instances": instance_map,
        "visibility": "exact camera InstanceID",
        "silhouette": "isolated full 3x canvas including image truncation",
        "visibleEdgePixelsReconciled": adjusted,
    }
    if "test" in splits:
        receipt["localizationTargets"] = "test_targets_bop19.json"
    write_json(staging / "export.json", receipt)


def export_bop(dataset, output, splits=None, depth_scale=1.0):
    dataset = Path(dataset)
    manifest = (dataset if dataset.is_file() or dataset.name == "dataset.json" else dataset / "dataset.json").resolve()
    output = Path(output).absolute()
    target = output.parent.resolve() / output.name
    _require(not os.path.lexists(target), target, "output directory already exists")
    depth_scale = _numeric(depth_scale, target, "depth scale")
    _require(depth_scale > 0. and math.isfinite(_MM_PER_METRE / depth_scale), target,
             "depth scale must be positive and representable")
    source = load_recorded_dataset(manifest, None if splits is None else Path(splits))
    _require(source.source_kind == "gltf", manifest, "BOP export requires a mono labelled glTF capture")
    models, instances = _read_geometry(manifest.parent, manifest, source)
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".sensor-bop-", dir=target.parent) as work:
        staging = Path(work)
        _write_dataset(staging, manifest.parent, source, models, instances, depth_scale)
        # Reserve the target without clobbering another export. Publish its
        # completion marker only after every staged file is present.
        target.mkdir()
        for entry in sorted(staging.iterdir()):
            if entry.name != "export.json":
                entry.rename(target / entry.name)
        (staging / "export.json").rename(target / "export.json")
    return len(source.frames), len(models), len(instances)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path, help="recorded glTF camera directory or dataset.json")
    parser.add_argument("--output", required=True, type=Path, help="new directory for the BOP dataset")
    parser.add_argument("--splits", type=Path, help="optional JSON mapping of split names to sample indices")
    parser.add_argument("--depth-scale", type=float, default=1.0, help="millimetres per uint16 depth unit (default 1)")
    args = parser.parse_args(argv)
    try:
        frames, models, instances = export_bop(args.dataset, args.output, args.splits, args.depth_scale)
    except (OSError, ValueError) as error:
        print(f"BOP export failed: {error}", file=sys.stderr)
        return 1
    print(f"Exported {frames} frames, {models} models and {instances} instances to {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
