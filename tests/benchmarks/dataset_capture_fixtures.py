"""Deterministic glTF workloads for calibrated dataset capture benchmarks."""

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import struct


TICKS_PER_SECOND = 30
WORLD_FROM_CAMERA = ((0, -1, 0, 0), (0, 0, 1, 0), (-1, 0, 0, 0), (0, 0, 0, 1))
CLASS_IDS = (0xF0090021, 0xC7FF0001, 0xD0000043)
COLORS = ((1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0))
INSTANCE_ID_BASE = 0xE1000001
INSTANCING = "EXT_mesh_gpu_instancing"


@dataclass(frozen=True)
class Fixture:
    model: Path
    labels: Path
    camera: Path
    manifest: Path
    expected: dict

    def renderer_args(self, dataset: Path, timings: Path, *, validation: bool = False) -> list[str]:
        """Use the production offscreen path, including real output and native timings."""
        return [
            "--model", str(self.model), "--sensor-headless",
            "--render-technique", "deferred-raster", "--display-mode", "lit", "--msaa", "1", "--no-taa", "--no-bloom",
            "--no-ray-query", "--no-ddgi", "--sky", "plain", "--sky-horizon", "0", "0", "0",
            "--sky-zenith", "0", "0", "0", "--sky-ground", "0", "0", "0", "--environment-intensity", "0",
            "--directional-intensity", "0", "--bounce-intensity", "0",
            "--sensor-camera", str(self.camera), "--sensor-gltf-labels", str(self.labels), "--sensor-normals",
            "--sensor-output", str(dataset.resolve()), "--sensor-benchmark", str(timings.resolve()),
            "--validation" if validation else "--no-validation",
        ]


@dataclass(frozen=True)
class Panel:
    name: str
    edges: tuple[int, int, int, int]
    depth: float
    material: int
    instance_id: int

    @property
    def class_id(self) -> int:
        return CLASS_IDS[self.material] if self.instance_id else 0

    def transform(self, intrinsics: dict) -> tuple[list[float], list[float]]:
        left, top, right, bottom = self.edges
        fx, fy, cx, cy = (intrinsics[key] for key in ("fx", "fy", "cx", "cy"))
        # The glTF camera looks along -Z. Image coordinates start at the top-left edge.
        return ([((left + right) / 2 - cx) * self.depth / fx,
                 (cy - (top + bottom) / 2) * self.depth / fy, -self.depth],
                [(right - left) * self.depth / fx, (bottom - top) * self.depth / fy, 1.0])

    def probe(self) -> dict:
        left, top, right, bottom = self.edges
        return {"name": self.name, "x": (left + right) // 2, "y": (top + bottom) // 2,
                "instanceId": self.instance_id, "classId": self.class_id, "depthMeters": self.depth,
                "normal": [-1, 0, 0], "rgb": list(COLORS[self.material])}


def _panels(name: str, width: int, height: int) -> list[Panel]:
    if name == "small":
        positions = ((.10, .20, .49, .80), (.53, .19, .90, .53), (.59, .62, .85, .85), (.35, .37, .55, .58))
        return [Panel(label, (int(x0 * width), int(y0 * height), int(x1 * width), int(y1 * height)), depth, material,
                      INSTANCE_ID_BASE + material if material < len(CLASS_IDS) else 0)
                for material, ((x0, y0, x1, y1), label, depth) in enumerate(zip(
                    positions, ("Red panel", "Green panel", "Blue panel", "Unlabelled occluder"),
                    (2.5, 3.25, 4.5, 1.5), strict=True))]

    columns, rows = min(32, width // 10), min(24, height // 10)
    panels = []
    for row in range(rows):
        for column in range(columns):
            x0, x1 = column * width // columns, (column + 1) * width // columns
            y0, y1 = row * height // rows, (row + 1) * height // rows
            mx, my = max(1, (x1 - x0) // 10), max(1, (y1 - y0) // 10)
            color = (row + column) % len(CLASS_IDS)
            number = row * columns + column
            panels.append(Panel(f"Tile {number + 1}", (x0 + mx, y0 + my, x1 - mx, y1 - my),
                                (2.0, 3.0, 4.5)[color], color, INSTANCE_ID_BASE + number))
    return panels


def _write_json(path: Path, value: dict) -> None:
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8", newline="\n")


def _fingerprint(path: Path) -> dict:
    data = path.read_bytes()
    return {"sha256": hashlib.sha256(data).hexdigest(), "byteSize": len(data)}


def _write_scene(model: Path, panels: list[Panel], intrinsics: dict, *, instanced: bool) -> dict:
    data = bytearray()
    views, accessors, nodes, instances = [], [], [], []

    def accessor(values, *, indices=False, bounds=False):
        data.extend(bytes(-len(data) % 4))
        offset = len(data)
        flat = values if indices else [number for vector in values for number in vector]
        data.extend(struct.pack(f"<{len(flat)}{'H' if indices else 'f'}", *flat))
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data) - offset}
        if indices:
            view["target"] = 34963
        item = {"bufferView": len(views), "componentType": 5123 if indices else 5126,
                "count": len(values), "type": "SCALAR" if indices else "VEC3"}
        if bounds:
            axes = tuple(zip(*values, strict=True))
            item.update({"min": list(map(min, axes)), "max": list(map(max, axes))})
        views.append(view)
        accessors.append(item)
        return len(accessors) - 1

    quad = [(-.5, -.5, 0), (.5, -.5, 0), (.5, .5, 0), (-.5, .5, 0)]
    attributes = {"POSITION": accessor(quad, bounds=True), "NORMAL": accessor([(0, 0, 1)] * len(quad))}
    indices = accessor((0, 1, 2, 0, 2, 3), indices=True)
    colors = COLORS[:len(CLASS_IDS)] if instanced else COLORS
    meshes = [{"primitives": [{"attributes": attributes, "indices": indices, "material": i}]}
              for i in range(len(colors))]
    materials = [{"emissiveFactor": color, "pbrMetallicRoughness": {
        "baseColorFactor": [0, 0, 0, 1], "metallicFactor": 0, "roughnessFactor": 1}} for color in colors]

    if instanced:
        for mesh, label in enumerate(("Red", "Green", "Blue")):
            group = [panel for panel in panels if panel.material == mesh]
            translations, scales = zip(*(panel.transform(intrinsics) for panel in group), strict=True)
            nodes.append({"name": f"{label} tile instances", "mesh": mesh, "extensions": {
                INSTANCING: {"attributes": {"TRANSLATION": accessor(translations), "SCALE": accessor(scales)}}}})
            instances.extend({"nodeIndex": mesh, "instanceIndex": i, "instanceId": panel.instance_id,
                              "semanticId": panel.class_id} for i, panel in enumerate(group))
    else:
        for panel in panels:
            translation, scale = panel.transform(intrinsics)
            index = len(nodes)
            nodes.append({"name": panel.name, "mesh": panel.material, "translation": translation, "scale": scale})
            if panel.instance_id:
                instances.append({"nodeIndex": index, "instanceIndex": None, "instanceId": panel.instance_id,
                                  "semanticId": panel.class_id})

    binary = model.with_suffix(".bin")
    binary.write_bytes(data)
    gltf = {"asset": {"version": "2.0", "generator": "Container dataset capture benchmark"}, "scene": 0,
            "scenes": [{"nodes": list(range(len(nodes)))}], "nodes": nodes, "meshes": meshes, "materials": materials,
            "buffers": [{"uri": binary.name, "byteLength": len(data)}], "bufferViews": views, "accessors": accessors}
    if instanced:
        gltf.update({"extensionsUsed": [INSTANCING], "extensionsRequired": [INSTANCING]})
    _write_json(model, gltf)
    return {"schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0,
            "source": {"primary": _fingerprint(model), "dependencies": [{"path": binary.name, **_fingerprint(binary)}],
                       "metersPerSourceUnit": 1.0, "sceneIndex": 0},
            "classes": [{"semanticId": identifier, "name": name} for identifier, name in
                        zip(CLASS_IDS, ("Red", "Green", "Blue"), strict=True)], "instances": instances}


def write_fixture(directory: Path, name: str, width: int, height: int, warmup: int, samples: int) -> Fixture:
    """Author a small labelled panel scene or a tiled scene with shared GPU instances."""
    if name not in ("small", "multi-instance"):
        raise ValueError(f"Unknown dataset capture fixture: {name}")
    if not (32 <= width <= 8192 and 24 <= height <= 8192 and width * height <= 8_388_608):
        raise ValueError("Fixture requires at least 32 × 24 pixels and must fit the sensor camera extent limits")
    if warmup < 0 or samples < 1 or warmup + samples > 1024:
        raise ValueError("Fixture requires one or more measured samples and at most 1024 total camera frames")

    directory = directory.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    model, labels, camera, manifest = (directory / filename for filename in
                                       ("scene.gltf", "labels.json", "camera.json", "fixture.json"))
    intrinsics = {"width": width, "height": height, "fx": .83 * width, "fy": .91 * height,
                  "cx": .51 * width, "cy": .47 * height, "nearMeters": .1, "farMeters": 8.0}
    panels = _panels(name, width, height)
    sidecar = _write_scene(model, panels, intrinsics, instanced=name == "multi-instance")
    _write_json(labels, sidecar)
    total = warmup + samples
    rate = 1000 * TICKS_PER_SECOND
    _write_json(camera, {"schema": "container.sensor-camera", "version": 1, "intrinsics": intrinsics,
                         "worldFromCamera": WORLD_FROM_CAMERA, "timing": {"firstTick": 0, "lastTick": total - 1,
                         "ticksPerSecond": TICKS_PER_SECOND, "framesPerSecondMilliHz": rate}})

    # Pixel centers lie strictly inside the analytic rectangle at each probe.
    # With a static calibrated pose this contract applies to every captured frame.
    probes = [{"name": "Background", "x": 0, "y": 0, "instanceId": 0, "classId": 0,
               "depthMeters": 0, "normal": [0, 0, 0], "rgb": [0, 0, 0]}]
    probes.extend(panel.probe() for panel in panels)
    expected = {"schema": "container.dataset-capture-fixture", "version": 1, "name": name,
                "intrinsics": intrinsics, "worldFromCamera": [list(column) for column in WORLD_FROM_CAMERA],
                "normalSpace": "REP-103 world", "sceneSource": sidecar["source"],
                "ticksPerSecond": TICKS_PER_SECOND, "framesPerSecondMilliHz": rate, "ticks": list(range(total)),
                "frameCount": total, "warmupFrames": warmup, "measuredFrames": samples,
                "instanceCount": len(sidecar["instances"]), "probes": probes}
    _write_json(manifest, expected)
    return Fixture(model, labels, camera, manifest, expected)
