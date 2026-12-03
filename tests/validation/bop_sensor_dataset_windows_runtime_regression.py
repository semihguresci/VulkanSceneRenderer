"""Verify BOP pose, depth, and visibility export against an analytic glTF scene."""

import argparse
from dataclasses import dataclass
from itertools import product
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

import bim_sensor_camera_runtime_regression as sensor
from gltf_sensor_camera_runtime_regression import fingerprint, run_validated


ROOT = Path(__file__).resolve().parents[2]
WIDTH, HEIGHT = 96, 72
FX, FY, CX, CY = 82., 79., 47.7, 36.4
NEAR, FAR = .1, 8.
INTRINSICS = {"width": WIDTH, "height": HEIGHT, "fx": FX, "fy": FY, "cx": CX, "cy": CY,
              "nearMeters": NEAR, "farMeters": FAR}
DEPTH_SCALE = .125  # millimetres per stored PNG unit
RASTER_SUBPIXEL_RADIUS = .004
DEPTH_FLOAT_TOLERANCE_METRES = .00003
LOCAL_CENTER = (.11, -.07, .045)
HALF_EXTENT = (.29, .19, .12)
CLASS_ID = 0xD0000001
TICKS = (0, 3)
CAMERAS = (((0., 0., 0.), 0.), ((.021, -.035, .012), .022))
CORNER_SIGNS = tuple(product((-1, 1), repeat=3))
BOX_FACES = ((0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1),
             (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3))


@dataclass(frozen=True)
class Box:
    center: tuple
    half: tuple = HALF_EXTENT
    # Rotate first about the local Y axis, then roll about the scene Z axis.
    tilt: float = 0.
    roll: float = 0.
    scale: tuple = (1., 1., 1.)
    instance: int = 0


PARTS = (
    Box((-.65, .06, -2.75), tilt=.4, roll=.21, instance=0xE1000001),
    Box((.65, .06, -3.12), tilt=-.26, roll=-.14, instance=0xE1000002),
    Box((.05, .685, -3.42), instance=0xE1000003),
    Box((1.66, -.60, -2.85), tilt=.15, roll=-.10, scale=(1.3, 1.15, .85), instance=0xE1000004),
    Box((.1, -.29, -9.2), instance=0xE1000005),
)
BLOCKERS = (
    Box((-.36, .03, -1.98), half=(.15, .3, .05)),
    Box((.029, .398, -1.98), half=(.25, .20, .09)),
)


def add(a, b):
    return tuple(x + y for x, y in zip(a, b, strict=True))


def subtract(a, b):
    return tuple(x - y for x, y in zip(a, b, strict=True))


def multiply(a, b):
    return tuple(x * y for x, y in zip(a, b, strict=True))


def dot(a, b):
    return sum(x * y for x, y in zip(a, b, strict=True))


def rotated(point, tilt, roll):
    x, y, z = point
    c, s = math.cos(tilt), math.sin(tilt)
    x, z = c * x + s * z, -s * x + c * z
    c, s = math.cos(roll), math.sin(roll)
    return c * x - s * y, s * x + c * y, z


def inverse_rotated(point, tilt, roll):
    return rotated(rotated(point, 0., -roll), -tilt, 0.)


def scaled_half(box):
    return multiply(box.half, box.scale)


def corners(box):
    return [add(box.center, rotated(multiply(signs, scaled_half(box)), box.tilt, box.roll))
            for signs in CORNER_SIGNS]


def gltf_node_translation(box):
    return subtract(box.center, rotated(multiply(LOCAL_CENTER, box.scale), box.tilt, box.roll))


def gltf_node_rotation(box):
    # glTF stores quaternion XYZW. The product is q_z(roll) * q_y(tilt).
    sy, cy = math.sin(box.tilt / 2), math.cos(box.tilt / 2)
    sz, cz = math.sin(box.roll / 2), math.cos(box.roll / 2)
    return -sz * sy, cz * sy, sz * cy, cz * cy


def write_fixture(work):
    data = bytearray()
    views, accessors, meshes = [], [], []

    def accessor(values, arity=3, *, bounds=False):
        indices = arity == 1
        data.extend(bytes(-len(data) % 4))
        offset = len(data)
        flat = values if indices else [number for value in values for number in value]
        data.extend(struct.pack(f"<{len(flat)}{'H' if indices else 'f'}", *flat))
        views.append({"buffer": 0, "byteOffset": offset, "byteLength": len(data) - offset})
        if indices:
            views[-1]["target"] = 34963
        item = {"bufferView": len(views) - 1, "componentType": 5123 if indices else 5126,
                "count": len(values), "type": "SCALAR" if indices else f"VEC{arity}"}
        if bounds:
            axes = tuple(zip(*values, strict=True))
            item.update({"min": list(map(min, axes)), "max": list(map(max, axes))})
        accessors.append(item)
        return len(accessors) - 1

    def mesh(center, half, material, *, split=False):
        vertices = [add(center, multiply(signs, half)) for signs in CORNER_SIGNS]
        attributes = {"POSITION": accessor(vertices, bounds=True),
                      "NORMAL": accessor([tuple(v / math.sqrt(3) for v in signs) for signs in CORNER_SIGNS])}
        halves = (BOX_FACES[:3], BOX_FACES[3:]) if split else (BOX_FACES,)
        primitives = []
        for half_faces in halves:
            indices = [index for a, b, c, d in half_faces for index in (a, b, c, a, c, d)]
            primitives.append({"attributes": attributes, "indices": accessor(indices, 1), "material": material})
        meshes.append({"primitives": primitives})
        return len(meshes) - 1

    def material(emissive):
        return {"emissiveFactor": emissive, "pbrMetallicRoughness": {"baseColorFactor": [0, 0, 0, 1],
                                                                    "metallicFactor": 0, "roughnessFactor": 1}}

    extension = "EXT_mesh_gpu_instancing"
    mesh_index = mesh(LOCAL_CENTER, HALF_EXTENT, 0, split=True)
    nodes = [{"name": "Duplicate parts", "mesh": mesh_index, "extensions": {extension: {"attributes": {
        "TRANSLATION": accessor([gltf_node_translation(box) for box in PARTS[:2]]),
        "ROTATION": accessor([gltf_node_rotation(box) for box in PARTS[:2]], 4),
    }}}}]
    nodes.extend({"name": f"Part {i+2}", "mesh": mesh_index, "translation": gltf_node_translation(box),
                  "rotation": gltf_node_rotation(box), "scale": box.scale} for i, box in enumerate(PARTS[2:]))
    nodes.extend({"name": f"Blocker {i}", "mesh": mesh((0, 0, 0), box.half, 1), "translation": box.center}
                 for i, box in enumerate(BLOCKERS))

    model, binary = work / "parts.gltf", work / "parts.bin"
    binary.write_bytes(data)
    sensor.write_json(model, {
        "asset": {"version": "2.0", "generator": "Container BOP regression"},
        "extensionsUsed": [extension], "extensionsRequired": [extension],
        "scene": 0, "scenes": [{"nodes": list(range(len(nodes)))}],
        "nodes": nodes, "meshes": meshes, "materials": [material([.6, .12, .03]), material([.08, .5, .15])],
        "buffers": [{"uri": binary.name, "byteLength": len(data)}], "bufferViews": views, "accessors": accessors,
    })
    labels = work / "labels.json"
    sensor.write_json(labels, {
        "schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0,
        "source": {"primary": fingerprint(model), "dependencies": [{"path": binary.name, **fingerprint(binary)}],
                   "metersPerSourceUnit": 1., "sceneIndex": 0},
        "classes": [{"semanticId": CLASS_ID, "name": "Machined part"}],
        "instances": [{"nodeIndex": max(0, i - 1), "instanceIndex": i if i < 2 else None,
                       "instanceId": part.instance, "semanticId": CLASS_ID} for i, part in enumerate(PARTS)],
    })
    spec, trajectory, splits = (work / name for name in ("camera.json", "trajectory.json", "splits.json"))
    sensor.write_json(spec, {"schema": "container.sensor-camera", "version": 1, "intrinsics": INTRINSICS,
                             "bop": True, "timing": {"ticksPerSecond": 12, "firstTick": 0, "lastTick": 3,
                                                     "framesPerSecondMilliHz": 4000}})
    sensor.write_json(trajectory, {
        "schema": "container.bim-robotics-simulation", "version": 1, "coordinateConvention": "ROS REP-103",
        "ticksPerSecond": 12, "history": [{"tick": tick, "seconds": tick / 12, "base": {
            "position": CAMERAS[tick // 3][0], "yaw": CAMERAS[tick // 3][1]}} for tick in range(4)],
    })
    sensor.write_json(splits, {"train": [0], "test": [1]})
    return model, labels, spec, trajectory, splits


def camera_origin(camera):
    (forward, left, up), _ = camera
    return -left, up, -forward


def to_opencv(point, camera):
    x, y, z = rotated(subtract(point, camera_origin(camera)), -camera[1], 0.)
    return x, -y, -z


def projected(point):
    x, y, z = point
    return FX * x / z + CX - .5, FY * y / z + CY - .5


def axis_interval(origin, direction, half):
    if abs(direction) < 1e-12:
        return (-math.inf, math.inf) if abs(origin) <= half else (math.inf, -math.inf)
    return tuple(sorted(((-half - origin) / direction, (half - origin) / direction)))


def box_depth(point, origin, half, box, camera):
    x, y = point
    ray = rotated(((x + .5 - CX) / FX, -(y + .5 - CY) / FY, -1.), camera[1], 0.)
    local = inverse_rotated(ray, box.tilt, box.roll)
    intervals = [axis_interval(p, d, h) for p, d, h in zip(origin, local, half, strict=True)]
    near, far = max(edge[0] for edge in intervals), min(edge[1] for edge in intervals)
    if near <= far and NEAR <= near <= FAR:
        return near
    return 0.


def box_silhouette(box, camera):
    view_corners = [to_opencv(corner, camera) for corner in corners(box)]
    lower_z, upper_z = min(p[2] for p in view_corners), max(p[2] for p in view_corners)
    if lower_z > FAR or upper_z < NEAR:
        return {}
    # This fixture uses positive-depth boxes. One crosses the lateral image
    # edge, and one lies entirely outside the clipping range.
    assert lower_z >= NEAR and upper_z <= FAR, view_corners
    xs, ys = zip(*(projected(point) for point in view_corners), strict=True)
    ox = range(max(-WIDTH, math.floor(min(xs))), min(2 * WIDTH, math.ceil(max(xs)) + 1))
    oy = range(max(-HEIGHT, math.floor(min(ys))), min(2 * HEIGHT, math.ceil(max(ys)) + 1))
    origin = inverse_rotated(subtract(camera_origin(camera), box.center), box.tilt, box.roll)
    half = scaled_half(box)
    depths = {}
    for y in oy:
        for x in ox:
            depth = box_depth((x, y), origin, half, box, camera)
            if depth:
                depths[x, y] = depth
    return depths


def in_image(point):
    x, y = point
    return 0 <= x < WIDTH and 0 <= y < HEIGHT


def expected_observations(camera):
    depths = {}
    silhouettes = {}
    for box in (*PARTS, *BLOCKERS):
        isolated = box_silhouette(box, camera)
        if box.instance:
            silhouettes[box.instance] = set(isolated)
        for point, depth in isolated.items():
            if in_image(point) and (point not in depths or depth < depths[point][0]):
                depths[point] = (depth, box.instance)
    return silhouettes, depths


def nearby_box_samples(point, box, camera, offsets=(-RASTER_SUBPIXEL_RADIUS, RASTER_SUBPIXEL_RADIUS)):
    origin = inverse_rotated(subtract(camera_origin(camera), box.center), box.tilt, box.roll)
    return [box_depth((point[0] + dx, point[1] + dy), origin, scaled_half(box), box, camera)
            for dx, dy in product(offsets, repeat=2)]


def verify_raster_witness(point, native_depth, native_instance, camera):
    # Fixed-point rasterization can move a grazing edge by a fraction of a
    # pixel. Bound deviations against independent neighbouring rays instead
    # of accepting a uniform depth or segmentation error everywhere.
    offsets = tuple(step * RASTER_SUBPIXEL_RADIUS / 4 for step in range(-4, 5))
    observations = list(zip(*(nearby_box_samples(point, box, camera, offsets) for box in (*PARTS, *BLOCKERS)),
                            strict=True))
    nearby = [min(((z, box.instance) for z, box in zip(depths, (*PARTS, *BLOCKERS), strict=True) if z),
                  default=(0., 0)) for depths in observations]
    compatible = [z for z, instance in nearby if instance == native_instance and bool(z) == bool(native_depth)]
    assert compatible and min(compatible) - DEPTH_FLOAT_TOLERANCE_METRES <= native_depth <= (
        max(compatible) + DEPTH_FLOAT_TOLERANCE_METRES), (point, native_depth, native_instance, nearby)


def read_json(path):
    return json.loads(path.read_bytes())


def paeth(a, b, c):
    target = a + b - c
    return min((a, b, c), key=lambda value: abs(value - target))


def read_png(path, color, bits, *, width=WIDTH, height=HEIGHT):
    """Decode fixture PNGs independently of the dataset writer."""
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    pos, compressed = 8, bytearray()
    header = None
    while pos < len(data):
        length, kind = struct.unpack_from(">I4s", data, pos)
        payload = data[pos+8:pos+8+length]
        checksum, = struct.unpack_from(">I", data, pos+8+length)
        assert zlib.crc32(kind + payload) == checksum, (path, kind)
        pos += 12 + length
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", payload)
        elif kind == b"IDAT":
            compressed.extend(payload)
        elif kind == b"IEND":
            break
    assert header == (width, height, bits, color, 0, 0, 0) and pos == len(data), (path, header)
    samples = {0: 1, 2: 3, 6: 4}[color]
    stride = samples * bits // 8
    size = stride * width
    raw = zlib.decompress(compressed)
    assert len(raw) == height * (size + 1), path
    previous = bytes(size)
    rows = []
    for row in range(height):
        offset = row * (size + 1)
        kind = raw[offset]
        assert kind < 5, (path, kind)
        line = bytearray(raw[offset+1:offset+1+size])
        if kind:
            for i in range(size):
                left = line[i-stride] if i >= stride else 0
                above = previous[i]
                if kind == 1:
                    prediction = left
                elif kind == 2:
                    prediction = above
                elif kind == 3:
                    prediction = (left + above) // 2
                else:
                    above_left = previous[i-stride] if i >= stride else 0
                    prediction = paeth(left, above, above_left)
                line[i] = (line[i] + prediction) & 255
        values = struct.unpack(f">{width * samples}{'H' if bits == 16 else 'B'}", line)
        rows.append(values)
        previous = line
    return rows


def read_ply_vertices(path):
    with path.open("r", encoding="ascii") as stream:
        assert stream.readline().strip() == "ply", path
        assert stream.readline().strip() == "format ascii 1.0", path
        vertex_count = 0
        vertex_properties = []
        is_vertex = False
        for line in stream:
            fields = line.split()
            if fields and fields[0] == "element":
                is_vertex = fields[1] == "vertex"
                if is_vertex:
                    vertex_count = int(fields[2])
            if is_vertex and fields and fields[0] == "property":
                vertex_properties.append(fields[-1])
            if fields == ["end_header"]:
                break
        assert vertex_count >= 8 and {"x", "y", "z"} <= set(vertex_properties), path
        indices = [vertex_properties.index(key) for key in ("x", "y", "z")]
        points = []
        for _ in range(vertex_count):
            values = tuple(map(float, stream.readline().split()))
            points.append(tuple(values[index] for index in indices))
        return points


def select_points(rows):
    assert set(value for row in rows for value in row) <= {0, 255}
    return {(x, y) for y, row in enumerate(rows) for x, value in enumerate(row) if value}


def assert_points(actual, expected, message, *, max_difference=0):
    missing, extra = expected - actual, actual - expected
    assert len(missing) + len(extra) <= max_difference, (message, len(missing), sorted(missing)[:10],
                                                         len(extra), sorted(extra)[:10])


def bbox(points):
    x, y = zip(*points, strict=True)
    return [min(x), min(y), max(x) - min(x), max(y) - min(y)]


def rows_3x3(values):
    assert len(values) == 9
    return [values[index:index+3] for index in (0, 3, 6)]


def close(actual, expected, tolerance, detail):
    assert len(actual) == len(expected), detail
    error = math.dist(actual, expected)
    assert error <= tolerance, (detail, actual, expected, error)
    return error


def verify_pose(entry, points, part, camera):
    R, t = rows_3x3(entry["cam_R_m2c"]), entry["cam_t_m2c"]
    for i, row in enumerate(R):
        close(tuple(dot(row, other) for other in R), tuple(int(i == j) for j in range(3)), 2e-6,
              "cam_R_m2c not orthonormal")
    (a, b, c), (d, e, f), (g, h, i) = R
    determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    close([determinant], [1.], 2e-6, "cam_R_m2c must be a proper rotation")
    local_bop_axes = ((1., 0., 0.), (0., 0., -1.), (0., 1., 0.))
    expected_axes = [to_opencv(add(camera_origin(camera), rotated(axis, part.tilt, part.roll)), camera)
                     for axis in local_bop_axes]
    for column, expected_direction in zip(zip(*R, strict=True), expected_axes, strict=True):
        close(column, expected_direction, 2e-6, "BOP Z-up model orientation in OpenCV camera")
    close(t, tuple(value * 1000 for value in to_opencv(part.center, camera)), .002, "model-centre translation in mm")
    expected = [to_opencv(point, camera) for point in corners(part)]
    transformed = [tuple((dot(row, point) + offset) / 1000 for row, offset in zip(R, t, strict=True))
                   for point in points]
    error = max(max(min(math.dist(actual, expected_point) for actual in transformed) for expected_point in expected),
                max(min(math.dist(actual, expected_point) for expected_point in expected) for actual in transformed))
    assert error < 2e-6, (part, "3D model landmark", error)
    # This projection uses the published OpenCV calibration and finds each
    # expected corner independently of PLY vertex or triangle ordering.
    expected_pixels = [projected(point) for point in expected]
    actual_pixels = [projected(point) for point in transformed]
    projection_error = max(min(math.dist(actual, point) for actual in actual_pixels) for point in expected_pixels)
    assert projection_error < .00015, (part, "projected model landmark", projection_error)
    return projection_error


def verify_model_info(model_id, values, vertices, part):
    for axis, coordinates in zip("xyz", zip(*vertices, strict=True), strict=True):
        lower, upper = min(coordinates), max(coordinates)
        close((lower + upper,), (0,), .002, (model_id, axis, "AABB center"))
        close((values[f"min_{axis}"], values[f"size_{axis}"]), (lower, upper - lower), .002,
              (model_id, axis, "models_info"))
    size = sorted(values[f"size_{axis}"] for axis in "xyz")
    close(size, sorted(value * 2000 for value in scaled_half(part)), .002, (model_id, "baked scale in mm"))
    close((values["diameter"],), (math.hypot(*scaled_half(part)) * 2000,), .002, (model_id, "model diameter"))


def verify_bop(output, raw, expected_revision):
    raw_manifest = read_json(raw / "dataset.json")
    assert (raw_manifest["sourceKind"], raw_manifest["frameCount"]) == ("gltf", 2), raw_manifest
    if expected_revision:
        assert raw_manifest["build"]["revision"] == expected_revision, raw_manifest["build"]
    assert raw_manifest["bopGeometry"] == "bop-geometry.json" and (raw / "bop-geometry.json").is_file()
    export = read_json(output / "export.json")
    bound = {entry["instanceId"]: entry for entry in export["instances"]}
    assert set(bound) == {box.instance for box in PARTS}, bound
    ids = {box.instance: bound[box.instance]["modelId"] for box in PARTS}
    assert len(set(ids.values())) == 2, ids
    assert len({ids[part.instance] for part in (*PARTS[:3], PARTS[-1])}) == 1, ids
    assert ids[PARTS[3].instance] != ids[PARTS[0].instance], ids
    model_info = read_json(output / "models" / "models_info.json")
    vertices = {model_id: read_ply_vertices(output / "models" / f"obj_{model_id:06d}.ply")
                for model_id in ids.values()}
    for part in PARTS:
        model_id = ids[part.instance]
        verify_model_info(model_id, model_info[str(model_id)], vertices[model_id], part)

    evidence = []
    reconciliation_count = 0
    for index, (split, camera) in enumerate(zip(("train", "test"), CAMERAS, strict=True)):
        scene = output / split / "000000"
        image_id = str(index)
        projection, gt, gt_info = (read_json(scene / f"{name}.json") for name in
                                   ("scene_camera", "scene_gt", "scene_gt_info"))
        assert list(projection) == list(gt) == list(gt_info) == [image_id], (scene, projection)
        close(projection[image_id]["cam_K"], [FX, 0., CX-.5, 0., FY, CY-.5, 0., 0., 1.], 1e-8, "BOP K")
        close([projection[image_id]["depth_scale"]], [DEPTH_SCALE], 1e-9, "BOP depth units")
        assert len(gt[image_id]) == len(gt_info[image_id]) == len(PARTS)
        rgb = read_png(scene / "rgb" / f"{index:06d}.png", color=2, bits=8)
        png_depth = read_png(scene / "depth" / f"{index:06d}.png", color=0, bits=16)
        full, depths = expected_observations(camera)
        raw_planes = sensor.read_exr(raw / f"frame-{index:08d}.exr", width=WIDTH, height=HEIGHT, expected_channels={
            "R": 2, "G": 2, "B": 2, "Z": 2, "ClassID": 0, "InstanceID": 0})
        max_depth_error = max_raster_error = 0.
        observed_depths = {}
        for y in range(HEIGHT):
            for x in range(WIDTH):
                position = (x, y)
                expected_depth, expected_id = depths.get(position, (0., 0))
                native_depth = raw_planes["Z"][y][x]
                native_id = raw_planes["InstanceID"][y][x]
                same_surface = expected_id == native_id and bool(expected_depth) == bool(native_depth)
                raster_error = abs(expected_depth - native_depth)
                if same_surface:
                    max_raster_error = max(max_raster_error, raster_error * 1000)
                if not same_surface or raster_error > DEPTH_FLOAT_TOLERANCE_METRES:
                    verify_raster_witness(position, native_depth, native_id, camera)
                assert raw_planes["ClassID"][y][x] == (CLASS_ID if native_id else 0), (index, position)
                if native_depth:
                    observed_depths[position] = (native_depth, native_id)
                stored = png_depth[y][x]
                error = abs(native_depth * 1000 - stored * DEPTH_SCALE)
                assert error <= DEPTH_SCALE / 2 + 1e-8 and bool(native_depth) == bool(stored), (index, position, error)
                max_depth_error = max(max_depth_error, error)
                r, g, b = rgb[y][3*x:3*x+3]
                if native_id:
                    assert r > g > b, (index, position, r, g, b)
                elif native_depth:
                    assert g > r and g > b, (index, position, r, g, b)
        part_stats = {}
        for part in PARTS:
            instance = part.instance
            index_in_gt = bound[instance]["gtIndex"]
            gt_entry, info = gt[image_id][index_in_gt], gt_info[image_id][index_in_gt]
            assert gt_entry["obj_id"] == ids[instance], (instance, gt_entry)
            error = verify_pose(gt_entry, vertices[ids[instance]], part, camera)
            stem = f"{index:06d}_{index_in_gt:06d}.png"
            mask = select_points(read_png(scene / "mask" / stem, color=0, bits=8))
            visible = select_points(read_png(scene / "mask_visib" / stem, color=0, bits=8))
            expected_visible = {point for point, (_, value) in observed_depths.items() if value == instance}
            supplementary = expected_visible - full[instance]
            reconciliation_count += len(supplementary)
            silhouette = full[instance] | supplementary
            inside = {point for point in silhouette if in_image(point)}
            assert_points(mask, inside, (index, instance, "amodal mask"))
            assert_points(visible, expected_visible, (index, instance, "visible mask"))
            depth_count = sum(point in observed_depths for point in inside)
            assert (info["px_count_all"], info["px_count_valid"], info["px_count_visib"]) == (
                len(silhouette), depth_count, len(visible)), (index, instance, info)
            expected_fraction = len(visible) / len(silhouette) if silhouette else 0.
            close([info["visib_fract"]], [expected_fraction], 1e-12, (index, instance, "visibility"))
            if visible:
                assert info["bbox_obj"] == bbox(silhouette) and info["bbox_visib"] == bbox(visible), (index, instance, info)
            else:
                assert info["bbox_obj"] == info["bbox_visib"] == [-1] * 4, (index, instance, info)
            part_stats[instance] = {"modelId": ids[instance], "amodal": len(silhouette),
                                    "validDepth": depth_count, "visible": len(visible), "visibility": expected_fraction,
                                    "reconciledEdgePixels": sorted(supplementary),
                                    "maxLandmarkProjectionErrorPixels": error}
        evidence.append({"split": split, "imageId": index, "maxDepthPngErrorMillimetres": max_depth_error,
                         "maxNativeRasterDepthErrorMillimetres": max_raster_error, "instances": part_stats})
    assert export["visibleEdgePixelsReconciled"] == reconciliation_count, export
    return {"build": raw_manifest["build"], "images": evidence, "visibleEdgePixelsReconciled": reconciliation_count}


def verify_official_toolkit(output, evidence, checkout):
    if checkout:
        sys.path.insert(0, str(checkout))
    import numpy as np
    from bop_toolkit_lib import inout, misc, visibility

    toolkit_path = Path(inout.__file__).resolve()
    if checkout:
        assert toolkit_path.is_relative_to(checkout), toolkit_path
    mapping = {row["instanceId"]: row for row in read_json(output / "export.json")["instances"]}
    models = inout.load_json(output / "models" / "models_info.json", keys_to_int=True)
    meshes = {key: inout.load_ply(output / "models" / f"obj_{key:06d}.ply") for key in models}
    for model in meshes.values():
        assert model["pts"].shape[1] == model["faces"].shape[1] == model["normals"].shape[1] == 3
    toolkit_samples = 0
    for row, camera in zip(evidence["images"], CAMERAS, strict=True):
        scene, image_id = output / row["split"] / "000000", row["imageId"]
        cam = inout.load_scene_camera(scene / "scene_camera.json")[image_id]
        gt = inout.load_scene_gt(scene / "scene_gt.json")[image_id]
        info = inout.load_json(scene / "scene_gt_info.json", keys_to_int=True)[image_id]
        rgb = inout.load_im(scene / "rgb" / f"{image_id:06d}.png")
        depth = inout.load_depth(scene / "depth" / f"{image_id:06d}.png") * cam["depth_scale"]
        assert cam["cam_K"].shape == (3, 3) and rgb.shape == (HEIGHT, WIDTH, 3) and depth.shape == (HEIGHT, WIDTH)
        depth_distance = misc.depth_im_to_dist_im_fast(depth, cam["cam_K"])
        for part in PARTS:
            index = mapping[part.instance]["gtIndex"]
            entry = gt[index]
            assert entry["cam_R_m2c"].shape == (3, 3) and entry["cam_t_m2c"].shape == (3, 1)
            actual = misc.project_pts(meshes[entry["obj_id"]]["pts"], cam["cam_K"],
                                      entry["cam_R_m2c"], entry["cam_t_m2c"])
            expected = [projected(to_opencv(point, camera)) for point in corners(part)]
            assert max(min(math.dist(vertex, point) for vertex in actual) for point in expected) < .00015
            rendered = np.zeros((HEIGHT, WIDTH), dtype=np.float64)
            for (x, y), z in box_silhouette(part, camera).items():
                if in_image((x, y)):
                    rendered[y, x] = z * 1000
            for x, y in row["instances"][part.instance]["reconciledEdgePixels"]:
                rendered[y, x] = min(z for z in nearby_box_samples((x, y), part, camera) if z) * 1000
            stem = f"{image_id:06d}_{index:06d}.png"
            mask = inout.load_im(scene / "mask" / stem) != 0
            visible_mask = inout.load_im(scene / "mask_visib" / stem) != 0
            assert np.array_equal(mask, rendered > 0) and np.count_nonzero(visible_mask) == info[index]["px_count_visib"]
            # The independent fixture has > 25 mm separation at occlusions.
            # This tolerance covers depth-PNG quantization and grazing-face
            # rasterization, while staying well below occluder separation.
            isolated_distance = misc.depth_im_to_dist_im_fast(rendered, cam["cam_K"])
            official_visibility = visibility.estimate_visib_mask_gt(
                depth_distance, isolated_distance, delta=1., visib_mode="bop19")
            assert np.array_equal(official_visibility, visible_mask), (image_id, index)
            toolkit_samples += 1
    commit = None
    if checkout and (checkout / ".git").exists():
        commit = subprocess.check_output(["git", "-C", str(checkout), "rev-parse", "HEAD"], text=True).strip()
    return {"toolkitFile": str(toolkit_path), "toolkitRevision": commit, "verifiedInstances": toolkit_samples}


def verify_masked_part_rejected(renderer, work, command, model, labels):
    masked_model, masked_labels = work / "masked.gltf", work / "masked-labels.json"
    gltf = read_json(model)
    gltf["materials"][0].update({"alphaMode": "MASK", "alphaCutoff": .5})
    gltf["materials"][0]["pbrMetallicRoughness"]["baseColorFactor"][3] = 0.
    sensor.write_json(masked_model, gltf)
    sidecar = read_json(labels)
    sidecar["source"]["primary"] = fingerprint(masked_model)
    sensor.write_json(masked_labels, sidecar)
    rejected = work / "rejected-mask"
    invocation = command.copy()
    for option, path in (("--model", masked_model), ("--sensor-gltf-labels", masked_labels),
                         ("--sensor-output", rejected)):
        invocation[invocation.index(option) + 1] = str(path)
    run_validated(renderer, work, invocation, "rejected-mask", failure="requires opaque annotated parts")
    assert not (rejected / "dataset.json").exists(), rejected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--expected-revision")
    parser.add_argument("--bop-toolkit", type=Path, help="source checkout of the official BOP Toolkit")
    parser.add_argument("--require-toolkit", action="store_true", help="require the official reader with its dependencies")
    args = parser.parse_args()
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_SENSOR_CAMERA") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SENSOR_CAMERA=1 to run the BOP capture")
        return 77
    if not args.generate_only and args.renderer is None:
        parser.error("--renderer is required for the native BOP capture")
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=args.managed_output)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=root)) if args.managed_output else root
    print(f"BOP pose regression artifacts: {work}", flush=True)
    model, labels, spec, trajectory, splits = write_fixture(work)
    if args.generate_only:
        return 0
    renderer = args.renderer.resolve(strict=True)
    raw, output = work / "capture", work / "bop"
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    command = [
        "--model", str(model), "--import-scale", "1", "--hidden", "--no-ui", "--validation",
        "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa", "--no-bloom",
        "--no-ray-query", "--no-ddgi", "--sky", "plain", "--sky-horizon", "0", "0", "0",
        "--environment-intensity", "0", "--directional-intensity", "0", "--bounce-intensity", "0",
        "--sensor-camera", str(spec), "--sensor-gltf-labels", str(labels), "--sensor-output", str(raw),
        "--sensor-trajectory", str(trajectory),
    ]
    run_validated(renderer, work, command, "renderer")
    subprocess.run([sys.executable, "-B", str(ROOT / "tools" / "export_bop_dataset.py"),
                    "--dataset", str(raw), "--output", str(output), "--splits", str(splits),
                    "--depth-scale", str(DEPTH_SCALE)], cwd=ROOT, check=True)
    evidence = verify_bop(output, raw, args.expected_revision)
    checkout = args.bop_toolkit.resolve(strict=True) if args.bop_toolkit else None
    if checkout or args.require_toolkit:
        evidence["officialToolkit"] = verify_official_toolkit(output, evidence, checkout)
    verify_masked_part_rejected(renderer, work, command, model, labels)
    evidence["rejectedAlphaMaskedPart"] = True
    sensor.write_json(work / "results.json", evidence)
    print("PASS BOP object poses, model sharing, depth, amodal and visible masks, and truncation", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
