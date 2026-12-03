"""Render detector-training images and modal boxes from official T-LESS CADs."""

import argparse
from collections import Counter
from dataclasses import dataclass
import json
import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile

import numpy as np

from export_sensor_annotations import write_display_image, write_json
from sensor_annotation_formats import category_mapping, frame_annotations
from sensor_annotation_source import load_recorded_dataset
from sensor_capture_recipe import fingerprint
from tless_detector_mesh import Scene, cube_triangles, load_cad


@dataclass(frozen=True)
class Profile:
    lighting: str
    background: str
    backdrop: tuple[float, float, float]
    direction: tuple[float, float, float]
    color: tuple[float, float, float]
    intensity: float
    ambient: float
    pitch: float


PROFILES = (
    Profile("neutral-fill", "blue-gray", (.08, .13, .20), (.55, .82, .35), (1, .99, .94), 2.4, .45, .28),
    Profile("warm-side", "warm-gray", (.21, .14, .09), (-.8, .47, .4), (1, .80, .62), 3.1, .2, .37),
    Profile("cool-low", "charcoal", (.025, .04, .045), (.47, .43, -.76), (.70, .83, 1), 2.1, .35, .19),
)
TICK_HZ = 30


@dataclass(frozen=True)
class View:
    layout: int
    angle: int
    with_occluders: bool
    instances: dict[int, int]
    position: tuple[float, float, float]
    yaw: float


def load_classes(path):
    document = json.loads(path.read_bytes())
    rows = document.get("classes") if isinstance(document, dict) else document
    if not isinstance(rows, list) or not rows:
        raise ValueError("classes must contain a nonempty array of T-LESS objects")
    if any(not isinstance(row, dict) or type(row.get("id")) is not int or not 1 <= row["id"] <= 30 or
           not isinstance(row.get("name"), str) or not row["name"].strip() for row in rows):
        raise ValueError("each T-LESS class requires an id in 1..30 and a name")
    if len({row["id"] for row in rows}) != len(rows):
        raise ValueError("duplicate T-LESS class id")
    return [{"id": row["id"], "name": row["name"]} for row in sorted(rows, key=lambda row: row["id"])]


def build_scene(directory, models, classes, seed):
    directory.mkdir()
    scene = Scene()
    cad = {}
    model_receipts = []
    for row in classes:
        path = models / f"obj_{row['id']:06d}.ply"
        triangles = load_cad(path)
        span = np.ptp(triangles.reshape(-1, 3), axis=0)
        cad[row["id"]] = scene.geometry(triangles), span
        model_receipts.append({"classId": row["id"], "file": path.name, **fingerprint(path)})

    size = max(float(span.max()) for _, span in cad.values())
    clipping = max(1.5, 10 * size)
    separation = 2.5 * clipping
    rng = random.Random(seed)
    cube = scene.geometry(cube_triangles())
    resin = [scene.material(f"CAD surface {i + 1}", color, roughness, metallic)
             for i, (color, roughness, metallic) in enumerate((
                 ((.36, .34, .31), .65, .025), ((.58, .60, .61), .49, .08), ((.22, .23, .24), .76, .0),
                 ((.48, .47, .43), .55, .035))) ]
    surfaces = [scene.material(name, color) for name, color in (
        ("Neutral table", (.26, .26, .25)), ("Graphite table", (.13, .15, .16)),
        ("Green worktop", (.20, .24, .20)), ("Warm worktop", (.32, .27, .22)))]
    distractors = [scene.material("Opaque wood", (.37, .22, .12)), scene.material("Opaque blue" , (.12, .23, .36))]
    layout_count = max(4, math.ceil(len(classes) / 3))
    labels, cells = [], {}
    for layout in range(layout_count):
        objects = []
        for slot in range(3):
            class_row = classes[(layout * 3 + slot) % len(classes)]
            geometry, span = cad[class_row["id"]]
            local = ((slot - 1) * 1.24 * size, float(span[1]) / 2,
                     rng.uniform(-.26, .26) * size + (.23 * size if slot == 1 else 0))
            objects.append((class_row, geometry, rng.choice(resin), local, rng.uniform(-math.pi, math.pi)))
        floor = surfaces[layout % len(surfaces)]
        for blocked in (False, True):
            index = 2 * layout + int(blocked)
            x = separation * index
            scene.node(f"Table {index}", cube, floor, (x, -.12 * size, 0), (7.2 * size, .24 * size, 6 * size))
            slots = {}
            for slot, (row, geometry, material, (ox, oy, oz), yaw) in enumerate(objects):
                node = scene.node(f"Cell {index} / {row['name']} / {slot + 1}", geometry, material,
                                  (x + ox, oy, oz), yaw=yaw)
                instance = 0xD0000001 + index * 3 + slot
                slots[instance] = slot
                labels.append({"nodeIndex": node, "instanceIndex": None, "instanceId": instance, "semanticId": row["id"]})
            if blocked:
                scene.node(f"Front occluder {index}", cube, distractors[0],
                           (x - .68 * size, .42 * size, 1.04 * size), (.8 * size, .84 * size, .30 * size), yaw=.28)
                scene.node(f"Rear occluder {index}", cube, distractors[1],
                           (x + .63 * size, .30 * size, -1.02 * size), (.75 * size, .60 * size, .32 * size), yaw=-.41)
            cells[layout, blocked] = x, slots
    model = directory / "scene.gltf"
    binary = scene.write(model)
    label_file = directory / "labels.json"
    write_json(label_file, {"schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0,
                            "source": {"primary": fingerprint(model), "sceneIndex": 0, "metersPerSourceUnit": 1,
                                       "dependencies": [{"path": binary.name, **fingerprint(binary)}]},
                            "classes": [{"semanticId": row["id"], "name": row["name"]} for row in classes],
                            "instances": labels})
    return model, label_file, size, clipping, cells, model_receipts


def views_for_profile(cells, size, pitch, view_count, seed):
    rng = random.Random(seed)
    views = []
    for layout in range(len(cells) // 2):
        phase = rng.uniform(-math.pi, math.pi)
        for angle in range(view_count):
            yaw = phase + 2 * math.pi * angle / view_count + rng.uniform(-.14, .14)
            distance = size * rng.uniform(4.5, 5.7)
            horizontal = distance * math.cos(pitch)
            height = size * rng.uniform(.26, .42) + distance * math.sin(pitch)
            forward_offset = size * rng.uniform(-.13, .13)
            left_offset = size * rng.uniform(-.23, .23)
            for blocked in (False, True):
                cell_x, slots = cells[layout, blocked]
                # glTF +X is REP-103 right. Position the base so its optical axis meets the cell.
                position = (forward_offset - horizontal * math.cos(yaw),
                            -cell_x + left_offset - horizontal * math.sin(yaw), height)
                views.append(View(layout, angle, blocked, slots, position, yaw))
    return views


def record_profile(args, directory, model, labels, size, clipping, cells, profile, profile_index, output):
    directory.mkdir()
    views = views_for_profile(cells, size, profile.pitch, args.views, args.seed + 104729 * (profile_index + 1))
    camera, trajectory = directory / "camera.json", directory / "trajectory.json"
    focal = args.width * .88
    write_json(camera, {"schema": "container.sensor-camera", "version": 1,
                        "intrinsics": {"width": args.width, "height": args.height, "fx": focal, "fy": focal,
                                       "cx": args.width / 2, "cy": args.height / 2,
                                       "nearMeters": .12 * size, "farMeters": clipping},
                        "baseFromCamera": {"rpy": [0, profile.pitch, 0]},
                        "timing": {"ticksPerSecond": TICK_HZ, "framesPerSecondMilliHz": 1000 * TICK_HZ,
                                   "firstTick": 0, "lastTick": len(views) - 1}})
    write_json(trajectory, {"schema": "container.bim-robotics-simulation", "version": 1,
                            "coordinateConvention": "ROS REP-103", "ticksPerSecond": TICK_HZ,
                            "history": [{"tick": tick, "seconds": tick / TICK_HZ, "base": {
                                "position": view.position, "yaw": view.yaw}} for tick, view in enumerate(views)]})

    with tempfile.TemporaryDirectory(prefix="raw-capture-", dir=directory) as work:
        dataset = Path(work) / "frames"
        command = [str(args.renderer), "--model", str(model), "--sensor-headless", "--sensor-camera", str(camera),
                   "--sensor-gltf-labels", str(labels), "--sensor-trajectory", str(trajectory),
                   "--sensor-output", str(dataset), "--sensor-benchmark", str(directory / "timings.json"),
                   "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi",
                   "--no-ray-query", "--sky", "gradient", "--background-color", *map(str, profile.backdrop),
                   "--directional-direction", *map(str, profile.direction), "--directional-color", *map(str, profile.color),
                   "--directional-intensity", str(profile.intensity), "--environment-intensity", str(profile.ambient),
                   "--validation" if args.validation else "--no-validation"]
        print(f"Rendering {len(views)} views with {profile.lighting} lighting", flush=True)
        log_path = directory / "renderer.log"
        with log_path.open("xb") as log:
            completed = subprocess.run(command, cwd=args.renderer.parent, stdin=subprocess.DEVNULL, stdout=log,
                                       stderr=subprocess.STDOUT, timeout=args.timeout,
                                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if completed.returncode:
            raise ValueError(f"renderer exited {completed.returncode}; see {log_path}")
        source = load_recorded_dataset(dataset)
        manifest = json.loads((dataset / "dataset.json").read_bytes())
        report = json.loads((directory / "timings.json").read_bytes())
        if report.get("captureTarget") != "offscreen" or len(source.frames) != len(views):
            raise ValueError(f"incomplete scheduled offscreen capture for {profile.lighting}")
        write_json(directory / "dataset.json", manifest)
        return export_profile(source, views, profile, output)


def export_profile(source, views, profile, output):
    categories = category_mapping(source.class_names)
    clear_areas = {}
    records, hashes = [], set()
    observed_losses = 0
    for frame, view in zip(source.frames, views, strict=True):
        tag = "occluders" if view.with_occluders else "clear"
        identifier = f"{profile.lighting}-{view.layout:02d}-{view.angle:02d}-{tag}"
        relative = f"rgb/{identifier}.png"
        png = output / relative
        ids = write_display_image(png, frame, source.read_rows(frame))
        annotations, _ = frame_annotations(ids, frame.width, frame.height, source.instance_classes, categories, 1, 1)
        boxes, visible_areas = [], {}
        for annotation in annotations:
            instance = annotation["instance_id"]
            if instance not in view.instances:
                raise ValueError(f"{identifier} unexpectedly sees a different capture cell")
            x, y, width, height = annotation["bbox"]
            boxes.append({"classId": source.instance_classes[instance], "xyxy": [x, y, x + width, y + height]})
            visible_areas[view.instances[instance]] = annotation["area"]
        key = view.layout, view.angle
        condition = "clear"
        if view.with_occluders:
            lost = any(area - visible_areas.get(slot, 0) > max(8, area * .02) for slot, area in clear_areas[key].items())
            observed_losses += lost
            condition = "occluded" if lost else "occluders-present"
        else:
            clear_areas[key] = visible_areas
        records.append({"id": identifier, "file": relative, "group": f"synthetic-layout-{view.layout:02d}",
                        "width": frame.width, "height": frame.height, "boxes": boxes,
                        "conditions": {"lighting": profile.lighting, "background": profile.background,
                                       "occlusion": condition}})
        hashes.add(fingerprint(png)["sha256"])
    return records, hashes, observed_losses


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("models", "classes", "renderer", "output"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=465)
    parser.add_argument("--views", type=int, default=8, help="camera angles per layout and lighting profile")
    parser.add_argument("--width", type=int, default=448)
    parser.add_argument("--height", type=int, default=336)
    parser.add_argument("--timeout", type=int, default=240, help="renderer timeout in seconds per lighting profile")
    parser.add_argument("--validation", action="store_true", help="enable Vulkan validation")
    args = parser.parse_args(argv)
    if not (1 <= args.views <= 32 and 64 <= args.width <= 8192 and 64 <= args.height <= 8192 and
            args.width * args.height <= 8_388_608 and args.timeout > 0):
        parser.error("require 1..32 views, a valid sensor extent of at least 64 × 64, and positive timeout")
    try:
        args.models, args.classes, args.renderer = (path.resolve(strict=True) for path in
                                                    (args.models, args.classes, args.renderer))
        output = args.output.resolve()
        output.mkdir(parents=True, exist_ok=False)
        (output / "rgb").mkdir()
        classes = load_classes(args.classes)
        model, labels, size, clipping, cells, cad = build_scene(output / "scene", args.models, classes, args.seed)
        images, digests = [], set()
        losses = 0
        for index, profile in enumerate(PROFILES):
            capture, hashes, lost = record_profile(args, output / profile.lighting, model, labels, size, clipping, cells,
                                                   profile, index, output)
            images.extend(capture)
            digests.update(hashes)
            losses += lost
        quality = Counter(box["classId"] for image in images for box in image["boxes"])
        if set(quality) != {row["id"] for row in classes} or losses == 0:
            raise ValueError("capture failed to expose every selected class and a measured change from added occluders")
        if args.views >= 8 and len(digests) < 160:
            raise ValueError("capture produced fewer than 160 distinct RGB images")
        write_json(output / "capture.json", {"schema": "container.tless-detector-capture", "version": 1,
                   "cad": cad, "seed": args.seed, "frameCount": len(images), "distinctRgbCount": len(digests),
                   "measuredOcclusionFrames": losses, "classBoxCounts": dict(sorted(quality.items())),
                   "boxConvention": "visible UINT InstanceID bounds, top-left XYXY with exclusive maxima"})
        write_json(output / "synthetic-train.json", {"schema": "container.detector-transfer-dataset", "version": 1,
                   "classes": classes, "images": images})
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        print(f"T-LESS synthetic capture: {error}", file=sys.stderr)
        return 1
    print(f"Rendered {len(images)} images ({len(digests)} distinct), {sum(quality.values())} visible boxes, "
          f"{losses} frames with measured occlusion: {output / 'synthetic-train.json'}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
