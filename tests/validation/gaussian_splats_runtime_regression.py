"""Validate static Gaussian splat import, projection, mixing, and scene lifetime."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import gzip
import json
import math
import os
from pathlib import Path
import re
from shutil import copyfile
import struct
import subprocess
import tempfile
from time import perf_counter

import numpy as np

from bim_floor_plan_runtime_regression import panel
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command, require
from gltf_accessor_runtime_regression import Asset, decode_accessor, load_asset
from gltf_merge_runtime_regression import portable_copy
from graphics_concurrency_benchmark import file_identity, stats
from msaa_attachment_capabilities_runtime_regression import (
    VALIDATION, layer_environment, layer_files, verify_layers,
)


WIDTH, HEIGHT = 480, 360
DISTANCE, FOV = 6., math.radians(45)
SH0, SH1 = .28209479177387814, .4886025119029199
EXT = "KHR_gaussian_splatting"
LINEAR, SRGB = "lin_rec709_display", "srgb_rec709_display"
GPU_OPT_IN = "CONTAINER_RUN_GPU_GAUSSIAN_SPLATS"
PERF_COUNTS = (10_000, 100_000)
TECHNIQUES = ("forward-raster", "deferred-raster")
ZERO = (0., 0., 0.)
ELLIPSE_NODE = dict(translation=[.13, .04, 0.], scale=[1.2, .86, 1.])
FOOTPRINT_EXTENTS = ((192, 144), (256, 192))
FOOTPRINT_SUPERSAMPLE = 4
FOOTPRINT_POSES = 9


@dataclass(frozen=True)
class Splat:
    position: tuple[float, float, float]
    scale: tuple[float, float, float]
    color: tuple[float, float, float]
    opacity: float = .85
    angle: float = 0.
    sh1_z: tuple[float, float, float] = ZERO

    @property
    def rotation(self):
        return (0., 0., math.sin(self.angle / 2), math.cos(self.angle / 2))

    @property
    def dc(self):
        return tuple((value - .5) / SH0 for value in self.color)


ELLIPSE = Splat((-1.30, .94, 0.), (.36, .088, .14), (.88, .48, .10), angle=math.radians(34))
NEAR = Splat((0., .10, .53), (.30, .29, .17), (.87, .05, .055), .78)
FAR = Splat((0., .10, -.48), (.30, .29, .17), (.045, .11, .86), .82)
HARMONIC = Splat((-1.52, -1.12, 0.), (.23, .23, .14), (.50, .50, .50), .90,
                 sh1_z=(.56, -.39, .085))
MESH_SPLAT = Splat((1.46, .97, 0.), (.285, .275, .16), (.89, .77, .075), .89)
BIM_SPLAT = Splat((1.53, -1.00, 0.), (.28, .28, .16), (.09, .73, .89), .90)
GRAY = Splat((-.98, -.05, .12), (.12, .12, .10), (.50, .38, .24), .92)
CONTROLS = (ELLIPSE, NEAR, FAR, HARMONIC, MESH_SPLAT, BIM_SPLAT, GRAY)
MESH_BOUNDS = (1.06, .52, 1.35, 1.24)
BIM_BOUNDS = (1.08, -1.41, 1.39, -.62)
OCCLUDER_Z = .70
SILHOUETTE = Splat((0., -28.5 * 2 * DISTANCE * math.tan(FOV / 2) / FOOTPRINT_EXTENTS[0][1], 0.),
                  (.36, .007, .003), (.92, .35, .13), opacity=.92)


def save(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def glb(asset, path):
    asset.model["buffers"] = [dict(byteLength=len(asset.data))]
    document = json.dumps(asset.model, separators=(",", ":"), allow_nan=False).encode()
    document += b" " * (-len(document) % 4)
    data = bytes(asset.data) + b"\0" * (-len(asset.data) % 4)
    path.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(document) + len(data)) +
                     struct.pack("<I4s", len(document), b"JSON") + document +
                     struct.pack("<I4s", len(data), b"BIN\0") + data)


def add_splat_field(asset, name, points, transform=None, *, color_space=LINEAR, kernel="ellipse"):
    attributes = {
        "POSITION": asset.accessor("VEC3", [s.position for s in points]),
        f"{EXT}:SCALE": asset.accessor("VEC3", [s.scale for s in points]),
        f"{EXT}:ROTATION": asset.accessor("VEC4", [s.rotation for s in points]),
        f"{EXT}:OPACITY": asset.accessor("SCALAR", [s.opacity for s in points]),
        f"{EXT}:SH_DEGREE_0_COEF_0": asset.accessor("VEC3", [s.dc for s in points]),
    }
    if any(s.sh1_z != ZERO for s in points):
        for i in range(3):
            attributes[f"{EXT}:SH_DEGREE_1_COEF_{i}"] = asset.accessor(
                "VEC3", [s.sh1_z if i == 1 else ZERO for s in points])
    primitive = dict(mode=0, attributes=attributes, extensions={EXT: dict(
        kernel=kernel, colorSpace=color_space, projection="perspective", sortingMethod="cameraDistance")})
    model = asset.model
    result = len(model["nodes"])
    model["nodes"].append(dict(name=name, mesh=len(model["meshes"]), **(transform or {})))
    model["meshes"].append(dict(primitives=[primitive]))
    return result


def write_gltf(path, *, color_space=LINEAR, mixed=True, kernel="ellipse", attach_occluder=False):
    asset = Asset()
    model = asset.model
    model["nodes"] = []
    model["extensionsUsed"] = [EXT]
    model["extensionsRequired"] = [EXT]
    model["cameras"] = [dict(type="perspective", perspective=dict(yfov=FOV, znear=.075, zfar=25.))]

    def field(name, points, transform=None):
        return add_splat_field(asset, name, points, transform, color_space=color_space, kernel=kernel)

    nodes = dict(ellipse=field("Rotated anisotropic Gaussian", [ELLIPSE], ELLIPSE_NODE if mixed else None),
                 near=field("Near red Gaussian", [NEAR]),
                 far=field("Far blue Gaussian", [FAR]),
                 harmonics=field("Directional SH Gaussian", [HARMONIC]),
                 detail=field("Occlusion and color probes", [MESH_SPLAT, BIM_SPLAT, GRAY]))
    if mixed:
        l, b, r, t = MESH_BOUNDS
        z = OCCLUDER_Z
        primitive = dict(
            attributes=dict(POSITION=asset.accessor("VEC3", [(l, b, z), (r, b, z), (r, t, z), (l, t, z)]),
                            NORMAL=asset.accessor("VEC3", [(0, 0, 1)] * 4)),
            indices=asset.accessor("SCALAR", [0, 1, 2, 0, 2, 3], 5123, indices=True), material=0)
        model["extensionsUsed"].append("KHR_materials_unlit")
        model["materials"].append(dict(doubleSided=True, pbrMetallicRoughness=dict(baseColorFactor=[.08, .47, .18, 1.]),
                                       extensions={"KHR_materials_unlit": {}}))
        if attach_occluder:
            model["meshes"][model["nodes"][nodes["ellipse"]]["mesh"]]["primitives"].append(primitive)
        else:
            nodes["mesh"] = len(model["nodes"])
            model["nodes"].append(dict(name="Solid depth occluder", mesh=len(model["meshes"])))
            model["meshes"].append(dict(primitives=[primitive]))
    nodes["front"] = len(model["nodes"])
    model["nodes"].append(dict(name="Front orbit camera", camera=0, translation=[0, 0, DISTANCE]))
    nodes["back"] = len(model["nodes"])
    model["nodes"].append(dict(name="Rear orbit camera", camera=0, translation=[0, 0, -DISTANCE],
                               rotation=[0., 1., 0., 0.]))
    model["scenes"][0]["nodes"] = list(range(len(model["nodes"])))
    if path.suffix == ".glb":
        glb(asset, path)
    else:
        asset.write(path)
    return nodes


def write_ply(path, points, *, degree1, count_override=None):
    names = ["x", "y", "z", "nx", "ny", "nz", "f_dc_0", "f_dc_1", "f_dc_2"]
    if degree1:
        names.extend(f"f_rest_{i}" for i in range(9))
    names.extend(("opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"))
    header = ["ply", "format binary_little_endian 1.0",
              f"element vertex {len(points) if count_override is None else count_override}"]
    header.extend(f"property float {name}" for name in names)
    header.append("end_header")
    record = struct.Struct("<" + "f" * len(names))
    with path.open("wb") as stream:
        stream.write(("\n".join(header) + "\n").encode("ascii"))
        for splat in points:
            x, y, z, w = splat.rotation
            rest = [v for coefficient in splat.sh1_z for v in (0., coefficient, 0.)] if degree1 else []
            stream.write(record.pack(*splat.position, *ZERO, *splat.dc, *rest,
                                     math.log(splat.opacity / (1 - splat.opacity)),
                                     *(math.log(value) for value in splat.scale), w, x, y, z))


def performance_points(count):
    columns = math.ceil(math.sqrt(1.28 * count))
    rows = math.ceil(count / columns)
    scale = (2.6 / columns, 1.9 / rows, .045)
    result = []
    for index in range(count):
        x, y = (index % columns) / (columns - 1), (index // columns) / (rows - 1)
        red = .32 + .4 * x
        green = .34 + .42 * y
        blue = .44 + .16 * math.sin(6.7 * x + 5.3 * y)
        result.append(Splat((4.9 * (x - .5), 3.55 * (y - .5), ((index * 37) % 11 - 5) * .009),
                            scale, (red, green, blue), .65, angle=.7 * x))
    return result


def write_footprint_fixture(output):
    # Separate the thin silhouette from the textured field so measuring edge
    # spread cannot count the neighboring splats or their compositing order.
    points = [
        Splat((-2.18 + .117 * x, .41 + .118 * y + .003 * ((x + y) % 3), 0.),
              (.026 + .004 * (y % 2), .006 + .001 * (x % 3), .005),
              (.83, .68, .25) if (x + y) % 2 else (.25, .78, .89),
              opacity=.85, angle=(.12 + .28 * (x % 3)) * (-1 if y % 2 else 1))
        for y in range(13) for x in range(38)
    ]
    points.append(SILHOUETTE)
    asset = Asset()
    asset.model.update(nodes=[], extensionsUsed=[EXT], extensionsRequired=[EXT])
    node = add_splat_field(asset, "Fine texture and isolated silhouette", points)
    asset.model["scenes"][0]["nodes"] = [node]
    path = output / "pixel-footprint.glb"
    glb(asset, path)
    return path, len(points)


def write_fixtures(output):
    mixed = output / "spatial-controls.glb"
    srgb = output / "equivalent-srgb.gltf"
    ply = output / "graphdeco-controls.ply"
    bim = output / "occluder.bim"
    unsupported = output / "unsupported-kernel.gltf"
    corrupt = output / "truncated.ply"
    oversized = output / "oversized.ply"
    mixed_nodes = write_gltf(mixed)
    srgb_nodes = write_gltf(srgb, color_space=SRGB, mixed=False)
    write_ply(ply, CONTROLS, degree1=True)
    save(bim, dict(schema_version="1.1.0", meshes=[panel(1, BIM_BOUNDS, OCCLUDER_Z)], elements=[
        dict(mesh_id=1, guid="0000000000000000000048", type="IfcWall", storeyName="Splat occlusion",
             color=dict(r=196, g=34, b=88, a=255))]))
    write_gltf(unsupported, kernel="unsupported_fixture_kernel")
    write_ply(corrupt, [ELLIPSE], degree1=False, count_override=2)
    write_ply(oversized, [ELLIPSE], degree1=False)
    payload = oversized.read_bytes()
    header, body = payload.split(b"end_header\n", maxsplit=1)
    oversized.write_bytes(header + b"comment " + b"x" * 5000 + b"\nend_header\n" + body)
    performance = {}
    for count in PERF_COUNTS:
        path = output / f"scan-grid-{count}.ply"
        write_ply(path, performance_points(count), degree1=False)
        performance[count] = path
    return dict(mixed=mixed, mixedNodes=mixed_nodes, srgb=srgb, srgbNodes=srgb_nodes,
                ply=ply, bim=bim, malformed=[corrupt, unsupported, oversized], performance=performance)


class Sequence:
    def __init__(self):
        self.frame = 1
        self.events = []
        self.frames = {}
        self.camera_keys = []

    def event(self, **changes):
        self.events.append(dict(frame=self.frame, **changes))
        self.frame += 1

    def camera(self, nodes, name):
        self.event(cameraSelection=dict(sourceNode=nodes[name]))

    def flags(self, source_node, **flags):
        self.event(nodeFlags=dict(sourceNode=source_node, **flags))

    def sample(self, name, settle=2):
        self.frame += settle
        self.frames[name] = self.frame
        self.frame += 1

    def write(self, path):
        spec = dict(schemaVersion=1, frames=max(self.frames.values()),
                    sampleFrames=list(self.frames.values()), events=self.events)
        if self.camera_keys:
            spec["camera"] = self.camera_keys
        save(path, spec)
        return path


def mixed_sequence(nodes, techniques):
    sequence = Sequence()
    sequence.event(viewportPointer=dict(action="select", pixel=[4, 4]))
    for index, technique in enumerate(techniques):
        if index:
            sequence.event(technique=technique)
        sequence.camera(nodes, "front")
        sequence.sample(f"{technique}/front", settle=7)
        sequence.camera(nodes, "back")
        sequence.sample(f"{technique}/back")
        sequence.camera(nodes, "front")
        sequence.flags(nodes["ellipse"], visible=False, selectable=False)
        sequence.sample(f"{technique}/ellipse-hidden")
        sequence.flags(nodes["ellipse"], visible=True, selectable=True)
        sequence.flags(nodes["mesh"], visible=False)
        sequence.sample(f"{technique}/mesh-hidden")
        sequence.flags(nodes["mesh"], visible=True)
        sequence.event(samples=4)
        sequence.sample(f"{technique}/front-4x", settle=7)
        if index + 1 < len(techniques):
            sequence.event(samples=1)
    return sequence


def run_capture(renderer, output, name, model, sequence, technique, env, layer, row, *, png=False, bim=None, gui=False,
                extent=(WIDTH, HEIGHT), capture_extents=None, footprint_filter=None, scene_save=None):
    source = sequence.write(output / f"{name}.sequence.json")
    extension = ".png" if png else ".exr"
    base = output / name
    image = base.with_suffix(extension)
    command = capture_command(renderer, model, source, image, technique)
    if gui:
        command.remove("--no-ui")
    for flag, value in (("--width", extent[0]), ("--height", extent[1]), ("--directional-intensity", 1 if bim else 0)):
        command[command.index(flag) + 1] = str(value)
    command.extend(("--tone-map", "clip", "--screen-reflections", "off"))
    if footprint_filter is not None:
        command.extend(("--gaussian-splat-filter", footprint_filter))
    if bim:
        command.extend(("--bim-model", str(bim)))
    if scene_save is not None:
        command.extend(("--save-scene", str(scene_save)))
    log_path = base.with_suffix(".log")
    row.update(command=command, log=str(log_path), captures={})
    launch = perf_counter()
    with log_path.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=240, env=env, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["processWallMilliseconds"] = (perf_counter() - launch) * 1000
    log = log_path.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(log), f"Capture failed ({child.returncode}): {log_path}")
    verify_layers(log, layer, None)
    captures = {}
    for label, frame in sequence.frames.items():
        stem = base if frame == max(sequence.frames.values()) else Path(f"{base}.frame-{frame:04d}")
        image = Path(f"{stem}{extension}")
        state = json.loads(Path(f"{stem}.telemetry.json").read_bytes())
        metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
        width, height = capture_extents[label] if capture_extents is not None else extent
        require(state["validationEnabled"] and state["resolution"] == [width, height]
                and not state["taa"]["enabled"], f"Unexpected capture configuration: {image}")
        require([metadata["width"], metadata["height"], metadata["includesUi"]] == [width, height, False],
                f"Unexpected viewport capture metadata: {metadata}")
        if png:
            from PIL import Image

            with Image.open(image) as display:
                require(display.format == "PNG" and metadata["source"] == "viewport"
                        and metadata["colorSpace"] == "sRGB" and metadata["toneMapper"] == 2
                        and metadata["exposureMode"] == "manual" and metadata["manualExposure"] == 1., metadata)
                rgb = np.asarray(display.convert("RGB"))
        else:
            os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
            import cv2

            require(metadata["source"] == "raster-scene-composite" and metadata["colorSpace"] == "linear-sRGB"
                    and not metadata["exposureApplied"] and not metadata["toneMappingApplied"], metadata)
            bgr = cv2.imdecode(np.frombuffer(image.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
            require(bgr is not None and bgr.dtype == np.float32 and bgr.shape == (height, width, 3)
                    and np.isfinite(bgr).all(), f"Invalid EXR: {image}")
            rgb = bgr[:, :, ::-1]
        if footprint_filter is not None:
            row["hardware"] = {key: state[key] for key in ("gpu", "vendorId", "deviceId", "driverVersion", "vulkanApiVersion")}
        row["captures"][label] = dict(image=str(image), frame=frame, technique=state["technique"],
                                      samples=state["msaaSamples"], splats=state.get("gaussianSplats"),
                                      revision=state["build"]["revision"])
        captures[label] = Capture(rgb, state, metadata)
    return captures, log


@dataclass
class Capture:
    rgb: np.ndarray
    state: dict
    metadata: dict

    @property
    def camera(self):
        return np.asarray(self.state["camera"]["position"])

    def project(self, point):
        clip = np.asarray(self.state["camera"]["unjitteredViewProjColumns"]).T @ [*point, 1.]
        half_extent = np.asarray(self.state["resolution"]) / 2
        return (clip[:2] / clip[3] * [1., -1.] + 1.) * half_extent

    def sample(self, pixel, radius=2):
        x, y = np.asarray(pixel, dtype=int)
        require(radius <= x < WIDTH - radius and radius <= y < HEIGHT - radius, f"Probe is off screen: {pixel}")
        return self.rgb[y-radius:y+radius+1, x-radius:x+radius+1].mean(axis=(0, 1))


def decode_srgb(color):
    color = np.asarray(color)
    return np.where(color <= .04045, color / 12.92, ((color + .055) / 1.055) ** 2.4)


def encode_srgb(color):
    color = np.clip(color, 0., 1.)
    return np.where(color <= .0031308, color * 12.92, 1.055 * color ** (1 / 2.4) - .055)


def projected_splat(capture, splat, node=None):
    angle = splat.angle
    rotation = np.asarray([[math.cos(angle), -math.sin(angle), 0.],
                           [math.sin(angle), math.cos(angle), 0.], [0., 0., 1.]])
    scale = np.asarray(node["scale"] if node else (1., 1., 1.))
    center = np.asarray(splat.position) * scale + (node["translation"] if node else np.zeros(3))
    axes = np.diag(scale) @ rotation @ np.diag(splat.scale)
    # Numerically differentiate the camera projection at the Gaussian center.
    half_step = 1e-3
    jacobian = np.column_stack([(capture.project(center + axis * half_step) -
                                 capture.project(center - axis * half_step)) / (2 * half_step)
                                for axis in axes.T])
    return center, capture.project(center), jacobian @ jacobian.T


def color_at(capture, pixel, splats, *, srgb=False, incorrectly_linear=False):
    colors = []
    for splat in splats:
        point, center, covariance = projected_splat(capture, splat)
        view = point - capture.camera
        distance = np.linalg.norm(view)
        delta = np.asarray(pixel) - center
        radius2 = float(delta @ np.linalg.solve(covariance, delta))
        opacity = splat.opacity * math.exp(-.5 * radius2) if radius2 <= 9. else 0.
        color = np.maximum(np.asarray(splat.color) + np.asarray(splat.sh1_z) * SH1 * view[2] / distance, 0.)
        colors.append((distance, opacity, decode_srgb(color) if incorrectly_linear else color))
    rgb = np.zeros(3)
    for _, opacity, color in sorted(colors, key=lambda layer: layer[0], reverse=True):
        rgb = opacity * color + (1. - opacity) * rgb
    return decode_srgb(rgb) if srgb and not incorrectly_linear else rgb


def near_color(actual, expected, tolerance, label):
    error = float(np.max(np.abs(actual - expected)))
    require(error <= tolerance, f"{label}: observed {actual.tolist()}, expected {expected.tolist()}, max error {error:.4f}")
    return error


def check_splat_state(capture, model, technique, *, count, fields, visible, harmonic=4, samples=1,
                     visible_splats=None, auxiliary=None):
    state = capture.state
    receipt = state.get("gaussianSplats")
    require(receipt is not None and (receipt["splatCount"], receipt["fieldCount"], receipt["visibleInstances"],
                                    receipt["sphericalHarmonicCoefficientCount"])
            == (count, fields, visible, harmonic) and receipt["residentBytes"] > 0,
            f"Unexpected Gaussian splat counters for {model.name}: {receipt}")
    require(receipt["visibleSplats"] == (count if visible_splats is None else visible_splats), receipt)
    require(state["technique"] == technique and state["msaaSamples"] == samples
            and Path(state["scene"]["primary"]).resolve() == model,
            f"Unexpected technique, samples or active model: {state['technique']}, "
            f"{state['msaaSamples']}, {state['scene']}")
    if auxiliary:
        require(state["scene"]["auxiliary"] and Path(state["scene"]["auxiliary"]).resolve() == auxiliary
                and state["scene"]["auxiliaryObjectCount"] > 0, state["scene"])
    active = {entry["name"] for entry in state["passes"] if entry["active"]}
    require(("GaussianSplats" in active) == bool(visible),
            f"Unexpected GaussianSplats pass activity for {visible} visible instances: {active}")
    if visible:
        require({"OitClear", "OitResolve"} <= active and not state["oit"]["overflowed"],
                f"Splat transparency pass unavailable or overflowed: {active} {state['oit']}")
    return receipt


def check_flags(capture, node, *, visible, selectable):
    flags = next((row for row in capture.state["gltfNodeFlags"]["nodes"] if row["sourceIndex"] == node), None)
    require(flags is not None and flags["active"] and flags["localVisible"] is visible
            and flags["effectiveVisible"] is visible and flags["localSelectable"] is selectable,
            f"Wrong hierarchy flags for source node {node}: {flags}")


def check_orientation(front, hidden):
    _, center, covariance = projected_splat(front, ELLIPSE, ELLIPSE_NODE)
    rows, columns = np.ogrid[:HEIGHT, :WIDTH]
    displacements = np.stack(np.broadcast_arrays(columns + .5 - center[0], rows + .5 - center[1]), axis=-1)
    distance = np.einsum("...i,ij,...j->...", displacements, np.linalg.inv(covariance), displacements)
    ellipse = distance < 3.2 ** 2
    signal = front.rgb[ellipse, 0] - hidden.rgb[ellipse, 0]
    weights = np.maximum(signal, 0.)
    require(weights.max() > .55 and hidden.sample(center).max() < .025,
            f"Expected an isolated, editable ellipse at {center.tolist()}, peak red delta={weights.max():.4f}")
    positions = displacements[ellipse]
    offset = np.average(positions, axis=0, weights=weights)
    measured = np.cov(positions.T, aweights=weights)
    eigenvalues, directions = np.linalg.eigh(measured)
    target_values, target_directions = np.linalg.eigh(covariance)
    alignment = abs(float(directions[:, 1] @ target_directions[:, 1]))
    ratio = math.sqrt(eigenvalues[1] / eigenvalues[0])
    target = math.sqrt(target_values[1] / target_values[0])
    require(np.linalg.norm(offset) < 2. and alignment > .98 and abs(ratio - target) < .6,
            f"Incorrect transformed ellipse: offset {offset.tolist()}, alignment {alignment:.4f}, "
            f"sigma ratio {ratio:.3f}, expected {target:.3f}")
    # An implementation using a circle or a wrong angle can still produce
    # similar moments after clipping to the analytic footprint. Check a lobe
    # along the predicted major axis and untouched pixels beyond the minor one.
    major = center + 1.65 * math.sqrt(target_values[1]) * target_directions[:, 1]
    minor = center + 3.4 * math.sqrt(target_values[0]) * target_directions[:, 0]
    require(front.sample(major, 1)[0] > .11 and front.sample(minor, 1)[0] < .035,
            f"Ellipse lobes are incorrect at {major.tolist()} and {minor.tolist()}")
    return dict(center=center.tolist(), centerOffset=offset.tolist(), majorAxisAlignment=alignment,
                sigmaRatio=ratio, expectedSigmaRatio=target)


def check_overlap(capture, *, srgb=False):
    pixel = capture.project((0., .1, 0.))
    observed = capture.sample(pixel)
    expected = color_at(capture, pixel, (NEAR, FAR), srgb=srgb)
    near_color(observed, expected, .028, "near/far composition")
    if srgb:
        wrong = color_at(capture, pixel, (NEAR, FAR), srgb=True, incorrectly_linear=True)
        require(np.max(np.abs(expected - wrong)) > .09 and np.max(np.abs(observed - wrong)) > .07,
                f"Non-discriminating encoded-space control: {observed}, linear-blend alternative {wrong}")
    return observed.tolist()


def check_harmonics(capture, *, srgb=False):
    pixel = capture.project(HARMONIC.position)
    observed = capture.sample(pixel)
    near_color(observed, color_at(capture, pixel, (HARMONIC,), srgb=srgb), .033, "first-order SH")
    return observed.tolist()


def check_mixed(captures, fixtures, technique):
    engine = {name: captures[f"{technique}/{name}"] for name in
              ("front", "back", "ellipse-hidden", "mesh-hidden", "front-4x")}
    for name, capture in engine.items():
        hidden = name == "ellipse-hidden"
        check_splat_state(capture, fixtures["mixed"], technique, count=7, fields=5, visible=4 if hidden else 5,
                          visible_splats=6 if hidden else 7, samples=4 if name == "front-4x" else 1,
                          auxiliary=fixtures["bim"])
        sign = -1 if name == "back" else 1
        require(np.linalg.norm(capture.camera - [0., 0., sign * DISTANCE]) < .01,
                f"Unexpected camera for {technique} {name}: {capture.camera}")

    front, back, hidden, mesh_hidden, msaa = engine.values()
    ellipse = fixtures["mixedNodes"]["ellipse"]
    check_flags(hidden, ellipse, visible=False, selectable=False)
    check_flags(mesh_hidden, ellipse, visible=True, selectable=True)
    geometry = check_orientation(front, hidden)
    overlap_front, overlap_back = check_overlap(front), check_overlap(back)
    require(overlap_front[0] - overlap_front[2] > .35 and overlap_back[2] - overlap_back[0] > .35,
            f"Camera orbit did not reverse front-to-back layer order: {overlap_front}, {overlap_back}")
    harmonic_front, harmonic_back = check_harmonics(front), check_harmonics(back)
    require(harmonic_back[0] - harmonic_front[0] > .36 and harmonic_front[1] - harmonic_back[1] > .27,
            f"Harmonics did not respond to view direction: {harmonic_front}, {harmonic_back}")
    overlap_msaa = check_overlap(msaa)

    covered_mesh = front.project((1.28, .84, OCCLUDER_Z))
    exposed_mesh = front.project((1.69, .97, 0.))
    mesh = front.sample(covered_mesh)
    check_mesh = mesh_hidden.sample(covered_mesh)
    near_color(mesh, np.asarray([.08, .47, .18]), .065, "solid foreground glTF material")
    near_color(check_mesh, color_at(mesh_hidden, covered_mesh, (MESH_SPLAT,)), .045, "splat behind hidden glTF mesh")
    require(check_mesh[0] - mesh[0] > .35, f"glTF mesh failed to occlude the splat: {mesh}, {check_mesh}")
    near_color(front.sample(exposed_mesh), mesh_hidden.sample(exposed_mesh), .018, "exposed part of glTF splat")
    near_color(msaa.sample(covered_mesh), mesh, .025, "4× opaque glTF cutout")

    covered_bim = front.project((1.27, -.91, OCCLUDER_Z))
    exposed_bim = front.project((1.75, -1., 0.))
    wall = front.sample(covered_bim)
    wall_reference = front.sample(front.project((1.27, -1.34, OCCLUDER_Z)))
    require(wall[0] - wall[1] > .07, f"Expected opaque pink BIM surface in splat overlap: {wall}")
    near_color(wall, wall_reference, .065, "BIM occludes the overlapping Gaussian")
    near_color(front.sample(exposed_bim), color_at(front, exposed_bim, (BIM_SPLAT,)), .045,
               "splat survives beside BIM occluder")
    near_color(msaa.sample(covered_bim), wall, .025, "4× opaque BIM cutout")
    return dict(ellipse=geometry, overlap=[overlap_front, overlap_back, overlap_msaa],
                harmonics=[harmonic_front, harmonic_back], opaqueMesh=mesh.tolist(), opaqueBim=wall.tolist())


def run_appearance(run, fixtures, techniques):
    nodes = fixtures["mixedNodes"]
    images, _ = run("mixed", fixtures["mixed"], mixed_sequence(nodes, techniques), techniques[0], bim=fixtures["bim"])
    mixed = {technique: check_mixed(images, fixtures, technique) for technique in techniques}

    # Same camera, scene, depth surfaces and clip tone mapping as the initial EXR.
    png_sequence = Sequence()
    png_sequence.event(viewportPointer=dict(action="select", pixel=[4, 4]))
    png_sequence.camera(nodes, "front")
    png_sequence.sample("front", settle=7)
    png, _ = run("viewport", fixtures["mixed"], png_sequence, techniques[0], png=True, bim=fixtures["bim"])
    exr = images[f"{techniques[0]}/front"].rgb
    expected = encode_srgb(exr) * 255.
    errors = np.abs(png["front"].rgb.astype(float) - expected)
    # Probe visible splats as well as the full image so zero background cannot
    # dominate the score. Allow raster edge differences in a few pixels.
    visible = (exr.max(axis=2) > .12) & (exr.max(axis=2) < .85)
    require(visible.sum() > 2500 and np.quantile(errors[visible], .95) <= 3.
            and np.quantile(errors, .999) <= 6.,
            f"Viewport PNG does not match the clip-mapped scene-linear EXR (p99.9 {np.quantile(errors, .999):.3f})")

    encoded_sequence = Sequence()
    encoded_sequence.camera(fixtures["srgbNodes"], "front")
    encoded_sequence.sample("front", settle=7)
    encoded_sequence.camera(fixtures["srgbNodes"], "back")
    encoded_sequence.sample("back")
    encoded, _ = run("encoded-gltf", fixtures["srgb"], encoded_sequence, techniques[0])

    ply_sequence = Sequence()
    ply_sequence.sample("front", settle=8)
    ply_sequence.event(nodeGizmo=dict(node=dict(sourceNode=0), operation="select"))
    ply_sequence.sample("selected")
    ply_sequence.flags(0, visible=False, selectable=False)
    ply_sequence.sample("hidden")
    ply_sequence.flags(0, visible=True, selectable=True)
    ply_sequence.sample("restored")
    ply, _ = run("graphdeco-ply", fixtures["ply"], ply_sequence, techniques[0])

    for name, image in ply.items():
        hidden = name == "hidden"
        check_splat_state(image, fixtures["ply"], techniques[0], count=7, fields=1, visible=0 if hidden else 1,
                          visible_splats=0 if hidden else 7)
        check_flags(image, 0, visible=not hidden, selectable=not hidden)
    selected = ply["selected"].state
    graph_node = next(row["graphNode"] for row in selected["gltfNodeFlags"]["nodes"] if row["sourceIndex"] == 0)
    require(selected["gui"]["selectedMeshNodeId"] == graph_node and selected["nodeGizmo"]["graphNode"] == graph_node,
            f"The GraphDeco source node could not be selected: {selected['gui']}")
    require(ply["hidden"].rgb.max() <= .018 and np.max(np.abs(ply["front"].rgb - ply["restored"].rgb)) <= .008,
            "Hiding or restoring the GraphDeco source node did not update the viewport")

    for image in encoded.values():
        check_splat_state(image, fixtures["srgb"], techniques[0], count=7, fields=5, visible=5)
    for image in (encoded["front"], encoded["back"], ply["front"]):
        check_overlap(image, srgb=True)
        check_harmonics(image, srgb=True)
        gray_pixel = image.project(GRAY.position)
        near_color(image.sample(gray_pixel), color_at(image, gray_pixel, (GRAY,), srgb=True), .025,
                   "authored sRGB composite in raw EXR")
    equivalence = np.abs(encoded["front"].rgb - ply["front"].rgb)
    require(np.quantile(equivalence, .999) <= .014 and equivalence.max() < .1,
            f"Equivalent glTF and GraphDeco encodings diverged: max {equivalence.max():.4f}, "
            f"p99.9 {np.quantile(equivalence, .999):.4f}")
    return dict(mixed=mixed, selectedPlyNode=graph_node, displayCodeErrorP999=float(np.quantile(errors, .999)),
                plyVsGltfErrorP999=float(np.quantile(equivalence, .999)))


def run_lifetime(run, fixtures, technique):
    sequence = Sequence()
    # Reapply the same view after the editor's normal primary-reload camera
    # reset so the replacement can be compared to a clean PLY startup.
    sequence.camera_keys = [dict(frame=1, position=[0, 0, DISTANCE], target=[0, 0, 0])]
    sequence.event(viewportPointer=dict(action="select", pixel=[4, 4]))
    sequence.camera(fixtures["mixedNodes"], "front")
    sequence.sample("original", settle=7)
    for candidate in fixtures["malformed"]:
        sequence.event(guiReload=str(candidate), guiWaitForLoad=True)
        sequence.sample(candidate.stem, settle=4)
    sequence.event(guiReload=str(fixtures["ply"]), guiWaitForLoad=True)
    sequence.sample("replacement", settle=12)
    # GUI model commands need the editor services even though the window is
    # hidden and screenshot readback is limited to the viewport.
    images, log = run("reload", fixtures["mixed"], sequence, technique, bim=fixtures["bim"], gui=True)
    reference = images["original"]
    check_splat_state(reference, fixtures["mixed"], technique, count=7, fields=5, visible=5, auxiliary=fixtures["bim"])
    evidence = {}
    for index, candidate in enumerate(fixtures["malformed"], 1):
        image = images[candidate.stem]
        check_splat_state(image, fixtures["mixed"], technique, count=7, fields=5, visible=5, auxiliary=fixtures["bim"])
        loading = image.state["gui"]["modelLoading"]
        require(not loading["pending"] and loading["requests"] >= index and loading["completed"] >= index, loading)
        failure = re.search(r"Failed to load model '[^\r\n']*" + re.escape(candidate.name) + r"': ([^\r\n]+)", log)
        require(failure and re.search(r"Gaussian splat|PLY|kernel", failure[1], re.IGNORECASE),
                f"Bad reload lacks a format-specific failure: {candidate.name}")
        require(image.state["sceneRevisions"] == reference.state["sceneRevisions"]
                and image.state["gaussianSplats"] == reference.state["gaussianSplats"],
                f"Rejected reload changed the live scene revisions or splat residency: {candidate.name}")
        delta = float(np.max(np.abs(reference.rgb - image.rgb)))
        require(delta < .008, f"Rejected reload changed the active viewport: {candidate.name}, max error {delta:.4f}")
        evidence[candidate.name] = dict(error=failure[1], viewportMaxError=delta)

    comparison = Sequence()
    comparison.sample("startup", settle=8)
    baseline, _ = run("reload-ply-control", fixtures["ply"], comparison, technique)
    clean = baseline["startup"]
    clean_splats = check_splat_state(clean, fixtures["ply"], technique, count=7, fields=1, visible=1)
    replacement = images["replacement"]
    replaced_splats = check_splat_state(replacement, fixtures["ply"], technique, count=7, fields=1, visible=1)
    require(replaced_splats["residentBytes"] == clean_splats["residentBytes"],
            f"Replacement held retired splat memory after warmup: {replaced_splats}, clean {clean_splats}")
    scene = replacement.state["scene"]
    require(not scene["auxiliary"] and scene["auxiliaryObjectCount"] == 0
            and scene["primaryObjectCount"] == 0 and scene["primaryVertexCount"] == 0,
            f"Valid primary replacement left old triangle or BIM data: {scene}")
    sources = [row for row in replacement.state["gltfNodeFlags"]["nodes"] if row["active"] and row["sourceIndex"] >= 0]
    require(len(sources) == 1 and sources[0]["sourceIndex"] == 0 and sources[0]["effectiveVisible"],
            f"GraphDeco replacement did not publish its single source node: {sources}")
    check_overlap(replacement, srgb=True)
    delta = float(np.max(np.abs(clean.rgb - replacement.rgb)))
    require(delta < .018, f"Replaced GraphDeco viewport differs from clean startup: max error {delta:.4f}")
    evidence["replacement"] = dict(primary=scene["primary"], residentBytes=replaced_splats["residentBytes"],
                                   activeSourceNode=sources[0]["sourceIndex"], viewportMaxError=delta)
    return evidence


def write_portable_splat_fixtures(output):
    # Start with authored quantized values, independent of the renderer decoder.
    xyz = ((-4301, 1843, 0), (-2663, -3072, -1229))
    alpha = (220, 176)
    colors = ((190, 130, 75), (90, 183, 200))
    scales = ((145, 120, 129), (139, 124, 126))
    z_magnitudes = (203, -151)
    harmonics = ((128,128,128, 150,116,132, 128,128,128),
                 (128,128,128, 108,147,137, 128,128,128))
    header = struct.pack("<III4B", 0x5053474e, 3, len(xyz), 1, 12, 0, 0)
    coordinates = b"".join(value.to_bytes(3, "little", signed=True) for point in xyz for value in point)
    rotations = b"".join(struct.pack("<I", (3 << 30) | (512 if z < 0 else 0) | abs(z))
                         for z in z_magnitudes)
    payload = (header + coordinates + bytes(alpha) + b"".join(map(bytes, colors)) +
               b"".join(map(bytes, scales)) + rotations + b"".join(map(bytes, harmonics)))
    model = output / "rotated-splats.spz"
    model.write_bytes(gzip.compress(payload, mtime=0))
    truncated = output / "truncated-splats.spz"
    truncated.write_bytes(model.read_bytes()[:-6])
    unsupported = output / "unsupported-splats.spz"
    unsupported.write_bytes(gzip.compress(payload[:4] + struct.pack("<I", 99) + payload[8:], mtime=0))
    expected = {
        "POSITION": np.asarray(xyz) / 4096,
        f"{EXT}:SCALE": np.exp((np.asarray(scales) - 160) / 16),
        f"{EXT}:OPACITY": np.asarray(alpha).reshape(-1, 1) / 255,
        f"{EXT}:SH_DEGREE_0_COEF_0": (np.asarray(colors) / 255 - .5) / .15,
    }
    rotz = np.asarray(z_magnitudes) / (511 * math.sqrt(2))
    expected[f"{EXT}:ROTATION"] = np.column_stack((np.zeros((len(xyz), 2)), rotz, np.sqrt(1 - rotz**2)))
    directional = (np.asarray(harmonics).reshape(len(xyz), 3, 3) - 128) / 128
    for index in range(3):
        expected[f"{EXT}:SH_DEGREE_1_COEF_{index}"] = directional[:, index]
    mixed = output / "mixed-splat-mesh.glb"
    write_gltf(mixed, attach_occluder=True)
    return model, truncated, unsupported, mixed, expected


def saved_splat_mesh(model, name):
    nodes = [node for node in model["nodes"] if node.get("name") == name]
    require(len(nodes) == 1 and "mesh" in nodes[0], f"Missing portable node or mesh: {name}")
    return nodes[0]["mesh"]


def exported_subtree_primitives(model, name):
    pending = [i for i, node in enumerate(model["nodes"]) if node.get("name") == name]
    require(len(pending) == 1, f"Missing portable subtree: {name}")
    seen = set()
    while pending:
        index = pending.pop()
        require(index not in seen, f"Repeated node in portable subtree: {name}")
        seen.add(index)
        node = model["nodes"][index]
        pending.extend(node.get("children", []))
        if "mesh" in node:
            yield from model["meshes"][node["mesh"]]["primitives"]


def run_portable(run, output, technique):
    source, truncated, unsupported, mixed, expected = write_portable_splat_fixtures(output)
    held = source.with_suffix(".withheld")
    copy_name = "Independent splat copy"
    move = [1,0,0,0, 0,1,0,0, 0,0,1,0, 1.8,0,0,1]
    sequence = Sequence()
    sequence.sample("original", settle=8)
    for broken in (truncated, unsupported):
        sequence.event(guiReload=str(broken), guiWaitForLoad=True)
        sequence.sample(broken.stem, settle=5)
    sequence.event(nodeAuthoring=dict(action="duplicate-subtree", sourceNode=0, name=copy_name))
    sequence.sample("duplicate", settle=4)
    sequence.event(nodeTransform=dict(node=dict(sourceNode=1), matrix=move))
    sequence.sample("moved", settle=4)
    sequence.event(sceneHistory="undo")
    sequence.sample("undo-move", settle=4)
    sequence.event(sceneHistory="undo")
    sequence.sample("undo-duplicate", settle=4)
    sequence.event(sceneHistory="redo")
    sequence.event(sceneHistory="redo")
    sequence.sample("save", settle=4)
    exported = output / "portable-splats.glb"
    images, log = run("spz-edits", source, sequence, technique, gui=True, scene_save=exported)
    baseline = images["original"].state["gaussianSplats"]
    for label, visible in (("original", 1), (truncated.stem, 1), (unsupported.stem, 1), ("duplicate", 2),
                           ("moved", 2), ("undo-move", 2), ("undo-duplicate", 1), ("save", 2)):
        receipt = check_splat_state(images[label], source, technique, count=2, fields=1, visible=visible,
                                   visible_splats=visible * 2)
        require(receipt["residentBytes"] == baseline["residentBytes"], f"Duplicated splat payload: {label}: {receipt}")
    reference = images["original"].rgb
    for broken in (truncated, unsupported):
        require(re.search(r"Failed to load model '[^\r\n]*" + re.escape(broken.name) + r"': [^\r\n]*SPZ",
                          log, re.I), f"Missing SPZ diagnostic for {broken.name}")
        require(np.max(np.abs(images[broken.stem].rgb - reference)) <= .0003, "Rejected reload changed splats")
    require(np.max(np.abs(images["undo-duplicate"].rgb - reference)) <= .0003, "Undo changed the original")
    require(np.max(np.abs(images["moved"].rgb - images["duplicate"].rgb)) > .025, "Moving the copy had no image effect")
    require(np.max(np.abs(images["moved"].rgb - images["save"].rgb)) <= .0003, "Redo changed the moved copy")
    authored = images["save"].state["gltfMerge"]["authoringNodes"]
    for name, translation in ((source.stem, [0, 0, 0]), (copy_name, [1.8, 0, 0])):
        node, = [node for node in authored if node.get("name") == name]
        require(np.allclose(node["worldColumns"][3][:3], translation, atol=2e-6), node)

    ascii_file = output / "portable-splats.gltf"
    replay = Sequence()
    replay.sample("capture", settle=8)
    with_duplicate = portable_copy(exported, output / "relocated-glb")[0]
    source.replace(held)
    try:
        binary, _ = run("reopened-splats-glb", with_duplicate, replay, technique, scene_save=ascii_file)
        with_ascii, closure = portable_copy(ascii_file, output / "relocated-gltf")
        ascii, _ = run("reopened-splats-gltf", with_ascii, replay, technique)
    finally:
        held.replace(source)
    measured = {}
    for path, captures in ((with_duplicate, binary), (with_ascii, ascii)):
        exported_model, _ = load_asset(path)
        original_mesh = saved_splat_mesh(exported_model, source.stem)
        copy_mesh = saved_splat_mesh(exported_model, copy_name)
        require(original_mesh == copy_mesh, "Portable serialization repeated the shared fields")
        primitive, = exported_model["meshes"][original_mesh]["primitives"]
        require(primitive["mode"] == 0 and EXT in primitive["extensions"], primitive)
        for name, values in expected.items():
            accessor = primitive["attributes"][name]
            require(exported_model["accessors"][accessor]["componentType"] == 5126, name)
            recovered = decode_accessor(path, accessor)
            require(recovered.shape == values.shape and np.max(np.abs(recovered - values)) <= 2e-6, (name, recovered, values))
        check_splat_state(captures["capture"], path, technique, count=2, fields=1, visible=2, visible_splats=4)
        error = float(np.max(np.abs(captures["capture"].rgb - images["save"].rgb)))
        require(error <= .0003, (path, error))
        measured[path.suffix] = dict(maxLinearImageError=error)

    mixed_export = output / "portable-mixed.glb"
    mixed_sequence = Sequence()
    mixed_sequence.sample("original", settle=8)
    mixed_copy_name = "Mixed mesh copy"
    mixed_sequence.event(nodeAuthoring=dict(action="duplicate-subtree", sourceNode=0, name=mixed_copy_name))
    mixed_sequence.sample("save", settle=8)
    mixed_before, _ = run("mixed-save", mixed, mixed_sequence, technique, scene_save=mixed_export)
    check_splat_state(mixed_before["save"], mixed, technique, count=7, fields=5, visible=6, visible_splats=8)
    mixed_relocated = output / "relocated-mixed.glb"
    copyfile(mixed_export, mixed_relocated)
    mixed_after, _ = run("mixed-reopen", mixed_relocated, replay, technique)
    check_splat_state(mixed_after["capture"], mixed_relocated, technique, count=7, fields=5, visible=6, visible_splats=8)
    mixed_doc, _ = load_asset(mixed_relocated)
    for name in ("Rotated anisotropic Gaussian", mixed_copy_name):
        primitives = list(exported_subtree_primitives(mixed_doc, name))
        require(any(p.get("mode", 4) == 4 for p in primitives) and any(EXT in p.get("extensions", {}) for p in primitives),
                f"The mixed subtree lost a triangle or splat primitive: {name}")
    mixed_error = float(np.max(np.abs(mixed_before["save"].rgb - mixed_after["capture"].rgb)))
    require(mixed_error <= .0003, ("Mixed scene image error", mixed_error))
    return dict(spzBytes=source.stat().st_size, glbBytes=exported.stat().st_size,
                gltfBytes=sum(Path(file["path"]).stat().st_size for file in closure),
                mixedGlbBytes=mixed_export.stat().st_size, portableVariants=measured,
                mixedMaxLinearImageError=mixed_error, residentBytes=baseline["residentBytes"],
                visibleSplatsAfterRedo=4,
                processTiming="Each run records wall time from renderer launch through validation, capture, optional save and shutdown")


def run_performance(run, fixtures, techniques):
    evidence = {}
    for count, model in fixtures["performance"].items():
        seq = Sequence()
        for index, technique in enumerate(techniques):
            if index:
                seq.event(technique=technique)
            seq.sample(technique, settle=42)
        captures, _ = run(f"performance-{count}", model, seq, techniques[0])
        evidence[count] = {}
        for technique, image in captures.items():
            splats = check_splat_state(image, model, technique, count=count, fields=1, visible=1, harmonic=1)
            timeline = image.state["frameHistory"]
            recent = [row["gpuGraphicsMs"] for row in timeline[-25:-1]
                      if row.get("gpuGraphicsMs") is not None and math.isfinite(row["gpuGraphicsMs"])
                      and row["gpuGraphicsMs"] > 0. and row["cpuPhasesMs"].get("Screenshot", 0.) == 0.]
            require(len(recent) >= 12, f"Insufficient steady GPU timestamps for {count} {technique}: {recent}")
            require(np.count_nonzero(image.rgb.max(axis=2) > .025) > WIDTH * HEIGHT * .3,
                    f"Benchmark did not render the {count} splats in {technique}")
            pass_ms = {entry["name"]: entry["gpuMs"] for entry in image.state["passes"]
                       if entry["active"] and entry["gpuTimed"] and entry["name"] in ("GaussianSplats", "OitResolve")}
            splat_ms = pass_ms.get("GaussianSplats")
            require(splat_ms is not None and math.isfinite(splat_ms) and splat_ms > 0.,
                    f"Missing GaussianSplats GPU timestamp for {count} {technique}: {pass_ms}")
            evidence[count][technique] = dict(residentBytes=splats["residentBytes"],
                                              oitNodePoolBytes=image.state["oit"]["nodeBufferBytes"],
                                              gpuGraphicsMs=stats(recent), activePassGpuMs=pass_ms)
    small, large = PERF_COUNTS
    for technique in techniques:
        require(evidence[large][technique]["residentBytes"] > 5 * evidence[small][technique]["residentBytes"],
                f"Resident memory did not scale with splat count: {evidence}")
    return evidence


def footprint_pose(index):
    x = .016 * index
    return dict(position=[x, 0., DISTANCE + .006 * index], target=[x, 0., 0.])


def footprint_sequence(techniques, modes, supersample):
    sequence = Sequence()
    extents = {}
    previous_extent = FOOTPRINT_EXTENTS[0]
    previous_mode = modes[0]
    for technique_index, technique in enumerate(techniques):
        if technique_index:
            sequence.event(technique=technique)
        for width, height in FOOTPRINT_EXTENTS:
            extent = (width * supersample, height * supersample)
            if (width, height) != previous_extent:
                sequence.event(resize=list(extent))
            previous_extent = (width, height)
            for mode in modes:
                if mode != previous_mode:
                    sequence.event(gaussianSplatFilter=mode)
                previous_mode = mode
                sequence.camera_keys.append(dict(frame=sequence.frame, **footprint_pose(0)))
                for pose in range(FOOTPRINT_POSES):
                    label = f"{technique}/{width}x{height}/{mode}/{pose:02}"
                    sequence.sample(label, settle=10 if pose == 0 else 0)
                    sequence.camera_keys.append(dict(frame=sequence.frames[label], **footprint_pose(pose)))
                    extents[label] = extent
    return sequence, extents


def downsample_footprint(rgb):
    factor = FOOTPRINT_SUPERSAMPLE
    height, width, _ = rgb.shape
    return rgb.reshape(height // factor, factor, width // factor, factor, 3).mean(axis=(1, 3))


def footprint_metrics(images, reference):
    # Restrict temporal and energy comparisons to the texture field. Compare
    # each frame-pair change to the reference change at those same camera poses.
    rows = slice(0, reference.shape[1] // 2)
    luma = [0.2126, 0.7152, 0.0722]
    samples = images[:, rows] @ luma
    target = reference[:, rows] @ luma
    totals = samples.sum(axis=(1, 2))
    target_totals = target.sum(axis=(1, 2))
    require(float(target_totals.min()) > 1., "Supersampled texture has no signal")
    energy_error = totals / target_totals - 1.
    return dict(spatialMae=float(np.mean(np.abs(samples - target))),
                temporalResidualMae=float(np.mean(np.abs(np.diff(samples, axis=0) - np.diff(target, axis=0)))),
                integratedLuma=[float(value) for value in totals],
                referenceLuma=[float(value) for value in target_totals],
                meanEnergyBias=float(energy_error.mean()),
                worstEnergyError=float(np.max(np.abs(energy_error))))


def footprint_gpu_times(captures):
    passes = ("GaussianSplats", "OitResolve")
    timings = {name: [] for name in passes}
    for capture in captures:
        for entry in capture.state["passes"]:
            if entry["name"] in timings and entry["active"] and entry["gpuTimed"]:
                value = entry["gpuMs"]
                if value is not None and math.isfinite(value) and value > 0.:
                    timings[entry["name"]].append(value)
    require(all(len(values) >= 3 for values in timings.values()), f"Missing footprint GPU pass timestamps: {timings}")
    return {name: dict(raw=values, **stats(values)) for name, values in timings.items()}


def footprint_gpu_memory(captures):
    resident_splat_bytes = [capture.state["gaussianSplats"]["residentBytes"] for capture in captures]
    oit_node_pool_bytes = [capture.state["oit"]["nodeBufferBytes"] for capture in captures]
    return dict(sampleCount=len(captures),
                residentSplatBytes=dict(min=min(resident_splat_bytes), max=max(resident_splat_bytes)),
                oitNodePoolBytesPerImage=dict(min=min(oit_node_pool_bytes), max=max(oit_node_pool_bytes)))


def measure_footprint_silhouette(output, center, images):
    from PIL import Image, ImageDraw

    x, y = np.floor(center).astype(int)
    bounds = np.s_[y-4:y+5, x-23:x+24]
    offsets = np.arange(y - 4, y + 5) + .5 - center[1]
    evidence = {}
    zoom = 5
    width, height = 47 * zoom, 9 * zoom
    preview = Image.new("RGB", (3 * width, height + 23), (34, 36, 41))
    draw = ImageDraw.Draw(preview)
    for index, (label, image) in enumerate(images.items()):
        crop = image[bounds]
        profile = crop[:, 13:34, 0].sum(axis=1)
        require(float(profile.sum()) > 0., f"Missing silhouette signal for {label}")
        sigma = float(np.sqrt(np.average(offsets ** 2, weights=profile)))
        evidence[label] = dict(sigmaPx=sigma, peakRed=float(crop[..., 0].max()),
                               redProfile=[float(value) for value in profile])
        patch = Image.fromarray(np.rint(255. * encode_srgb(crop)).astype(np.uint8))
        preview.paste(patch.resize((width, height), Image.Resampling.NEAREST), (index * width, 23))
        draw.text((index * width + 6, 5), label, fill=(237, 240, 245))
    path = output / "silhouette-spread.png"
    preview.save(path)
    return dict(preview=str(path), probeCenterPx=center.tolist(), **evidence)


def run_footprint(run, fixture, output, techniques):
    model, count = fixture
    sequence, extents = footprint_sequence(techniques, ("pixel", "off"), 1)
    native, _ = run("footprint-native", model, sequence, techniques[0], extent=FOOTPRINT_EXTENTS[0],
                    capture_extents=extents, footprint_filter="pixel")
    sequence, extents = footprint_sequence(techniques[:1], ("off",), FOOTPRINT_SUPERSAMPLE)
    reference, _ = run("footprint-supersampled", model, sequence, techniques[0], extent=next(iter(extents.values())),
                       capture_extents=extents, footprint_filter="off")
    report = dict(supersample=FOOTPRINT_SUPERSAMPLE, poses=[footprint_pose(i) for i in range(FOOTPRINT_POSES)], extents={})

    def samples(source, technique, size, mode):
        captures = [source[f"{technique}/{size}/{mode}/{pose:02}"] for pose in range(FOOTPRINT_POSES)]
        for index, capture in enumerate(captures):
            splats = check_splat_state(capture, model, technique, count=count, fields=1, visible=1, harmonic=1)
            require(splats["footprintFilter"] == mode and capture.metadata["gaussianSplats"]["footprintFilter"] == mode,
                    f"Wrong splat filter in telemetry or receipt for {technique} {size} {mode}")
            np.testing.assert_allclose(capture.camera, footprint_pose(index)["position"], rtol=0., atol=1e-5)
        return captures

    for width, height in FOOTPRINT_EXTENTS:
        size = f"{width}x{height}"
        ref_captures = samples(reference, techniques[0], size, "off")
        ref_images = np.stack([downsample_footprint(capture.rgb) for capture in ref_captures])
        ref_matrices = [capture.state["camera"]["unjitteredViewProjColumns"] for capture in ref_captures]
        extent_metrics = report["extents"][size] = {
            "techniques": {},
            "supersampleGpuMs": footprint_gpu_times(ref_captures),
            "supersampleGpuMemory": footprint_gpu_memory(ref_captures),
        }
        first_engine_images = {}
        for technique in techniques:
            metrics = extent_metrics["techniques"][technique] = {}
            images = {}
            for mode in ("off", "pixel"):
                captures = samples(native, technique, size, mode)
                matrices = [capture.state["camera"]["unjitteredViewProjColumns"] for capture in captures]
                np.testing.assert_allclose(matrices, ref_matrices, rtol=0., atol=1e-6)
                stack = images[mode] = np.stack([capture.rgb for capture in captures])
                metrics[mode] = footprint_metrics(stack, ref_images)
                metrics[mode]["gpuMs"] = footprint_gpu_times(captures)
                metrics[mode]["gpuMemory"] = footprint_gpu_memory(captures)
                if mode in first_engine_images:
                    delta = float(np.max(np.abs(stack - first_engine_images[mode])))
                    require(delta < .004, f"Raster engines disagree in {mode} mode at {size}: {delta:.6f}")
                    metrics[mode]["engineMaxAbsDiff"] = delta
                else:
                    first_engine_images[mode] = stack
            off, pixel = metrics["off"], metrics["pixel"]
            temporal = pixel["temporalResidualMae"], off["temporalResidualMae"]
            energy = pixel["meanEnergyBias"], pixel["worstEnergyError"]
            require(temporal[0] < .8 * temporal[1],
                    f"{technique} at {size}: filtered and unfiltered temporal residuals were {temporal}")
            require(abs(energy[0]) < .05 and energy[1] < .10,
                    f"{technique} at {size}: mean and worst filtered brightness errors were {energy}")
        if (width, height) == FOOTPRINT_EXTENTS[0]:
            center = ref_captures[0].project(SILHOUETTE.position) / FOOTPRINT_SUPERSAMPLE
            spread = measure_footprint_silhouette(output, center, {
                "Unfiltered": first_engine_images["off"][0],
                "Pixel filter": first_engine_images["pixel"][0],
                "4x box reference": ref_images[0],
            })
            require(spread["Pixel filter"]["sigmaPx"] > spread["4x box reference"]["sigmaPx"] + .015,
                    "The thin silhouette probe did not demonstrate the filter's extra edge spread")
            extent_metrics["silhouette"] = spread
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--validation-layer", type=Path, help="Vulkan SDK Bin with Khronos validation manifest")
    parser.add_argument("--suite", choices=("appearance", "lifetime", "performance", "footprint", "portable"), action="append")
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    output = args.output.resolve()
    techniques = tuple(dict.fromkeys(args.technique or TECHNIQUES))
    suites = tuple(dict.fromkeys(args.suite or ("appearance", "lifetime", "performance")))
    if args.generate_only:
        output.mkdir(parents=True, exist_ok=True)
        fixtures = write_fixtures(output) if any(suite in ("appearance", "lifetime", "performance") for suite in suites) else {}
        if "portable" in suites:
            fixtures["portable"] = write_portable_splat_fixtures(output)[:4]
        if "footprint" in suites:
            fixtures["footprint"] = write_footprint_fixture(output)
            sequence, _ = footprint_sequence(techniques, ("pixel", "off"), 1)
            sequence.write(output / "footprint-native.sequence.json")
            sequence, _ = footprint_sequence(techniques[:1], ("off",), FOOTPRINT_SUPERSAMPLE)
            sequence.write(output / "footprint-supersampled.sequence.json")
        manifest = output / "fixtures.json"
        manifest.write_text(json.dumps(fixtures, default=str, indent=2) + "\n", encoding="utf-8")
        print(manifest)
        return 0
    if os.environ.get(GPU_OPT_IN) != "1":
        print(f"SKIP: set {GPU_OPT_IN}=1 to run GPU captures")
        return 77
    if not args.renderer or not args.validation_layer:
        parser.error("--renderer and --validation-layer are required for GPU captures")
    renderer = args.renderer.resolve(strict=True)
    validation = args.validation_layer.resolve(strict=True)
    layer, layer_receipt = layer_files(validation, VALIDATION)
    output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    print(f"Captures: {output}", flush=True)
    fixtures = write_fixtures(output) if any(suite in ("appearance", "lifetime", "performance") for suite in suites) else {}
    env = layer_environment(output, {}, validation, None)
    report = dict(renderer=file_identity(renderer), validationLayer=layer_receipt, techniques=techniques,
                  passed=False, runs={}, checks={})

    def run(name, model, sequence, technique, **options):
        row = {}
        report["runs"][name] = row
        return run_capture(renderer, output, name, model, sequence, technique, env, layer, row, **options)

    try:
        for suite in suites:
            if suite == "appearance":
                report["checks"][suite] = run_appearance(run, fixtures, techniques)
            elif suite == "lifetime":
                report["checks"][suite] = run_lifetime(run, fixtures, techniques[0])
            elif suite == "performance":
                report["checks"][suite] = run_performance(run, fixtures, techniques)
            elif suite == "footprint":
                report["checks"][suite] = run_footprint(run, write_footprint_fixture(output), output, techniques)
            elif suite == "portable":
                report["checks"][suite] = run_portable(run, output, techniques[0])
            print(f"PASS {suite}", flush=True)
        require(file_identity(renderer) == report["renderer"], "Renderer executable changed during the regression")
        report["passed"] = True
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
