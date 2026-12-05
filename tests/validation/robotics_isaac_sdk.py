"""Optional Isaac Sim 6.2.0 / Isaac Lab 3.0.0 GA interoperability checks.

Importing this module does not import OpenUSD or start Kit. ``run_sdk`` belongs
in a one-shot SDK Python process: owned Kit shutdown waits until its evidence
has been written, and its exit status is allowed to reach the worker.
No OpenUSD-only substitute is used when a requested SDK is unavailable.
"""

from __future__ import annotations

import ast
import hashlib
import json
import math
from pathlib import Path, PurePosixPath, PureWindowsPath
from statistics import median
import struct
import sys
from time import monotonic
import traceback
import zlib


POSITION_TOLERANCE_METERS = 2e-5
ANGLE_TOLERANCE_RADIANS = 2e-5
RAY_TOLERANCE_METERS = 2e-5
RAY_NORMAL_COMPONENT_TOLERANCE = 2e-5
RESOLUTION = (256, 256)
DLSS_QUALITY_MODE = 2
MAX_LOAD_UPDATES = 180
MAX_QUERY_UPDATES = 180
MAX_RENDER_UPDATES = 60
PHASE_TIMEOUT_SECONDS = 60.0
ISAAC_SIM_RELEASE = "6.2.0"
SDK_REPORT_SCHEMA = "container.robotics-isaac-sdk"
RENDER_ARTIFACTS = ("rgba.npy", "semantic-ids.npy", "semantic-info.json", "rgb.png")
MAX_RENDER_ARTIFACT_BYTES = 1024 * 1024
MAX_NPY_HEADER_BYTES = 1024
MIN_WALL_PIXELS = 64
# NVIDIA's 6.2.0 x86-64 installers and app wheels retain this runtime stamp.
ISAAC_SIM_GA_RUNTIME_STAMP = (
    ISAAC_SIM_RELEASE, "rc.14", "6", "2", "0", "rc", "14", "release.52805.02189a84.gl",
)

REFERENCES = {
    "simulationApp": "https://docs.isaacsim.omniverse.nvidia.com/6.2.0/py/source/extensions/isaacsim.simulation_app/docs/index.html",
    "isaacSimRelease": "https://github.com/isaac-sim/IsaacSim/releases/tag/v6.2.0",
    "isaacSimDownloads": "https://docs.isaacsim.omniverse.nvidia.com/6.2.0/installation/download.html#latest-release",
    "isaacSimAppWheels": "https://pypi.nvidia.com/isaacsim-app/",
    "labAppLauncher": "https://isaac-sim.github.io/IsaacLab/v3.0.0/source/api/lab/isaaclab.app.html",
    "labLauncherSource": "https://github.com/isaac-sim/IsaacLab/blob/v3.0.0/source/isaaclab/isaaclab/app/app_launcher.py",
    "worldTransforms": "https://docs.omniverse.nvidia.com/kit/docs/omni.usd/1.19.12/omni.usd/omni.usd.get_world_transform_matrix.html",
    "physxQueries": "https://docs.omniverse.nvidia.com/kit/docs/omni_physics/110.1/extensions/runtime/source/omni.physx/docs/dev_guide/scene_queries.html",
    "replicator": "https://docs.omniverse.nvidia.com/kit/docs/omni_replicator/1.13.30/source/extensions/omni.replicator.core/docs/API.html",
    "replicatorCameraSettings": "https://docs.isaacsim.omniverse.nvidia.com/6.2.0/replicator_tutorials/tutorial_replicator_getting_started.html",
    "semanticCompatibility": "https://nvidia.github.io/simready-foundation/latest/guides/semantic_labels/semantic_labels.html",
}


def _require(condition, message):
    if not condition:
        raise RuntimeError(message)


def _json_value(value):
    if isinstance(value, Path):
        return str(value)
    if isinstance(value, dict):
        return {str(key): _json_value(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_json_value(item) for item in value]
    if type(value) is float and not math.isfinite(value):
        return repr(value)
    if value is None or type(value) in (bool, int, float, str):
        return value
    if hasattr(value, "tolist"):
        return _json_value(value.tolist())
    return str(value)


def _write_json(path, value):
    temporary = path.with_suffix(path.suffix + ".tmp")
    with temporary.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(_json_value(value), stream, indent=2, sort_keys=True, allow_nan=False)
        stream.write("\n")
    temporary.replace(path)


def _fingerprint(path):
    digest = hashlib.sha256()
    size = 0
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
            size += len(block)
    return {"sha256": digest.hexdigest(), "byteSize": size}


def _check_vector(actual, expected, tolerance, label):
    _require(len(actual) == len(expected) and all(
        math.isfinite(float(value)) and math.isclose(float(value), float(target), rel_tol=0., abs_tol=tolerance)
        for value, target in zip(actual, expected)), f"{label}: expected {expected}, got {actual}")


def _pose_axes(yaw):
    cosine, sine = math.cos(yaw), math.sin(yaw)
    return {"forward": [cosine, sine, 0.], "left": [-sine, cosine, 0.], "up": [0., 0., 1.]}


def _ga_version(actual, expected, label):
    # Build metadata does not change the GA release. Pre-release tags do.
    core = str(actual).split("+", 1)[0]
    _require(core == expected, f"Unsupported {label} version {actual!r}; this lane targets {expected} GA")


def _check_isaac_sim_version(raw_version):
    _require(len(raw_version) == 8, f"Unexpected Isaac Sim runtime version: {raw_version!r}")
    release, prerelease, _, _, _, pretag, prebuild, _ = raw_version
    _ga_version(release, ISAAC_SIM_RELEASE, "Isaac Sim")
    if prerelease or pretag or prebuild:
        _require(tuple(raw_version) == ISAAC_SIM_GA_RUNTIME_STAMP,
                 f"Isaac Sim prerelease is not supported: {raw_version!r}")
    return ISAAC_SIM_RELEASE


def _witness_rows(receipt, key, field, expected):
    rows = receipt.get(key)
    _require(isinstance(rows, list) and all(isinstance(row, dict) for row in rows)
             and [row.get(field) for row in rows] == expected, f"Missing or incorrect {key} in the SDK receipt")
    return rows


def verify_sdk_receipt(report, backend, bundle, evidence, *, allow_relocated=False):
    """Verify the persisted worker evidence without importing the optional SDK."""
    from robotics_isaac_compare import PRODUCTS, check_vector, entity_id, finite_number, vector
    from robotics_usd_roundtrip import SEMANTIC_KINDS

    _require(isinstance(report, dict) and report.get("schema") == SDK_REPORT_SCHEMA
             and type(report.get("version")) is int and report["version"] == 1
             and report.get("backend") == backend and report.get("status") == "passed" and report.get("passed") is True,
             "The SDK did not record a passed comparison with the expected receipt schema")
    recorded_stage = report.get("stage")
    if allow_relocated:
        # A copied receipt keeps its producer path as provenance. Only the
        # locally verified bundle and its fingerprints identify the inputs.
        stage_matches = isinstance(recorded_stage, str) and any(
            path.is_absolute() and path.name == bundle["stage"].name
            for path in (PurePosixPath(recorded_stage), PureWindowsPath(recorded_stage)))
    else:
        stage_matches = recorded_stage == str(bundle["stage"])
    _require(report.get("bundleManifestSha256") == bundle["bundleManifestSha256"] and stage_matches
             and report.get("inputFingerprints") == bundle["inputFingerprints"],
             "SDK receipt refers to a different bundle, stage, or scene")
    raw_version = report.get("isaacSimVersionRaw")
    _require(isinstance(raw_version, list) and report.get("isaacSimRelease") == _check_isaac_sim_version(raw_version),
             "SDK receipt is missing the supported Isaac Sim runtime version")
    if backend == "isaac-lab":
        _ga_version(report.get("isaacLabVersion"), "3.0.0", "Isaac Lab")

    stage = report.get("stageVerification")
    _require(isinstance(stage, dict) and all(stage.get(key) == bundle[key] for key in (
        "bundleVersion", "ticksPerSecond", "witnessTicks", "samples", "rays")),
        "SDK receipt is missing the verified stage or its native witnesses")
    products = stage.get("products")
    _require(isinstance(products, dict) and set(products) == {str(source_id) for source_id in PRODUCTS},
             "SDK receipt is missing verified IFC products")
    for source_id, (ifc_class, _) in PRODUCTS.items():
        product = products[str(source_id)]
        _require(isinstance(product, dict) and product.get("guid") == f"{source_id:022d}"
                 and product.get("entityId") == entity_id(source_id) and product.get("ifcClass") == ifc_class,
                 f"SDK receipt has incorrect IFC identity for #{source_id}")
        expected_label = SEMANTIC_KINDS[ifc_class]
        _require(product.get("labels") == [expected_label],
                 f"#{source_id} {ifc_class}: expected {expected_label} class label in the SDK receipt, "
                 f"got {product.get('labels')!r}")

    samples = {sample["tick"]: sample for sample in bundle["samples"]}
    for row in _witness_rows(report, "poseWitnesses", "tick", bundle["witnessTicks"]):
        tick = row["tick"]
        _require(type(tick) is int, "SDK receipt has a non-integer Kit robot tick")
        expected = samples[tick]
        label = f"Kit robot tick {tick}"
        seconds = finite_number(row.get("kitSeconds"), f"{label} timeline time")
        yaw = finite_number(row.get("yawRadians"), f"{label} yaw")
        _require(math.isclose(seconds, tick / bundle["ticksPerSecond"], rel_tol=0., abs_tol=1e-9)
                 and abs(math.remainder(yaw - expected["yawRadians"], math.tau)) <= ANGLE_TOLERANCE_RADIANS,
                 f"{label}: SDK receipt time or heading differs from the native pose")
        position = vector(row.get("positionMeters"), f"{label} position")
        check_vector(position, expected["positionMeters"], f"{label} position", POSITION_TOLERANCE_METERS)
        axes = []
        for field, expected_axis in _pose_axes(expected["yawRadians"]).items():
            axis = vector(row.get(field), f"{label} {field}")
            check_vector(axis, expected_axis, f"{label} {field}", ANGLE_TOLERANCE_RADIANS)
            axes.append(axis)

        # Gf uses row vectors. Rows 0–2 are the transformed unit axes and the
        # last row holds translation. The final column makes the matrix affine.
        matrix = row.get("worldMatrixRows")
        _require(isinstance(matrix, list) and len(matrix) == 4
                 and all(isinstance(part, list) and len(part) == 4 for part in matrix),
                 f"{label} worldMatrixRows must contain four rows of four finite numbers")
        affine_rows = [axis + [0.] for axis in axes]
        affine_rows.append(position + [1.])
        for index, (part, expected_part) in enumerate(zip(matrix, affine_rows, strict=True)):
            matrix_label = f"{label} worldMatrixRows row {index}"
            check_vector([finite_number(value, matrix_label) for value in part], expected_part, matrix_label, 1e-9)

    rays = bundle["rays"]
    names = [ray["name"] for ray in rays]
    colliders = stage.get("colliders")
    expected_colliders = {str(ray["sourceId"]) for ray in rays if ray["sourceId"] is not None}
    _require(isinstance(colliders, dict) and set(colliders) == expected_colliders and
             all(isinstance(path, str) and path.startswith("/World/") for path in colliders.values()),
             "SDK receipt is missing the verified IFC colliders")
    usd_rays = _witness_rows(stage, "usdRayWitnesses", "name", names)
    physx_rays = _witness_rows(report, "rayWitnesses", "name", names)
    usd_fields = {"sourceId", "colliderPath", "faceIndex", "distanceMeters", "positionMeters", "normalWorld"}
    for ray, usd, physx in zip(rays, usd_rays, physx_rays, strict=True):
        hit = physx.get("actual")
        source_id = ray["sourceId"]
        collider = colliders.get(str(source_id))
        label = f"PhysX {ray['name']}"
        usd_label = f"OpenUSD collider ray {ray['name']}"
        is_hit = source_id is not None
        _require(physx.get("expected") == ray and isinstance(hit, dict) and hit.get("hit") is is_hit,
                 f"{label}: SDK receipt does not match the native collision witness")
        _require(usd_fields <= usd.keys() and usd["sourceId"] == source_id and usd["colliderPath"] == collider,
                 f"{usd_label}: SDK receipt does not match the native collision witness")
        if not is_hit:
            _require(all(usd[field] is None for field in usd_fields), f"{usd_label}: miss must have null hit evidence")
            continue
        _require((hit.get("collision") or hit.get("rigidBody")) == collider, f"{label}: unexpected IFC collider")
        distance = finite_number(hit.get("distance"), f"{label} distance")
        position = [origin + component * ray["distanceMeters"]
                    for origin, component in zip(ray["originMeters"], ray["direction"])]
        check_vector([distance], [ray["distanceMeters"]], f"{label} distance", RAY_TOLERANCE_METERS)
        check_vector(vector(hit.get("position"), f"{label} position"), position, f"{label} position", RAY_TOLERANCE_METERS)
        check_vector(vector(hit.get("normal"), f"{label} normal"), ray["normalWorld"], f"{label} normal",
                     RAY_NORMAL_COMPONENT_TOLERANCE)

        face = usd["faceIndex"]
        _require(type(face) is int and face >= 0, f"{usd_label}: expected a nonnegative triangle face index")
        usd_distance = finite_number(usd["distanceMeters"], f"{usd_label} distance")
        check_vector([usd_distance], [ray["distanceMeters"]], f"{usd_label} distance")
        check_vector(vector(usd["positionMeters"], f"{usd_label} position"), position, f"{usd_label} position")
        check_vector(vector(usd["normalWorld"], f"{usd_label} normal"), ray["normalWorld"], f"{usd_label} normal")

    settings = report.get("renderSettings")
    _require(isinstance(settings, dict), "SDK receipt is missing the expected camera settings and DLSS Quality mode")
    resolution, mode = settings.get("resolution"), settings.get("dlssExecMode")
    _require(resolution == list(RESOLUTION) and all(type(value) is int for value in resolution)
             and type(mode) is int and mode == DLSS_QUALITY_MODE,
             "SDK receipt is missing the expected camera settings and DLSS Quality mode")
    render = report.get("renderWitness")
    _require(isinstance(render, dict) and render.get("resolution") == list(RESOLUTION),
             "SDK receipt is missing the expected camera resolution")
    labeled, red = (render.get(key) for key in ("centerRegionLabelPixels", "centerRegionRedLabelPixels"))
    _require(type(labeled) is int and type(red) is int and MIN_WALL_PIXELS <= red <= labeled <= math.prod(RESOLUTION) // 4,
             "SDK receipt is missing the semantic red wall camera witness")
    artifacts = report.get("renderArtifacts")
    _require(isinstance(artifacts, dict) and set(artifacts) == set(RENDER_ARTIFACTS),
             "SDK receipt is missing required render artifacts")
    saved = {name: _read_render_artifact(evidence / name, artifacts[name]) for name in RENDER_ARTIFACTS}
    _verify_render_witness(saved, render, products["27"].get("labels"))


def _close_app(app, report):
    # Lab 3.0's Kit proxy can terminate Python in close(). The SDK receipt must
    # already exist, and SystemExit must reach the worker instead of becoming
    # an ignored atexit exception with an accidental successful process status.
    code = 0 if report.get("passed") else 1
    app.close(exit_code=code)


def _launch(backend, report):
    common = {"headless": True, "width": RESOLUTION[0], "height": RESOLUTION[1], "multi_gpu": False}
    if backend == "isaac-sim":
        from isaacsim import SimulationApp

        # Start Kit first, then let its own pxr validate dependencies before
        # the requested bundle is opened in the live omni.usd context.
        app = SimulationApp({**common, "sync_loads": True, "fast_shutdown": False})
        launcher = app
    else:
        import isaaclab
        from isaaclab.app import AppLauncher

        report["isaacLabVersion"] = str(isaaclab.__version__)
        _ga_version(report["isaacLabVersion"], "3.0.0", "Isaac Lab")
        launcher = AppLauncher({**common, "enable_cameras": True, "device": "cpu", "livestream": 0})
        app = launcher.app
        # GA KitLauncher forwards an explicit allowlist of SimulationApp fields;
        # fast_shutdown is not in that list. The worker handles native exit.
    return app, launcher


def _enable_extension(app, name):
    import omni.kit.app

    manager = omni.kit.app.get_app().get_extension_manager()
    _require(manager.set_extension_enabled_immediate(name, True) is not False,
             f"Cannot enable required SDK extension {name}")
    app.update()


def _open_context_stage(app, stage_path):
    import omni.usd

    context = omni.usd.get_context()
    stage = context.get_stage()
    if stage is None or Path(stage.GetRootLayer().realPath).resolve() != stage_path:
        _require(context.open_stage(str(stage_path)) is not False, f"Kit could not open {stage_path}")
    deadline = monotonic() + PHASE_TIMEOUT_SECONDS
    for _ in range(MAX_LOAD_UPDATES):
        app.update()
        stage = context.get_stage()
        loading = context.get_stage_loading_status()
        if (stage is not None and Path(stage.GetRootLayer().realPath).resolve() == stage_path
                and loading[2] == 0):
            return stage
        if monotonic() >= deadline:
            break
    raise RuntimeError(f"Kit did not finish loading the requested stage {stage_path}")


def _seek(app, timeline, seconds):
    timeline.pause()
    timeline.set_current_time(seconds)
    timeline.commit()
    app.update()
    measured = float(timeline.get_current_time())
    _require(math.isfinite(measured) and math.isclose(measured, seconds, rel_tol=0., abs_tol=1e-9),
             f"Kit timeline did not seek: expected {seconds}, got {measured}")
    return measured


def _pose_witnesses(app, stage, bundle, report):
    import omni.timeline
    import omni.usd
    from pxr import Gf, Usd

    timeline = omni.timeline.get_timeline_interface()
    robot = stage.GetPrimAtPath("/World/ReplayRobot")
    _require(robot.IsValid(), "Kit stage lacks /World/ReplayRobot")
    rate = bundle["ticksPerSecond"]
    _require(math.isclose(stage.GetTimeCodesPerSecond(), rate, rel_tol=0., abs_tol=1e-9),
             "Kit stage timeCodesPerSecond differs from the committed simulation")
    samples = {sample["tick"]: sample for sample in bundle["samples"]}
    measured = []
    for tick in bundle["witnessTicks"]:
        expected = samples[tick]
        seconds = _seek(app, timeline, tick / rate)
        # This is the actual Kit context's animated Xform at the measured Kit
        # timeline time. No xform operations or poses are authored or reset.
        matrix = omni.usd.get_world_transform_matrix(robot, Usd.TimeCode(seconds * rate))
        position = list(matrix.ExtractTranslation())
        forward = list(matrix.TransformDir(Gf.Vec3d(1., 0., 0.)))
        left = list(matrix.TransformDir(Gf.Vec3d(0., 1., 0.)))
        up = list(matrix.TransformDir(Gf.Vec3d(0., 0., 1.)))
        yaw = math.atan2(forward[1], forward[0])
        expected_yaw = expected["yawRadians"]
        yaw_error = math.remainder(yaw - expected_yaw, math.tau)
        witness = {"tick": tick, "kitSeconds": seconds, "positionMeters": position,
                   "yawRadians": yaw, "yawErrorRadians": yaw_error,
                   "forward": forward, "left": left, "up": up,
                   "worldMatrixRows": [[float(matrix[row][column]) for column in range(4)] for row in range(4)]}
        measured.append(witness)
        report["poseWitnesses"] = measured
        _check_vector(position, expected["positionMeters"], POSITION_TOLERANCE_METERS, f"Kit robot tick {tick} position")
        for field, expected_axis in _pose_axes(expected_yaw).items():
            _check_vector(witness[field], expected_axis, ANGLE_TOLERANCE_RADIANS, f"Kit robot tick {tick} {field}")
        _require(abs(yaw_error) <= ANGLE_TOLERANCE_RADIANS, f"Kit robot tick {tick} yaw mismatch")
    _seek(app, timeline, 0.)


def _physics_witnesses(app, bundle, verified, report):
    import carb
    import omni.physx
    import omni.timeline
    from robotics_isaac_compare import vector

    timeline = omni.timeline.get_timeline_interface()
    query = omni.physx.get_physx_scene_query_interface()
    hit_rays = [ray for ray in bundle["rays"] if ray["sourceId"] is not None]
    _require(len(hit_rays) >= 3 and any(ray["sourceId"] is None for ray in bundle["rays"]),
             "SDK fixture must contain wall, floor and miss witnesses")

    def cast(ray):
        return query.raycast_closest(carb.Float3(*ray["originMeters"]), carb.Float3(*ray["direction"]),
                                     float(ray["maxDistanceMeters"]))

    timeline.play()
    timeline.commit()
    try:
        deadline = monotonic() + PHASE_TIMEOUT_SECONDS
        for _ in range(MAX_QUERY_UPDATES):
            app.update()
            # A miss before PhysX has populated the scene proves nothing.
            if all(cast(ray).get("hit", False) for ray in hit_rays):
                break
            if monotonic() >= deadline:
                raise RuntimeError("PhysX did not populate all expected fixture colliders")
        else:
            raise RuntimeError("PhysX fixture cooking did not complete within the update bound")
        witnesses = []
        for ray in bundle["rays"]:
            hit = cast(ray)
            actual = _json_value(hit)
            if hit.get("hit", False) and "position" in hit:
                actual["position"] = [float(component) for component in hit["position"]]
            witness = {"name": ray["name"], "expected": ray, "actual": actual}
            witnesses.append(witness)
            report["rayWitnesses"] = witnesses
            if ray["sourceId"] is None:
                _require(not hit.get("hit", False), f"PhysX {ray['name']}: expected a miss, got {hit}")
                continue
            _require(hit.get("hit", False), f"PhysX {ray['name']}: missing expected hit")
            collider = str(hit.get("collision") or hit.get("rigidBody"))
            expected_path = str(verified["colliders"][ray["sourceId"]])
            _require(collider == expected_path,
                     f"PhysX {ray['name']}: expected {expected_path}, hit {collider}")
            _check_vector([hit["distance"]], [ray["distanceMeters"]], RAY_TOLERANCE_METERS,
                          f"PhysX {ray['name']} distance")
            expected_position = [origin + component * ray["distanceMeters"]
                                 for origin, component in zip(ray["originMeters"], ray["direction"])]
            _check_vector(hit["position"], expected_position, RAY_TOLERANCE_METERS,
                          f"PhysX {ray['name']} hit position")
            # Both queries use the authored Z-up world. Preserve the sign and
            # magnitude so a flipped or nonunit normal cannot pass.
            raw_normal = hit.get("normal")
            try:
                components = list(raw_normal) if not isinstance(raw_normal, (str, bytes, bytearray, dict)) else None
            except TypeError:
                components = None
            label = f"PhysX {ray['name']} hit normal"
            actual["normal"] = vector(components, label)
            _check_vector(actual["normal"], ray["normalWorld"], RAY_NORMAL_COMPONENT_TOLERANCE, label)
    finally:
        timeline.pause()
        timeline.commit()


def _class_tokens(value):
    if isinstance(value, dict):
        return _class_tokens(value.get("class", []))
    if isinstance(value, str):
        return {part.strip().casefold() for part in value.split(",") if part.strip()}
    if isinstance(value, (list, tuple)):
        return set().union(*(_class_tokens(item) for item in value)) if value else set()
    return set()


def _read_render_artifact(path, expected):
    _require(path.is_file() and path.resolve(strict=True) == path, f"Missing local SDK render artifact {path.name}")
    with path.open("rb") as stream:
        contents = stream.read(MAX_RENDER_ARTIFACT_BYTES + 1)
    _require(0 < len(contents) <= MAX_RENDER_ARTIFACT_BYTES, f"Invalid size for SDK render artifact {path.name}")
    fingerprint = {"sha256": hashlib.sha256(contents).hexdigest(), "byteSize": len(contents)}
    _require(fingerprint == expected, f"SDK render artifact {path.name} differs from its receipt")
    return contents


def _read_npy_plane(contents, name, shapes, scalar_sizes):
    # The worker writes fixed-size scalar arrays from C-order copies. Read the
    # NumPy header as data and require the complete expected scalar payload.
    version = contents[6:8]
    _require(contents.startswith(b"\x93NUMPY") and version in (b"\x01\x00", b"\x02\x00", b"\x03\x00"),
             f"{name}: expected a NumPy array")
    header_start = 10 if version == b"\x01\x00" else 12
    header_size = int.from_bytes(contents[8:header_start], "little")
    header_end = header_start + header_size
    _require(0 < header_size <= MAX_NPY_HEADER_BYTES and header_end <= len(contents)
             and contents[header_end - 1] == 10, f"{name}: invalid NumPy header length")
    try:
        header = ast.literal_eval(contents[header_start:header_end].decode("ascii").strip())
    except (UnicodeError, ValueError, SyntaxError) as error:
        raise RuntimeError(f"{name}: invalid NumPy array header") from error
    _require(isinstance(header, dict) and header.keys() == {"descr", "fortran_order", "shape"},
             f"{name}: missing NumPy array metadata")
    shape, dtype = header["shape"], header["descr"]
    _require(header["fortran_order"] is False and shape in shapes
             and all(type(dimension) is int for dimension in shape)
             and isinstance(dtype, str) and dtype in scalar_sizes,
             f"{name}: invalid NumPy camera array shape, dtype or order")
    payload = contents[header_end:]
    _require(len(payload) == math.prod(shape) * scalar_sizes[dtype], f"{name}: incorrect NumPy array payload length")
    return payload, shape, dtype


def _verify_rgb_png(contents, rgb):
    # The worker writes one noninterlaced RGB8 PNG with one unfiltered row per
    # scanline. Decode that layout without depending on Kit or an image package.
    _require(contents.startswith(b"\x89PNG\r\n\x1a\n"), "rgb.png: expected a PNG image")
    offset = 8
    chunks = {}
    for kind in (b"IHDR", b"IDAT", b"IEND"):
        _require(len(contents) - offset >= 12, "rgb.png: truncated chunk")
        length, actual_kind = struct.unpack_from(">I4s", contents, offset)
        end = offset + 8 + length
        _require(actual_kind == kind and end + 4 <= len(contents), "rgb.png: invalid chunk layout")
        checksum, = struct.unpack_from(">I", contents, end)
        _require(checksum == zlib.crc32(contents[offset + 4:end]), "rgb.png: invalid chunk checksum")
        chunks[kind] = contents[offset + 8:end]
        offset = end + 4
    width, height = RESOLUTION
    _require(offset == len(contents) and chunks[b"IEND"] == b""
             and chunks[b"IHDR"] == struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0),
             "rgb.png: invalid RGB camera dimensions or format")
    row_bytes = width * 3
    expected_size = height * (row_bytes + 1)
    decoder = zlib.decompressobj()
    try:
        scanlines = decoder.decompress(chunks[b"IDAT"], expected_size + 1)
    except zlib.error as error:
        raise RuntimeError("rgb.png: invalid compressed scanlines") from error
    _require(decoder.eof and not decoder.unused_data and len(scanlines) == expected_size,
             "rgb.png: incorrect RGB scanline payload length")
    expected = b"".join(b"\0" + rgb[offset:offset + row_bytes] for offset in range(0, len(rgb), row_bytes))
    _require(scanlines == expected, "rgb.png: pixels differ from the saved RGB channels")


def _verify_render_witness(saved, render, wall_labels):
    width, height = RESOLUTION
    rgba, shape, _ = _read_npy_plane(saved["rgba.npy"], "rgba.npy", ((height, width, 3), (height, width, 4)), {"|u1": 1})
    ids, _, id_dtype = _read_npy_plane(saved["semantic-ids.npy"], "semantic-ids.npy", ((height, width),), {"<u4": 4, ">u4": 4})
    if shape[-1] == 4:
        rgb = bytearray(width * height * 3)
        for channel in range(3):
            rgb[channel::3] = rgba[channel::4]
        rgb = bytes(rgb)
    else:
        rgb = rgba
    _verify_rgb_png(saved["rgb.png"], rgb)

    expected = _class_tokens(wall_labels)
    _require(expected & {"wall", "ifcwall"} and render.get("expectedRedWallClasses") == sorted(expected),
             "SDK camera witness does not identify the verified IFC wall classes")
    try:
        info = json.loads(saved["semantic-info.json"])
        mapping = info.get("idToLabels") if isinstance(info, dict) else None
        _require(isinstance(mapping, dict), "semantic-info.json: missing semantic ID map")
        matching = {int(key) for key, labels in mapping.items() if expected <= _class_tokens(labels)}
    except (UnicodeError, ValueError, RecursionError) as error:
        raise RuntimeError("semantic-info.json: invalid semantic ID map") from error
    reported_ids = render.get("matchingSemanticIds")
    _require(matching and all(0 <= value < 2**32 for value in matching)
             and isinstance(reported_ids, list) and all(type(value) is int for value in reported_ids)
             and len(reported_ids) == len(matching) and set(reported_ids) == matching,
             "SDK camera witness semantic IDs differ from the saved label map")

    ids = struct.unpack(f"{id_dtype[0]}{width * height}I", ids)
    selected = []
    red_count = 0
    for y in range(height // 4, 3 * height // 4):
        for x in range(width // 4, 3 * width // 4):
            pixel = y * width + x
            if ids[pixel] in matching:
                color = rgb[3 * pixel:3 * pixel + 3]
                selected.append(color)
                red, green, blue = color
                red_count += red > 1.2 * green + 8. and red > 1.2 * blue + 8. and red > 24
    _require(len(selected) == render["centerRegionLabelPixels"] and red_count == render["centerRegionRedLabelPixels"],
             "SDK camera witness pixel counts differ from the saved images")
    measured_rgb = [median(color[channel] for color in selected) for channel in range(3)]
    reported_rgb = render.get("labelRegionMedianRgb")
    _require(isinstance(reported_rgb, list) and all(type(value) in (float, int) for value in reported_rgb)
             and reported_rgb == measured_rgb, "SDK camera witness median RGB differs from the saved images")


def _write_rgb_png(path, rgb):
    height, width, _ = rgb.shape

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    pixels = b"".join(b"\0" + row.tobytes() for row in rgb)
    image = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
             + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))
    with path.open("xb") as stream:
        stream.write(image)


def _release_render_product(stage, render_product):
    # Replicator 1.13.30 documents create.render_product as returning USD paths.
    # Retain compatibility with HydraTexture handles accepted by annotator APIs.
    if not isinstance(render_product, str):
        destroy = getattr(render_product, "destroy", None)
        _require(callable(destroy), "Unsupported SDK render-product handle")
        destroy()
        return
    _require(render_product.startswith("/"), "SDK render-product path is not absolute")
    previous = stage.GetEditTarget()
    try:
        stage.SetEditTarget(stage.GetSessionLayer())
        _require(stage.RemovePrim(render_product), f"Could not remove owned session render product {render_product}")
    finally:
        stage.SetEditTarget(previous)


def _configure_render_witness(settings, report):
    # Isaac Sim 6.2 documents incorrect edges in Performance mode at small
    # render-product resolutions. Use Quality for the 256px witness camera.
    path = "/rtx/post/dlss/execMode"
    settings.set_int(path, DLSS_QUALITY_MODE)
    applied_mode = settings.get_as_int(path)
    report["renderSettings"] = {"resolution": list(RESOLUTION), "dlssExecMode": applied_mode}
    _require(applied_mode == DLSS_QUALITY_MODE, f"Kit did not set DLSS Quality: {report['renderSettings']}")


def _render_witnesses(app, stage, verified, evidence, report):
    import carb.settings
    import numpy as np
    import omni.replicator.core as rep
    import omni.timeline
    from pxr import Gf, UsdGeom, UsdLux

    _configure_render_witness(carb.settings.get_settings(), report)

    # Session-only camera and neutral illumination. Imported materials, labels,
    # geometry, physics schemas and animated transforms remain untouched.
    stage.SetEditTarget(stage.GetSessionLayer())
    camera_path = "/__ContainerIsaacValidation/Camera"
    camera = UsdGeom.Camera.Define(stage, camera_path)
    camera.CreateFocalLengthAttr(35.)
    camera.CreateHorizontalApertureAttr(36.)
    camera.CreateVerticalApertureAttr(36.)
    camera.CreateClippingRangeAttr(Gf.Vec2f(.05, 20.))
    camera_from_world = Gf.Matrix4d().SetLookAt(Gf.Vec3d(0., 0., 1.5), Gf.Vec3d(4.125, .625, 1.5),
                                            Gf.Vec3d(0., 0., 1.))
    camera.AddTransformOp().Set(camera_from_world.GetInverse())
    light = UsdLux.DomeLight.Define(stage, "/__ContainerIsaacValidation/WhiteDome")
    light.CreateColorAttr(Gf.Vec3f(1., 1., 1.))
    light.CreateIntensityAttr(1000.)
    expected_classes = _class_tokens(verified["products"][27]["labels"])
    _require(expected_classes, "Red wall has no authored class labels to test")
    render_product = rep.create.render_product(camera_path, RESOLUTION, force_new=True, write_to_session_layer=True)
    semantic = rep.AnnotatorRegistry.get_annotator("semantic_segmentation", init_params={"colorize": False})
    rgba_annotator = rep.AnnotatorRegistry.get_annotator("rgb")
    semantic.attach(render_product)
    rgba_annotator.attach(render_product)
    timeline = omni.timeline.get_timeline_interface()
    _seek(app, timeline, 0.)
    latest = None
    passed = False
    deadline = monotonic() + PHASE_TIMEOUT_SECONDS
    try:
        for attempt in range(MAX_RENDER_UPDATES):
            rep.orchestrator.step(rt_subframes=4, pause_timeline=True, delta_time=0., wait_for_render=True)
            labels = semantic.get_data()
            rgba = np.asarray(rgba_annotator.get_data())
            if isinstance(labels, dict) and "data" in labels and "info" in labels:
                ids = np.asarray(labels["data"])
                if (ids.shape == (RESOLUTION[1], RESOLUTION[0]) and ids.dtype == np.uint32
                        and rgba.shape in ((RESOLUTION[1], RESOLUTION[0], 3), (RESOLUTION[1], RESOLUTION[0], 4))
                        and rgba.dtype == np.uint8):
                    info = labels["info"]
                    mapping = info.get("idToLabels", {})
                    matching_ids = [int(key) for key, value in mapping.items()
                                    if expected_classes <= _class_tokens(value)]
                    matched = np.isin(ids, matching_ids)
                    height, width = ids.shape
                    roi = np.zeros(ids.shape, dtype=bool)
                    roi[height // 4:3 * height // 4, width // 4:3 * width // 4] = True
                    selected = matched & roi
                    rgb = rgba[:, :, :3].astype(np.float64)
                    red = ((rgb[:, :, 0] > 1.2 * rgb[:, :, 1] + 8.) &
                           (rgb[:, :, 0] > 1.2 * rgb[:, :, 2] + 8.) & (rgb[:, :, 0] > 24.))
                    count = int(np.count_nonzero(selected))
                    red_count = int(np.count_nonzero(selected & red))
                    measured = {"renderUpdates": attempt + 1, "resolution": list(RESOLUTION),
                                "kitSeconds": float(timeline.get_current_time()), "cameraPath": camera_path,
                                "expectedRedWallClasses": sorted(expected_classes), "matchingSemanticIds": matching_ids,
                                "centerRegionLabelPixels": count, "centerRegionRedLabelPixels": red_count,
                                "minimumLabelPixels": MIN_WALL_PIXELS, "minimumRedLabelPixels": MIN_WALL_PIXELS,
                                "redPixelPolicy": "R > 1.2*G + 8, R > 1.2*B + 8 and R > 24 (uint8 RGB)",
                                "labelRegionMedianRgb": np.median(rgb[selected], axis=0).tolist() if count else None,
                                "classLabelInheritance": "Authored red-wall class tokens must be present; inherited parent labels may coexist"}
                    latest = (rgba.copy(), ids.copy(), _json_value(info), measured)
                    report["renderWitness"] = measured
                    if count >= MIN_WALL_PIXELS and red_count >= MIN_WALL_PIXELS:
                        passed = True
                        break
            if monotonic() >= deadline:
                break
        if latest is not None:
            rgba, ids, info, measured = latest
            np.save(evidence / "rgba.npy", rgba, allow_pickle=False)
            np.save(evidence / "semantic-ids.npy", ids, allow_pickle=False)
            _write_json(evidence / "semantic-info.json", info)
            _write_rgb_png(evidence / "rgb.png", np.ascontiguousarray(rgba[:, :, :3]))
            report["renderArtifacts"] = {name: _fingerprint(evidence / name) for name in RENDER_ARTIFACTS}
        stage.GetSessionLayer().Export(str(evidence / "session-overrides.usda"))
        _require(latest is not None, "Replicator did not produce aligned uint8 RGB and uint32 semantic frames")
        _require(passed, f"SDK did not render the authored red wall with its semantic class: {report.get('renderWitness')}")
    finally:
        semantic.detach(render_product)
        rgba_annotator.detach(render_product)
        _release_render_product(stage, render_product)


def run_sdk(backend: str, bundle: dict, report_dir: Path) -> dict:
    """Run the requested real SDK lane and persist raw evidence or its failure.

    Missing SDK imports and unsupported versions raise. The caller owns CLI
    status handling; this function never turns an unavailable SDK into a pass.
    """
    if backend not in ("isaac-sim", "isaac-lab"):
        raise ValueError(f"Unknown Isaac backend {backend!r}")
    evidence = Path(report_dir).resolve() / "sdk"
    evidence.mkdir(parents=True, exist_ok=False)
    stage_path = Path(bundle["stage"]).resolve(strict=True)
    source_paths = {"stage": stage_path, "scene": Path(bundle["scene"]).resolve(strict=True)}
    report = {"schema": SDK_REPORT_SCHEMA, "version": 1, "backend": backend,
              "passed": False, "status": "starting", "stage": str(stage_path),
              "bundleManifestSha256": bundle["bundleManifestSha256"],
              "sdkPython": sys.version, "pythonExecutable": sys.executable, "references": REFERENCES,
              "inputFingerprints": {name: _fingerprint(value) for name, value in source_paths.items()},
              "tolerances": {"positionMeters": POSITION_TOLERANCE_METERS,
                             "yawRadians": ANGLE_TOLERANCE_RADIANS, "rayMeters": RAY_TOLERANCE_METERS,
                             "rayNormalComponent": RAY_NORMAL_COMPONENT_TOLERANCE},
              "integrationScope": "Actual Kit stage, timeline, PhysX queries and Replicator via the selected official launcher",
              "limitations": ["ReplayRobot is an authored visual proxy; robot dynamics and Lab RL tasks are not tested",
                              "RGB checks test red material consumption, not cross-renderer photometric equality"],
              "shutdown": "Owned SDK closes after SDK receipt publication; native exit status reaches the worker"}
    report_path = evidence / "sdk-report.json"
    _write_json(report_path, report)
    started = monotonic()
    app = None
    try:
        app, launcher = _launch(backend, report)
        _enable_extension(app, "isaacsim.core.version")
        from isaacsim.core.version import get_version
        from pxr import Usd
        from robotics_isaac_compare import verify_dependencies, verify_stage

        raw_version = list(get_version())
        report["isaacSimVersionRaw"] = raw_version
        report["isaacSimRelease"] = _check_isaac_sim_version(raw_version)
        report["openUsdVersion"] = list(Usd.GetVersion())
        verify_dependencies(bundle)
        stage = _open_context_stage(app, stage_path)
        verified = verify_stage(stage, bundle)
        report["stageVerification"] = verified
        report["status"] = "stage-verified"
        _write_json(report_path, report)
        _physics_witnesses(app, bundle, verified, report)
        _pose_witnesses(app, stage, bundle, report)
        report["status"] = "physics-and-poses-verified"
        _write_json(report_path, report)
        _enable_extension(app, "omni.replicator.core")
        _render_witnesses(app, stage, verified, evidence, report)
        for name, value in source_paths.items():
            _require(_fingerprint(value) == report["inputFingerprints"][name], f"SDK changed input {name} bytes")
        # Keep the official launcher in scope until the whole lane completes.
        _require(launcher is not None, "SDK launcher ownership was lost")
        report.update(passed=True, status="passed")
    except BaseException as error:
        report.update(status="failed", error=f"{type(error).__name__}: {error}", traceback=traceback.format_exc())
        raise
    finally:
        report["durationSeconds"] = monotonic() - started
        _write_json(report_path, report)
        if app is not None:
            try:
                _close_app(app, report)
            except BaseException as error:
                expected = 0 if report["passed"] else 1
                actual = (0 if error.code is None else error.code) if isinstance(error, SystemExit) else None
                if actual != expected:
                    report.update(passed=False, status="failed", shutdownError=f"{type(error).__name__}: {error}")
                    _write_json(report_path, report)
                # Even an expected SystemExit must propagate: only the actual
                # child exit plus the persisted receipt establishes success.
                raise
    return report
