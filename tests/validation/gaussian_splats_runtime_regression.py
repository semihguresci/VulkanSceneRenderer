"""Validate static Gaussian splat import, projection, mixing, and scene lifetime."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

import numpy as np

from bim_floor_plan_runtime_regression import panel
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command, require
from gltf_accessor_runtime_regression import Asset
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


def write_gltf(path, *, color_space=LINEAR, mixed=True, kernel="ellipse"):
    asset = Asset()
    model = asset.model
    model["nodes"] = []
    model["extensionsUsed"] = [EXT]
    model["extensionsRequired"] = [EXT]
    model["cameras"] = [dict(type="perspective", perspective=dict(yfov=FOV, znear=.075, zfar=25.))]

    def field(name, points, transform=None):
        attrs = {
            "POSITION": asset.accessor("VEC3", [s.position for s in points]),
            f"{EXT}:SCALE": asset.accessor("VEC3", [s.scale for s in points]),
            f"{EXT}:ROTATION": asset.accessor("VEC4", [s.rotation for s in points]),
            f"{EXT}:OPACITY": asset.accessor("SCALAR", [s.opacity for s in points]),
            f"{EXT}:SH_DEGREE_0_COEF_0": asset.accessor("VEC3", [s.dc for s in points]),
        }
        if any(s.sh1_z != ZERO for s in points):
            for i in range(3):
                attrs[f"{EXT}:SH_DEGREE_1_COEF_{i}"] = asset.accessor(
                    "VEC3", [s.sh1_z if i == 1 else ZERO for s in points])
        primitive = dict(mode=0, attributes=attrs, extensions={EXT: dict(
            kernel=kernel, colorSpace=color_space, projection="perspective", sortingMethod="cameraDistance")})
        result = len(model["nodes"])
        model["nodes"].append(dict(name=name, mesh=len(model["meshes"]), **(transform or {})))
        model["meshes"].append(dict(primitives=[primitive]))
        return result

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


def run_capture(renderer, output, name, model, sequence, technique, env, layer, row, *, png=False, bim=None, gui=False):
    source = sequence.write(output / f"{name}.sequence.json")
    extension = ".png" if png else ".exr"
    base = output / name
    image = base.with_suffix(extension)
    command = capture_command(renderer, model, source, image, technique)
    if gui:
        command.remove("--no-ui")
    for flag, value in (("--width", WIDTH), ("--height", HEIGHT), ("--directional-intensity", 1 if bim else 0)):
        command[command.index(flag) + 1] = str(value)
    command.extend(("--tone-map", "clip", "--screen-reflections", "off"))
    if bim:
        command.extend(("--bim-model", str(bim)))
    log_path = base.with_suffix(".log")
    row.update(command=command, log=str(log_path), captures={})
    with log_path.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=240, env=env, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log = log_path.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(log), f"Capture failed ({child.returncode}): {log_path}")
    verify_layers(log, layer, None)
    captures = {}
    for label, frame in sequence.frames.items():
        stem = base if frame == max(sequence.frames.values()) else Path(f"{base}.frame-{frame:04d}")
        image = Path(f"{stem}{extension}")
        state = json.loads(Path(f"{stem}.telemetry.json").read_bytes())
        metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
        require(state["validationEnabled"] and state["resolution"] == [WIDTH, HEIGHT]
                and not state["taa"]["enabled"], f"Unexpected capture configuration: {image}")
        require([metadata["width"], metadata["height"], metadata["includesUi"]] == [WIDTH, HEIGHT, False],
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
            require(bgr is not None and bgr.dtype == np.float32 and bgr.shape == (HEIGHT, WIDTH, 3)
                    and np.isfinite(bgr).all(), f"Invalid EXR: {image}")
            rgb = bgr[:, :, ::-1]
        row["captures"][label] = dict(image=str(image), frame=frame, technique=state["technique"],
                                      samples=state["msaaSamples"], splats=state.get("gaussianSplats"),
                                      revision=state["build"]["revision"])
        captures[label] = Capture(rgb, state)
    return captures, log


@dataclass
class Capture:
    rgb: np.ndarray
    state: dict

    @property
    def camera(self):
        return np.asarray(self.state["camera"]["position"])

    def project(self, point):
        clip = np.asarray(self.state["camera"]["unjitteredViewProjColumns"]).T @ [*point, 1.]
        return (clip[:2] / clip[3]) * [WIDTH / 2, -HEIGHT / 2] + [WIDTH / 2, HEIGHT / 2]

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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--validation-layer", type=Path, help="Vulkan SDK Bin with Khronos validation manifest")
    parser.add_argument("--suite", choices=("appearance", "lifetime", "performance"), action="append")
    parser.add_argument("--technique", choices=TECHNIQUES, action="append")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    output = args.output.resolve()
    if args.generate_only:
        output.mkdir(parents=True, exist_ok=True)
        fixtures = write_fixtures(output)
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
    fixtures = write_fixtures(output)
    env = layer_environment(output, {}, validation, None)
    techniques = tuple(dict.fromkeys(args.technique or TECHNIQUES))
    suites = tuple(dict.fromkeys(args.suite or ("appearance", "lifetime", "performance")))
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
            print(f"PASS {suite}", flush=True)
        require(file_identity(renderer) == report["renderer"], "Renderer executable changed during the regression")
        report["passed"] = True
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
