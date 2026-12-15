"""Verify an offline Windows dataset ZIP and optional isolated Inno Setup upgrade."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
from dataclasses import dataclass, replace
import json
import math
import os
from pathlib import Path
import posixpath
import re
import shutil
import stat
import struct
import subprocess
import sys
import time
from urllib.parse import unquote, urlsplit
import zipfile

from bim_sensor_camera_runtime_regression import read_exr
from ltc_package_smoke import isolated_environment, require, safe_relative, sha256, verify_archive_checksum
from packaged_dataset_review_smoke import verify_shipping_review
from packaged_equipment_review_smoke import EQUIPMENT_FILES, EQUIPMENT_PAYLOAD, verify_equipment_review


ROOT = Path(__file__).resolve().parents[2]
FIXTURE_FILES = ("capture.json", "classes.json", "assembly.gltf", "assembly.labels.json")
EXPORT_FILES = ("export_sensor_annotations.py", "sensor_annotation_source.py", "sensor_annotation_formats.py",
                "bim_robotics_camera_exr.py")
REQUIRED_PAYLOAD = {
    "ContainerCapture.exe", "VulkanSceneRenderer.exe",
    *(f"examples/dataset/{name}" for name in FIXTURE_FILES), *(f"tools/{name}" for name in EXPORT_FILES),
}
LAUNCH_OPTIONS = "tools/renderer_launch_options.json"
QUEUE_PAYLOAD = {"tools/render_queue.py", "tools/vulkan_diagnostics.py", LAUNCH_OPTIONS}
REQUIRED_OFFLINE_HELP = {
    "README.md", "THIRD_PARTY_NOTICES.md", "docs/sensor-camera-datasets.md", "docs/sensor-annotation-export.md",
}
ROBOTICS_PREVIEW_HELP = "docs/bim-robotics-preview.md"
ROBOTICS_PREVIEW_PAYLOAD = {
    "BimRoboticsSim.exe", "BimRoboticsNavMap.exe", "BimRoboticsCollision.exe", "BimRoboticsDataset.exe",
    ROBOTICS_PREVIEW_HELP, "tools/robotics_preview_dataset.py", "tests/fixtures/robotics/doorway.ifc",
}
ROBOTICS_PREVIEW_LOCAL_LINKS = {
    "Dataset format": "docs/bim-robotics-datasets.md",
    "Project notices": "THIRD_PARTY_NOTICES.md",
}
PREVIEW_COLLISION_PATH = "tools/robotics_preview_dataset.py"
PREVIEW_LOCK_PATH = "tests/fixtures/robotics/doorway.ifc"
PREVIEW_LOCAL_EDITS = {
    PREVIEW_COLLISION_PATH: b"\n# Local robotics preview customization.\n",
    PREVIEW_LOCK_PATH: b"\n/* Local robotics doorway fixture notes. */\n",
}
PREVIEW_COLLISION_DIAGNOSTIC = "Setup would replace a file it cannot verify as part of the current robotics preview: "
LOADER_COLLISION_DIAGNOSTIC = "Setup cannot verify the app-local vulkan-1.dll for this system-loader upgrade."
LOCKED_LOADER_DIAGNOSTIC = "Setup cannot retire the app-local vulkan-1.dll for this system-loader upgrade."
VULKAN_LOADER_UPGRADE_BACKUP = "vulkan-1.dll.container-upgrade"
# The staged guides use same-line links and images with a bare or angle-wrapped
# destination, optionally followed by a quoted title. Code examples are prose data.
HELP_LINK = re.compile(
    r"""(?<!\\)(?P<image>!)?\[(?P<label>(?:\\.|[^\[\]\\])*)\]\([ \t]*"""
    r"""(?P<target><[^<>]+>|[^()<>\s]*)(?:[ \t]+(?:"[^"]*"|'[^']*'))?[ \t]*\)"""
)
HELP_FENCE = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
HELP_INLINE_CODE = re.compile(r"(?<!`)(`+)(?!`).*?(?<!`)\1(?!`)")
SMOKE_APP_ID = "VulkanSceneRenderer.Windows.x64.Smoke"
RELEASE_APP_ID = "VulkanSceneRenderer.Windows.x64"
WINDOWS_MAX_PATH = 260
DEEP_RUNTIME_DIRECTORY_UNITS = 224
SAMPLE = "assembly:0"
SIZE = (128, 96)
FRAME = "frame-00000000"
INSTANCES = {4027724801: 4027121697, 4027724803: 3355377665}
CHANNELS = {**dict.fromkeys(("R", "G", "B", "Z", "N.X", "N.Y", "N.Z"), 2), "InstanceID": 0, "ClassID": 0}
PROBES = (
    ("drive-plate", (31, 49), (4027724801, 4027121697), 2.5, (1, 0, 0), (-1, 0, 0)),
    ("mount-plate", (94, 49), (4027724803, 3355377665), 3.25, (0, 1, 1), (-1, 0, 0)),
    ("unlabelled-occluder", (60, 48), (0, 0), 1.5, (1, 1, 0), (-1, 0, 0)),
    ("background", (4, 4), (0, 0), 0.0, (0.02, 0.02, 0.02), (0, 0, 0)),
)


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def fingerprint(path):
    return {"sha256": sha256(path), "byteSize": path.stat().st_size}


def help_links(guide):
    fence = None
    with guide.open(encoding="utf-8-sig") as document:
        for number, line in enumerate(document, start=1):
            marker = HELP_FENCE.match(line)
            if fence:
                if marker and marker[1][0] == fence[0] and len(marker[1]) >= len(fence) and not marker[2].strip():
                    fence = None
                continue
            if marker and (marker[1][0] == "~" or "`" not in marker[2]):
                fence = marker[1]
                continue
            line = HELP_INLINE_CODE.sub(lambda match: " " * len(match[0]), line)
            for match in HELP_LINK.finditer(line):
                label = None if match["image"] else match["label"]
                yield number, label, match["target"].removeprefix("<").removesuffix(">")


def verify_help_target(runtime, relative_guide, number, destination):
    location = f"{relative_guide}:{number}"
    try:
        link = urlsplit(destination)
        if link.scheme or destination.startswith("//"):
            require((link.scheme in ("", "http", "https") and bool(link.hostname)
                     and not any(character.isspace() for character in link.netloc))
                    or (link.scheme == "mailto" and bool(link.path) and not link.netloc),
                    f"Invalid external offline help link in {location}: {destination}")
            return
        path = unquote(link.path, errors="strict")
    except ValueError as error:
        raise RuntimeError(f"Invalid offline help link in {location}: {destination}") from error
    if not path:
        return
    normalized = posixpath.normpath((relative_guide.parent / path).as_posix())
    require(not path.startswith("/") and normalized not in ("..", "/") and not normalized.startswith("../"),
            f"Offline help link escapes the package in {location}: {destination}")
    try:
        target = runtime if normalized == "." else (runtime / safe_relative(normalized)).resolve(strict=True)
    except (OSError, RuntimeError) as error:
        raise RuntimeError(f"Missing or invalid offline help link in {location}: {destination}") from error
    require(target.is_relative_to(runtime), f"Offline help link escapes the package in {location}: {destination}")
    require(target.is_file() or target.is_dir(), f"Missing or invalid offline help link in {location}: {destination}")
    return target


def verify_offline_help(runtime, info, expected, *, require_preview_local_links=True):
    if "offline_help" not in info:
        return  # Historical installers do not declare a checked help index.
    pages = info["offline_help"]
    require(isinstance(pages, list) and all(isinstance(name, str) and name.endswith(".md") for name in pages)
            and len({name.casefold() for name in pages}) == len(pages), "Invalid offline help guide index")
    required = set(REQUIRED_OFFLINE_HELP)
    if info.get("offline_equipment_example"):
        required.add("examples/equipment/README.md")
    if info.get("robotics_preview"):
        required.add(ROBOTICS_PREVIEW_HELP)
    require(required <= set(pages), f"Offline help guide index omits required pages: {sorted(required - set(pages))}")
    require(set(pages) <= expected.keys(), f"Offline help pages missing runtime hashes: {sorted(set(pages) - expected.keys())}")
    for name in pages:
        relative = safe_relative(name)
        local_links = ROBOTICS_PREVIEW_LOCAL_LINKS if name == ROBOTICS_PREVIEW_HELP and require_preview_local_links else {}
        found = set()
        for number, label, destination in help_links(runtime / relative):
            target = verify_help_target(runtime, relative, number, destination)
            if target and target.is_relative_to(runtime / "images") and (label is None or target.is_file()):
                require(target.is_file() and target.relative_to(runtime).as_posix() in expected,
                        f"Offline image missing runtime hash in {relative}:{number}: {destination}")
            if label in local_links:
                expected_file = local_links[label]
                require(expected_file in expected and target == runtime / expected_file and target.is_file(),
                        f"Offline preview help link {label!r} must target packaged file {expected_file} in {relative}:{number}")
                found.add(label)
        require(local_links.keys() <= found,
                f"Missing offline preview help links in {relative}: {sorted(local_links.keys() - found)}")


def verify_manifest(runtime, installed=False, *, require_preview_local_links=True):
    info_path = runtime / "build-info.json"
    info = read_json(info_path)
    require(info["platform"] == "windows-x64" and info["configuration"] == "Release"
            and re.fullmatch(r"[a-f0-9]{40}", info["source_commit"]), f"Invalid runtime manifest: {info_path}")
    expected = info["runtime_sha256"]
    require(isinstance(expected, dict), f"Invalid runtime hash table: {info_path}")
    require(REQUIRED_PAYLOAD <= expected.keys(),
            f"Missing required dataset manifest entries: {sorted(REQUIRED_PAYLOAD - expected.keys())}")
    equipment = info.get("offline_equipment_example", False)
    require(type(equipment) is bool, f"Invalid offline equipment example declaration: {info_path}")
    if equipment:
        require(EQUIPMENT_PAYLOAD <= expected.keys(),
                f"Missing required equipment manifest entries: {sorted(EQUIPMENT_PAYLOAD - expected.keys())}")
    for name, digest in expected.items():
        path = (runtime / safe_relative(name)).resolve(strict=True)
        require(path.is_relative_to(runtime) and path.is_file() and sha256(path) == digest, f"Payload hash mismatch: {path}")
    # Older installers can contain the queue without a launch option description.
    if "renderer_launch_options_version" in info or LAUNCH_OPTIONS in expected:
        version = info.get("renderer_launch_options_version")
        require(type(version) is int and version == 1, "Invalid renderer launch option version in build-info.json")
        require(QUEUE_PAYLOAD <= expected.keys(),
                f"Missing required queue manifest entries: {sorted(QUEUE_PAYLOAD - expected.keys())}")
        description = read_json(runtime / LAUNCH_OPTIONS)
        require(isinstance(description, dict) and description.get("schema") == "container.renderer-launch-options"
                and type(description.get("version")) is int and description["version"] == version
                and isinstance(description.get("options"), list) and description["options"],
                f"Invalid renderer launch option description: {LAUNCH_OPTIONS}")
    verify_offline_help(runtime, info, expected, require_preview_local_links=require_preview_local_links)
    executables = {path.name for path in runtime.glob("*.exe")}
    if installed:
        executables -= {name for name in executables if re.fullmatch(r"unins[0-9]+\.exe", name)}
    dlls = {path.name for path in runtime.glob("*.dll")}
    shaders = {f"spv_shaders/{path.name}" for path in (runtime / "spv_shaders").glob("*.spv")}
    require(bool(shaders) and len(shaders) == info["compiled_shader_count"] and len(dlls) == info["runtime_dll_count"]
            and executables | dlls | shaders <= expected.keys(), f"Runtime manifest omits executable, DLL or shader files: {runtime}")
    require({path.name for path in (runtime / "examples/dataset").iterdir()} == set(FIXTURE_FILES),
            "The installed dataset example does not match the fixture allowlist")
    if equipment:
        require({path.name for path in (runtime / "examples/equipment").iterdir()} == set(EQUIPMENT_FILES),
                "The offline equipment example does not match the fixture allowlist")
    return info


def windows_path_units(path):
    return len(str(path).encode("utf-16-le")) // 2


def extract_archive(archive, work, *, require_preview_local_links=True, deep_runtime_path=False):
    runtime = work / "relocated ZIP runtime"
    if deep_runtime_path:
        require(work.is_absolute() and not str(work).startswith(("\\\\?\\", "\\\\.\\")),
                f"Expected an ordinary absolute Windows output path: {work}")
        name_units = DEEP_RUNTIME_DIRECTORY_UNITS - windows_path_units(work) - 1
        require(name_units > 0, "Use a shorter --output to leave room for the deep runtime directory")
        runtime = work / runtime.name[:name_units].rstrip().ljust(name_units, "-")
    digest = verify_archive_checksum(archive)
    extracted = work / "zip extraction"
    extracted.mkdir()
    with zipfile.ZipFile(archive) as package:
        names = set()
        for entry in package.infolist():
            path = safe_relative(entry.filename.rstrip("/"))
            name = path.as_posix().casefold()
            require(path.parts and path.parts[0] == archive.stem and name not in names
                    and not stat.S_ISLNK(entry.external_attr >> 16), f"Unexpected ZIP entry: {entry.filename}")
            names.add(name)
        require(bool(names), f"Empty ZIP package: {archive}")
        package.extractall(extracted)
    deadline = time.monotonic() + 5
    while True:
        try:
            (extracted / archive.stem).rename(runtime)
            break
        except PermissionError as error:
            # A scanner can briefly hold an extracted executable without delete sharing.
            if getattr(error, "winerror", None) not in (5, 32) or time.monotonic() >= deadline:
                raise
            time.sleep(0.1)
    info = verify_manifest(runtime, require_preview_local_links=require_preview_local_links)
    receipt = {"zip": str(archive), "sha256": digest, "relocatedRuntime": str(runtime),
               "version": info["version"], "sourceCommit": info["source_commit"],
               "verifiedPayloadFiles": len(info["runtime_sha256"])}
    if deep_runtime_path:
        shader = max((runtime / "spv_shaders").glob("*.spv"), key=lambda path: (windows_path_units(path), path.name))
        lengths = {
            "runtimeDirectory": windows_path_units(runtime),
            "captureExecutable": windows_path_units(runtime / "ContainerCapture.exe"),
            "rendererExecutable": windows_path_units(runtime / "VulkanSceneRenderer.exe"),
            "longestShader": windows_path_units(shader),
        }
        require(max(lengths["captureExecutable"], lengths["rendererExecutable"]) < WINDOWS_MAX_PATH < lengths["longestShader"],
                f"Expected both executables below MAX_PATH and an archived shader above it: {lengths}")
        receipt["windowsPathUtf16Units"] = lengths
        receipt["longestShaderPath"] = str(shader)
    if "offline_help" in info:
        receipt["verifiedOfflineHelpPages"] = len(info["offline_help"])
    return runtime, receipt


@dataclass(frozen=True)
class Runner:
    directory: Path
    cwd: Path
    env: dict
    timeout: int

    def run(self, name, *command, expected=0):
        args = [str(arg) for arg in command]
        result = subprocess.run(args, cwd=self.cwd, env=self.env, stdin=subprocess.DEVNULL, capture_output=True,
                                timeout=self.timeout, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        (self.directory / f"{name}.stdout").write_bytes(result.stdout)
        (self.directory / f"{name}.stderr").write_bytes(result.stderr)
        if expected is not None:
            require(result.returncode == expected,
                    f"{name} exited with {result.returncode}, expected {expected}. See {self.directory / (name + '.stderr')}")
        return result


def runner(work, timeout):
    work.mkdir(parents=True, exist_ok=True)
    foreign, scratch_temp = work / "foreign working directory", work / "temporary files"
    foreign.mkdir()
    scratch_temp.mkdir()
    env, _ = isolated_environment()
    remove = ("CONTAINER_", "CMAKE_", "VCPKG_", "VSCMD_", "PYTHON", "VIRTUAL_ENV", "CONDA", "INCLUDE", "LIB")
    env = {key: value for key, value in env.items() if not key.upper().startswith(remove)}
    env["TMP"] = env["TEMP"] = str(scratch_temp)
    env["VK_LOADER_LAYERS_DISABLE"] = "~implicit~"
    return Runner(work, foreign, env, timeout)


def verify_pixels(sample):
    metadata = read_json(sample / f"{FRAME}.json")
    intrinsics = metadata["intrinsics"]
    require((metadata["schema"], metadata["version"], metadata["sampleIndex"]) ==
            ("container.sensor-camera-frame", 2, 0) and metadata["imageOrigin"] == "top-left"
            and metadata["normalSpace"] == "REP-103 world"
            and (intrinsics["width"], intrinsics["height"]) == SIZE, "Unexpected calibrated frame metadata")
    image = sample / f"{FRAME}.exr"
    planes = read_exr(image, expected_channels=CHANNELS, width=SIZE[0], height=SIZE[1])
    require({value for row in planes["InstanceID"] for value in row} == {0, *INSTANCES}, "Unexpected full-frame instance IDs")
    require({value for row in planes["ClassID"] for value in row} == {0, *INSTANCES.values()}, "Unexpected full-frame class IDs")
    probes = []
    for name, (x, y), ids, depth, rgb, normal in PROBES:
        actual_ids = tuple(planes[key][y][x] for key in ("InstanceID", "ClassID"))
        actual_depth = planes["Z"][y][x]
        actual_rgb = tuple(planes[key][y][x] for key in ("R", "G", "B"))
        actual_normal = tuple(planes[key][y][x] for key in ("N.X", "N.Y", "N.Z"))
        require(actual_ids == ids and math.isclose(actual_depth, depth, abs_tol=0.0003)
                and all(abs(a - b) <= 0.003 for a, b in zip(actual_rgb, rgb, strict=True))
                and all(abs(a - b) <= 0.003 for a, b in zip(actual_normal, normal, strict=True)),
                f"Unexpected EXR probe {name} at {(x, y)}: {(actual_ids, actual_depth, actual_rgb, actual_normal)}")
        probes.append({"name": name, "xy": [x, y], "instanceId": actual_ids[0], "classId": actual_ids[1],
                       "depthMetres": actual_depth, "rgb": actual_rgb, "normal": actual_normal})
    return planes, probes


def verify_annotations(directory, planes):
    exported = read_json(directory / "export.json")
    require((exported["schema"], exported["version"], exported["frameCount"], exported["annotationCount"]) ==
            ("container.sensor-annotation-export", 1, 1, 2), "Unexpected annotation export receipt")
    coco = read_json(directory / safe_relative(exported["splits"]["val"]["coco"]))
    image, = coco["images"]
    require((image["width"], image["height"]) == SIZE and len(coco["annotations"]) == 2, "Wrong COCO image or annotations")
    png = directory / safe_relative(image["file_name"])
    with png.open("rb") as stream:
        header = stream.read(24)
    require(header[:16] == b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR" and struct.unpack(">II", header[16:]) == SIZE,
            f"Unexpected exported PNG: {png}")
    yolo_rows = (directory / "labels" / "val" / f"{FRAME}.txt").read_text(encoding="utf-8").splitlines()
    require(len(yolo_rows) == 2, "Expected two YOLO detection labels")
    classes = {row["id"]: row["source_category_id"] for row in coco["categories"]}
    overlays = []
    for row in coco["annotations"]:
        instance = row["instance_id"]
        semantic = INSTANCES.get(instance)
        require(semantic is not None and classes[row["category_id"]] == semantic and row["image_id"] == image["id"],
                f"COCO class or instance does not match the EXR: {row}")
        counts = row["segmentation"]["counts"]
        require(row["segmentation"]["size"] == [SIZE[1], SIZE[0]] and sum(counts) == math.prod(SIZE)
                and all(type(value) is int and value >= 0 for value in counts), "Invalid COCO mask layout")
        observed = [bool(index % 2) for index, count in enumerate(counts) for _ in range(count)]
        expected = [planes["InstanceID"][y][x] == instance for x in range(SIZE[0]) for y in range(SIZE[1])]
        require(observed == expected and sum(expected) == row["area"], f"COCO mask differs from visible pixels for {instance}")
        xs, ys = zip(*[(x, y) for x in range(SIZE[0]) for y in range(SIZE[1]) if planes["InstanceID"][y][x] == instance])
        bounds = [min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1]
        require(row["bbox"] == bounds, f"COCO box differs from visible pixels for {instance}")
        overlays.append({"instanceId": instance, "classId": semantic, "boxXywh": bounds, "visiblePixels": row["area"]})
    require({row["instanceId"] for row in overlays} == INSTANCES.keys(), "COCO output did not contain both visible instances")
    return {"export": str(directory / "export.json"), "pngSha256": sha256(png), "reviewOverlays": overlays}


def listed_runtime_dlls(manifest):
    inventory = manifest.get("runtime_sha256")
    if not isinstance(inventory, dict):
        return {}
    return {name: digest for name, digest in inventory.items()
            if name.casefold().endswith(".dll") and not any(ch in name for ch in "/\\:\0")}


def verify_diagnostic_manifest(component, executable, invalid_reason=None, *, check_status=True):
    path = executable.parent / "build-info.json"
    if invalid_reason is not None:
        require(component.get("packageManifest") == {"status": "invalid", "reason": invalid_reason},
                f"Incorrect damaged manifest diagnostic for {path}: {component}")
        error = component["error"]
        require(error["stage"] == "package-manifest" and error["message"] and error["action"]
                and "package" not in component and "executableInventory" not in component,
                f"Missing actionable manifest failure, or invalid manifest supplied package data: {path}")
        return {}
    present = path.is_file()
    manifest = read_json(path) if present else {}
    if check_status:
        require(component.get("packageManifest") == {"status": "loaded" if present else "not-present"},
                f"Incorrect package manifest status for {path}: {component}")
        if not present:
            require(component.get("executableInventory", {}).get("status") == "not-listed",
                    f"Executable inventory was attributed to an absent manifest: {path}")
    metadata = {key: manifest[key] for key in ("version", "source_commit", "configuration", "platform", "vulkan_api")
                if key in manifest}
    require(component.get("package") == (metadata or None), f"Diagnostics used the wrong package manifest: {path}")
    return manifest


def diagnose(run, cli, recipe, target, report, *, expected=0, renderer_status="ready", output_status="writable",
             check_shader_inventory=True, check_runtime_dll_inventory=True, build_mismatches=(),
             capture_build_mismatches=(), missing_dlls=(), changed_dlls=(), renderer_path=None,
             manifest_errors=None, check_package_manifest=True, require_capture_build_identity=True):
    renderer_args = ("--renderer", renderer_path) if renderer_path is not None else ()
    renderer_path = renderer_path or cli.parent / "VulkanSceneRenderer.exe"
    run.run(report.stem, cli, "diagnose", "--output", report, "--recipe", recipe, "--dataset-output", target,
            *renderer_args, expected=expected)
    document = read_json(report)
    require((document["schema"], document["version"], document["ok"]) ==
            ("container.capture-diagnostics", 1, expected == 0), f"Unexpected explicit diagnostics report: {report}")
    renderer = document["renderer"]
    require(renderer.get("status") == renderer_status,
            f"Expected renderer diagnostic {renderer_status!r}, got {renderer.get('status')!r} "
            f"with error {renderer.get('error')}. See {report}")
    capture_app = document["captureApp"]
    require(capture_app["build"] == fingerprint(cli)
            and renderer.get("executable") == fingerprint(renderer_path)
            and document["recipe"]["supportedSchema"] == "container.sensor-capture-recipe"
            and document["recipe"]["status"] == "valid" and document["recipe"]["supportedVersion"] == 1,
            f"Missing or incorrect packaged runtime capabilities in {report}")
    device, backends = document["device"], document["backends"]
    dll_inventory_failure = renderer_status in ("missing-runtime-dlls", "invalid-runtime-dlls")
    failure_stage = ("package-runtime-dlls" if dll_inventory_failure else {
        "unsupported-device": "vulkan-device", "unsupported-loader": "vulkan-loader",
        "startup-failed": "renderer-startup", "mismatched-executable": "package-executable",
        "invalid-package-manifest": "package-manifest", "unexpected-vulkan-loader": "package-loader-layout",
    }.get(renderer_status))
    if failure_stage:
        require(device is None and not backends["vulkanOffscreen"]["enabled"] and not backends["deferredRaster"]["supported"]
                and renderer["error"]["stage"] == failure_stage and renderer["error"]["message"] and renderer["error"]["action"],
                f"Missing actionable {failure_stage} failure in {report}")
    else:
        require(device["name"] and device["driverName"] and type(device["driverVersion"]) is int
                and backends["vulkanOffscreen"]["enabled"] and backends["vulkanOffscreen"]["transferSource"]
                and backends["deferredRaster"]["supported"], f"Missing native Vulkan capabilities in {report}")
    if renderer_status == "mismatched-build":
        error = renderer["error"]
        require(error["stage"] == "package-build" and error["mismatchedFields"] == list(build_mismatches)
                and error["message"] and error["action"], f"Missing actionable build mismatch in {report}")
    renderer_manifest_invalid = renderer_status == "invalid-package-manifest"
    renderer_not_started = (dll_inventory_failure or renderer_manifest_invalid or
                            renderer_status in ("startup-failed", "mismatched-executable", "unexpected-vulkan-loader"))
    if renderer_not_started:
        require(renderer.get("build") is None, f"Diagnostics reported a native build without a renderer startup: {report}")
    manifest_errors = manifest_errors or {}
    capture_manifest = verify_diagnostic_manifest(capture_app, cli, manifest_errors.get("captureApp"),
                                                  check_status=check_package_manifest)
    manifest = verify_diagnostic_manifest(renderer, renderer_path, manifest_errors.get("renderer"), check_status=check_package_manifest)
    build_fields = (("source_commit", "revision"), ("configuration", "configuration"))
    capture_identity = capture_app.get("buildIdentity")
    if require_capture_build_identity or capture_identity is not None:
        require(isinstance(capture_identity, dict) and set(capture_identity) == {key for _, key in build_fields}
                and all(isinstance(value, str) and value.strip() for value in capture_identity.values()),
                f"Missing or incorrect embedded ContainerCapture build identity in {report}: {capture_identity}")
        differences = tuple(field for field, embedded in build_fields
                            if field in capture_manifest and capture_identity[embedded] != capture_manifest[field])
        require(differences == capture_build_mismatches,
                f"Unexpected ContainerCapture package build metadata differences in {report}: {differences}")
    capture_error = capture_app.get("error", {})
    if capture_build_mismatches:
        require(capture_app.get("executableInventory") == {
                    "status": "matched", "expectedSha256": capture_manifest["runtime_sha256"]["ContainerCapture.exe"],
                    "actualSha256": capture_app["build"]["sha256"],
                }
                and capture_error.get("stage") == "package-build"
                and capture_error.get("mismatchedFields") == list(capture_build_mismatches)
                and capture_error.get("message") and capture_error.get("action"),
                f"Missing actionable ContainerCapture build mismatch with a matching executable hash in {report}")
    else:
        require(capture_error.get("stage") != "package-build", f"Unexpected ContainerCapture package build error in {report}")
    if renderer_manifest_invalid:
        require("shaderInventory" not in renderer and "runtimeDllInventory" not in renderer,
                f"Diagnostics derived inventories from an invalid renderer manifest: {report}")
    if not renderer_not_started:
        differences = tuple(field for field, embedded in build_fields
                            if field in manifest and renderer["build"].get(embedded) != manifest[field])
        require(differences == build_mismatches, f"Unexpected package build metadata differences in {report}: {differences}")
    dll_inventory = renderer.get("runtimeDllInventory")
    if check_runtime_dll_inventory and not renderer_manifest_invalid:
        expected_dll_inventory = {
            "scope": "packaged-runtime-dll-inventory" if listed_runtime_dlls(manifest) else "not-listed",
            "missing": list(missing_dlls), "changed": list(changed_dlls),
        }
        if renderer_status == "unexpected-vulkan-loader":
            expected_dll_inventory["unexpected"] = ["vulkan-1.dll"]
        require(dll_inventory == expected_dll_inventory,
                f"Incorrect packaged runtime DLL inventory in {report}: {dll_inventory}")
    require(document["output"]["status"] == output_status and (output_status != "unwritable" or document["output"]["action"]),
            f"Missing requested output capability in {report}")
    if renderer_status == "ready" and check_shader_inventory:
        has_indexed_shaders = any(name.startswith("spv_shaders/") and name.endswith(".spv")
                                  for name in manifest.get("runtime_sha256", {}))
        shader_scope = "packaged-shader-inventory" if has_indexed_shaders else "core-sensor-shaders"
        inventory = renderer["shaderInventory"]
        require(inventory["scope"] == shader_scope
                and inventory["missing"] == inventory["changed"] == [], f"Incomplete runtime shader inventory in {report}")
    require(not target.exists(), f"Diagnostics created a dataset instead of just probing: {target}")
    receipt = {"path": str(report), "sha256": sha256(report)}
    if capture_identity is not None:
        receipt["captureBuildIdentity"] = capture_identity
    if capture_build_mismatches:
        receipt["captureBuildError"] = capture_error
    if dll_inventory is not None:
        receipt["runtimeDllInventory"] = dll_inventory
    if check_package_manifest:
        receipt["packageManifests"] = {key: document[key]["packageManifest"] for key in ("captureApp", "renderer")}
    return receipt


def with_icd(run, manifest):
    overrides = {"VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES",
                 "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE"}
    env = {name: value for name, value in run.env.items() if name.upper() not in overrides}
    env["VK_DRIVER_FILES"] = str(manifest)
    return replace(run, env=env)


def copy_diagnostic_binaries(runtime, destination):
    for path in (runtime / "ContainerCapture.exe", runtime / "VulkanSceneRenderer.exe", *runtime.glob("*.dll")):
        shutil.copyfile(path, destination / path.name)
    manifest = runtime / "build-info.json"
    if manifest.is_file():
        shutil.copyfile(manifest, destination / manifest.name)


def prepare_native_loader_probe(detached, dll):
    manifest_path = detached / "build-info.json"
    if not manifest_path.is_file():
        return None
    manifest = read_json(manifest_path)
    entries = [name for name in listed_runtime_dlls(manifest) if name.casefold() == dll.casefold()]
    require(len(entries) <= 1, f"Ambiguous Windows runtime DLL name in detached manifest: {dll}")
    name = entries[0] if entries else None
    omit_loader_layout = dll.casefold() == "vulkan-1.dll" and "portable_vulkan_loader" in manifest
    if name is not None:
        del manifest["runtime_sha256"][name]
    if omit_loader_layout:
        del manifest["portable_vulkan_loader"]
    if name is not None or omit_loader_layout:
        write_json(manifest_path, manifest)
    return name


def loader_failure_checks(run, runtime, recipe, old_loader):
    cases = [("invalidVulkanLoader", "invalid-vulkan-loader", "vulkan-1.dll", (0xC000012F, 0xC000007B))]
    if (runtime / "glfw3.dll").is_file():
        cases.append(("missingRendererDll", "missing-renderer-dll", "glfw3.dll", (0xC0000135,)))
    if old_loader is not None:
        cases.append(("oldVulkanLoader", "old-vulkan-loader", "vulkan-1.dll", ()))

    failures = {}
    for key, name, dll, startup_codes in cases:
        detached = run.directory / (name + " runtime")
        detached.mkdir()
        copy_diagnostic_binaries(runtime, detached)
        shutil.copytree(runtime / "spv_shaders", detached / "spv_shaders")
        # Exercise the Windows/Vulkan loader after package inventory and layout checks.
        omitted = prepare_native_loader_probe(detached, dll)
        dependency = detached / dll
        if key == "missingRendererDll":
            dependency.unlink()
        elif key == "invalidVulkanLoader":
            dependency.write_bytes(b"Invalid DLL image for package diagnostics\n")
        else:
            shutil.copyfile(old_loader, dependency)

        report = run.directory / (name + "-diagnostics.json")
        start = time.monotonic()
        observed = diagnose(run, detached / "ContainerCapture.exe", recipe, run.directory / (name + " batch"),
                            report, expected=1, renderer_status="startup-failed" if startup_codes else "unsupported-loader")
        elapsed = time.monotonic() - start
        error = read_json(report)["renderer"]["error"]
        if startup_codes:
            status = error["exitStatus"]
            require(type(status) is int and status in startup_codes,
                    f"Unexpected Windows loader exit status in {report}: {status}")
        else:
            detected, required = error["detectedApiVersion"], error["requiredApiVersion"]
            require(type(detected) is type(required) is int
                    and 0 < detected < required == ((1 << 22) | (4 << 12)),
                    f"Expected an older loader below Vulkan 1.4 in {report}: {detected}, {required}")
        failures[key] = {**observed, "dependency": dll, "unlistedInDetachedManifest": omitted,
                         "elapsedSeconds": elapsed, "error": error}
        if not startup_codes:
            failures[key]["loader"] = fingerprint(dependency)
    return failures


def system_vulkan_loader():
    import ctypes
    from ctypes import wintypes

    get_system_directory = ctypes.WinDLL("kernel32", use_last_error=True).GetSystemDirectoryW
    get_system_directory.argtypes = [wintypes.LPWSTR, wintypes.UINT]
    get_system_directory.restype = wintypes.UINT
    directory = ctypes.create_unicode_buffer(32768)
    require(0 < get_system_directory(directory, len(directory)) < len(directory),
            "Could not identify the Windows system directory")
    system_directory = Path(directory.value)
    if ctypes.sizeof(ctypes.c_void_p) == 4:
        # Sysnative bypasses WOW64 file redirection for the x64 application under test.
        system_directory = system_directory.parent / "Sysnative"
    loader = system_directory / "vulkan-1.dll"
    require(loader.is_file(), f"Missing x64 system Vulkan loader: {loader}")

    invalid = f"Expected an x64 PE system Vulkan loader: {loader}"
    amd64_machine = 0x8664
    with loader.open("rb") as stream:
        dos_header = stream.read(64)
        require(len(dos_header) == 64 and dos_header.startswith(b"MZ"), invalid)
        pe_offset, = struct.unpack_from("<I", dos_header, 0x3c)
        require(pe_offset >= len(dos_header), invalid)
        stream.seek(pe_offset)
        require(stream.read(6) == struct.pack("<4sH", b"PE\0\0", amd64_machine), invalid)
    return loader


def system_loader_layout_failure_check(run, runtime, recipe):
    manifest_path = runtime / "build-info.json"
    manifest = read_json(manifest_path)
    loader_name = "vulkan-1.dll"
    require(manifest.get("portable_vulkan_loader") is False
            and all(name.casefold() != loader_name for name in manifest["runtime_sha256"])
            and not os.path.lexists(runtime / loader_name),
            "--verify-system-loader-layout requires a verified archive that uses the system Vulkan loader")
    manifest_hash = sha256(manifest_path)

    system_loader = system_vulkan_loader()
    loader_fingerprint = fingerprint(system_loader)

    detached = run.directory / "unexpected app-local Vulkan loader runtime"
    detached.mkdir()
    copy_diagnostic_binaries(runtime, detached)
    shutil.copytree(runtime / "spv_shaders", detached / "spv_shaders")
    copied_loader = detached / loader_name
    shutil.copyfile(system_loader, copied_loader)
    require(fingerprint(copied_loader) == loader_fingerprint,
            "The detached Vulkan loader copy differs from the native system loader")

    report = run.directory / "unexpected-vulkan-loader-diagnostics.json"
    result = diagnose(run, detached / "ContainerCapture.exe", recipe, run.directory / "unexpected Vulkan loader batch",
                      report, expected=1, renderer_status="unexpected-vulkan-loader")
    document = read_json(report)
    require(document["backends"]["vulkanOffscreen"]["scope"] == "not-tested",
            f"Diagnostics probed Vulkan despite the unexpected app-local loader: {report}")
    require(sha256(manifest_path) == sha256(detached / manifest_path.name) == manifest_hash
            and not os.path.lexists(runtime / loader_name) and fingerprint(system_loader) == loader_fingerprint,
            "The loader-layout check changed the package manifest, package runtime, or system Vulkan loader")
    return {**result, "systemLoader": str(system_loader), "copiedLoader": loader_fingerprint,
            "error": document["renderer"]["error"]}


def executable_inventory_failure_checks(run, runtime, recipe, manifest):
    inventory = manifest.get("runtime_sha256", {})
    executables = {"captureApp": "ContainerCapture.exe", "renderer": "VulkanSceneRenderer.exe"}
    failures = {}
    for component, name in executables.items():
        if name not in inventory:
            continue
        label = f"modified-{name.removesuffix('.exe').lower()}"
        detached = run.directory / (label + " runtime")
        detached.mkdir()
        copy_diagnostic_binaries(runtime, detached)
        shutil.copytree(runtime / "spv_shaders", detached / "spv_shaders")
        original = fingerprint(runtime / name)
        changed = detached / name
        require(original["sha256"] == inventory[name] and fingerprint(changed) == original,
                f"The executable control must start from a verified package file: {name}")
        marker = b"\nDetached executable inventory test\n"
        with changed.open("ab") as stream:
            stream.write(marker)
        actual = fingerprint(changed)
        require(actual["byteSize"] == original["byteSize"] + len(marker) and actual["sha256"] != original["sha256"],
                f"The executable control did not change the copied file: {name}")

        report = run.directory / (label + "-diagnostics.json")
        observed = diagnose(run, detached / executables["captureApp"], recipe, run.directory / (label + " batch"), report,
                            expected=1, renderer_status="mismatched-executable" if component == "renderer" else "ready")
        document = read_json(report)
        for field, executable in executables.items():
            expected_hash = inventory.get(executable)
            status = "mismatched" if field == component else "matched" if expected_hash is not None else "not-listed"
            require(document[field]["executableInventory"] == {
                "status": status, "expectedSha256": expected_hash, "actualSha256": sha256(detached / executable),
            }, f"Diagnostics did not identify the right executable mismatch: {report}")
        error = document[component]["error"]
        require(error["stage"] == "package-executable" and error["message"] and error["action"]
                and fingerprint(runtime / name) == original, f"Missing actionable executable mismatch or changed package file: {report}")
        failures[component] = {**observed, "executable": name, "original": original, "modified": actual, "error": error}
    return failures


def runtime_dll_inventory_failure_checks(run, runtime, recipe, manifest):
    listed = listed_runtime_dlls(manifest)
    by_name = {name.casefold(): name for name in listed}
    cases = (
        ("missingGlfw", "missing-listed-glfw", "glfw3.dll", True),
        ("changedGlfw", "changed-listed-glfw", "glfw3.dll", False),
        ("missingBundledVulkanLoader", "missing-listed-vulkan-loader", "vulkan-1.dll", True),
    )
    failures = {}
    for key, label, name, missing in cases:
        if name not in by_name:
            continue
        name = by_name[name]
        detached = run.directory / (label + " runtime")
        detached.mkdir()
        copy_diagnostic_binaries(runtime, detached)
        shutil.copytree(runtime / "spv_shaders", detached / "spv_shaders")
        dll = detached / name
        original = fingerprint(runtime / name)
        require(original["sha256"] == listed[name] and fingerprint(dll) == original,
                f"The DLL control must start from a verified package file: {name}")
        if missing:
            dll.unlink()
            modified = None
        else:
            marker = b"\nDetached DLL inventory test\n"
            with dll.open("ab") as stream:
                stream.write(marker)
            modified = fingerprint(dll)
            require(modified["byteSize"] == original["byteSize"] + len(marker) and modified["sha256"] != original["sha256"],
                    f"The DLL inventory control did not change the copied file: {name}")
        report = run.directory / (label + "-diagnostics.json")
        observed = diagnose(run, detached / "ContainerCapture.exe", recipe, run.directory / (label + " batch"), report,
                            expected=1, renderer_status="missing-runtime-dlls" if missing else "invalid-runtime-dlls",
                            missing_dlls=(name,) if missing else (), changed_dlls=() if missing else (name,))
        require(read_json(detached / "build-info.json") == manifest and fingerprint(runtime / name) == original,
                f"The DLL test changed the package inventory or original file: {name}")
        failures[key] = {**observed, "dependency": name, "original": original, "modified": modified,
                         "error": read_json(report)["renderer"]["error"]}
    return failures


def package_manifest_failure_checks(run, runtime, recipe):
    detached = run.directory / "damaged package manifest runtime"
    detached.mkdir()
    copy_diagnostic_binaries(runtime, detached)
    shutil.copytree(runtime / "spv_shaders", detached / "spv_shaders")
    manifest_path = detached / "build-info.json"
    original_manifest = runtime / manifest_path.name
    original_hash = sha256(original_manifest) if original_manifest.is_file() else None
    cli, renderer = runtime / "ContainerCapture.exe", runtime / "VulkanSceneRenderer.exe"
    detached_cli, detached_renderer = detached / cli.name, detached / renderer.name

    def witness(label, capture, *, selected=None, cli_error=None, renderer_error=None):
        reasons = {name: reason for name, reason in (("captureApp", cli_error), ("renderer", renderer_error)) if reason}
        result = diagnose(run, capture, recipe, run.directory / f"{label} batch", run.directory / f"{label}-diagnostics.json",
                          expected=int(bool(reasons)), renderer_path=selected, manifest_errors=reasons,
                          renderer_status="invalid-package-manifest" if renderer_error else "ready")
        document = read_json(Path(result["path"]))
        return {**result, "errors": {name: document[name]["error"] for name in reasons}}

    manifest_path.write_bytes(b'{"runtime_sha256":')
    both = witness("truncated-package-manifest", detached_cli, cli_error="invalid-json", renderer_error="invalid-json")
    manifest_path.write_bytes(b"{}\x00trailing bytes")
    nul = witness("nul-package-manifest", detached_cli, cli_error="invalid-json", renderer_error="invalid-json")
    write_json(manifest_path, [])
    capture_only = witness("invalid-capture-manifest", detached_cli, selected=renderer, cli_error="invalid-root")
    write_json(manifest_path, {"runtime_sha256": []})
    renderer_only = witness("invalid-renderer-manifest", cli, selected=detached_renderer, renderer_error="invalid-field")
    manifest_path.unlink()
    manifest_path.mkdir()
    directory = witness("directory-package-manifest", cli, selected=detached_renderer, renderer_error="not-regular-file")
    manifest_path.rmdir()
    developer = witness("no-package-manifest", detached_cli)
    require((sha256(original_manifest) if original_manifest.is_file() else None) == original_hash,
            "The detached manifest tests changed the original package manifest")
    return {"truncatedPeerManifest": both, "nulByte": nul, "captureOnly": capture_only, "rendererOnly": renderer_only,
            "notRegularFile": directory, "developerRuntime": developer}


def failed_runtime_checks(run, runtime, recipe, unsupported_icd, old_loader):
    cli = runtime / "ContainerCapture.exe"
    no_icd = run.directory / "absent Vulkan driver.json"
    require(not no_icd.exists(), "Driver failure fixture must be a nonexistent ICD manifest")
    no_driver = diagnose(with_icd(run, no_icd), cli, recipe, run.directory / "no ICD batch",
                         run.directory / "no-icd-diagnostics.json", expected=1, renderer_status="unsupported-device")
    failures = {"noIcd": no_driver}
    failures.update(loader_failure_checks(run, runtime, recipe, old_loader))
    if unsupported_icd is not None:
        report = run.directory / "incompatible-device-diagnostics.json"
        detected = diagnose(with_icd(run, unsupported_icd), cli, recipe, run.directory / "incompatible device batch",
                            report, expected=1, renderer_status="unsupported-device")
        message = read_json(report)["renderer"]["error"]["message"]
        reasons = message.splitlines()
        require(len(reasons) > 1 and "No compatible Vulkan device for offscreen capture" in reasons[0]
                and any(":" in line.strip() for line in reasons[1:]),
                f"The ICD did not expose a detected but incompatible adapter: {message}")
        failures["incompatibleDevice"] = {**detected, "icd": str(unsupported_icd), "reason": message}

    partial = run.directory / "runtime with one unrelated shader"
    shaders = partial / "spv_shaders"
    shaders.mkdir(parents=True)
    copy_diagnostic_binaries(runtime, partial)
    manifest_path = runtime / "build-info.json"
    unrelated = "bim_sun_hours.frag.spv"
    original = runtime / "spv_shaders" / unrelated
    detached = shaders / unrelated
    shutil.copyfile(original, detached)
    report = run.directory / "missing-shaders-diagnostics.json"
    missing = diagnose(run, partial / cli.name, recipe, run.directory / "missing shaders batch", report,
                       expected=1, renderer_status="missing-shaders")
    renderer = read_json(report)["renderer"]
    require(renderer["compiledShaderCount"] == 1 and renderer["error"]["stage"] == "compiled-shaders"
            and renderer["error"]["action"] and "spv_shaders/scene_data_capture.comp.spv" in renderer["shaderInventory"]["missing"],
            f"The diagnostics did not identify required shaders missing beside the installed renderer: {report}")
    failures["incompleteShaders"] = {**missing, "onlyShader": unrelated, "inventory": renderer["shaderInventory"]}
    shader_key = f"spv_shaders/{unrelated}"
    manifest = read_json(manifest_path) if manifest_path.is_file() else {}
    executable_failures = executable_inventory_failure_checks(run, runtime, recipe, manifest)
    if executable_failures:
        failures["packageExecutables"] = executable_failures
    dll_failures = runtime_dll_inventory_failure_checks(run, runtime, recipe, manifest)
    if dll_failures:
        failures["packageRuntimeDlls"] = dll_failures
    failures["packageManifests"] = package_manifest_failure_checks(run, runtime, recipe)
    if shader_key in manifest.get("runtime_sha256", {}):
        original_digest = sha256(original)
        for path in original.parent.glob("*.spv"):
            if path.name == unrelated:
                continue
            try:
                os.link(path, shaders / path.name)
            except OSError:
                shutil.copyfile(path, shaders / path.name)
        # This file was detached with copyfile above. All possible hardlinks remain read-only.
        content = bytearray(detached.read_bytes())
        content[-1] ^= 1
        detached.write_bytes(content)
        scratch_manifest = partial / manifest_path.name
        stale_revision = {**manifest, "source_commit": "0" * 40}
        write_json(scratch_manifest, stale_revision)
        report = run.directory / "invalid-shaders-diagnostics.json"
        changed = diagnose(run, partial / cli.name, recipe, run.directory / "invalid shaders batch", report,
                           expected=1, renderer_status="invalid-shaders", build_mismatches=("source_commit",),
                           capture_build_mismatches=("source_commit",))
        renderer = read_json(report)["renderer"]
        inventory = renderer["shaderInventory"]
        require(inventory["scope"] == "packaged-shader-inventory" and inventory["missing"] == []
                and inventory["changed"] == [shader_key] and renderer["error"]["stage"] == "compiled-shaders"
                and renderer["error"]["action"] and sha256(original) == original_digest,
                f"The altered scratch shader was not identified independently of the installed payload: {report}")
        failures["invalidShader"] = {**changed, "changedShader": shader_key, "inventory": inventory}
        shutil.copyfile(original, detached)
        cases = (("stale-revision", stale_revision, ("source_commit",)),
                 ("wrong-configuration", {**manifest, "configuration": "Debug"}, ("configuration",)),
                 ("legacy-build-info", {key: value for key, value in manifest.items()
                                        if key not in ("source_commit", "configuration")}, ()))
        failures["packageBuild"] = {}
        for name, metadata, mismatches in cases:
            write_json(scratch_manifest, metadata)
            failures["packageBuild"][name] = diagnose(
                run, partial / cli.name, recipe, run.directory / f"{name} batch",
                run.directory / f"{name}-diagnostics.json", expected=int(bool(mismatches)),
                renderer_status="mismatched-build" if mismatches else "ready", build_mismatches=mismatches,
                capture_build_mismatches=mismatches)
        # Select the intact renderer explicitly. Its successful probe must not hide a mixed-build CLI.
        write_json(scratch_manifest, {**stale_revision, "configuration": "Debug"})
        failures["packageBuild"]["captureOnly"] = diagnose(
            run, partial / cli.name, recipe, run.directory / "mixed capture build batch",
            run.directory / "mixed-capture-build-diagnostics.json", expected=1,
            renderer_path=runtime / "VulkanSceneRenderer.exe", capture_build_mismatches=("source_commit", "configuration"))
    return failures


def capture_sample(run, cli, recipe, batch, plan, *, prefix=""):
    events = run.run(f"{prefix}capture", cli, "run", recipe, "--output", batch).stdout.splitlines()
    complete = json.loads(events[-1])
    require(complete["state"] == "complete" and complete["completed"] == 1, f"Incomplete packaged capture: {complete}")
    inspect = json.loads(run.run(f"{prefix}inspect", cli, "inspect", batch, "--samples").stdout)
    summary = {key: plan[key] for key in ("captureTarget", "recipe", "sampleCount")}
    summary.update(renderer=plan["renderer"]["executable"], sourceCount=len(plan["sources"]))
    require(inspect["batch"] == summary and read_json(batch / "batch.json") == plan
            and inspect["progress"]["state"] == "complete" and inspect["progress"]["completed"] == 1,
            "Reopened batch plan differs from validation")
    committed, = inspect["samples"]
    require(committed["id"] == SAMPLE and committed["state"] == "complete", f"Missing committed sample: {committed}")
    sample = batch / safe_relative(committed["path"])
    record = json.loads(run.run(f"{prefix}sample", cli, "sample", batch, SAMPLE).stdout)
    require(record == read_json(sample / "sample.json") and record["sampleId"] == SAMPLE, "Reopened sample receipt changed")
    require(record["outputs"] == {name: fingerprint(sample / name) for name in (
        "dataset.json", "labels.json", f"{FRAME}.json", f"{FRAME}.exr")}, "Committed capture sample fingerprint mismatch")
    return sample, record


def exercise(run, runtime, recipe, exporter, user_output, *, negative_case, unsupported_icd=None, old_loader=None,
             legacy_install=False):
    cli, renderer = runtime / "ContainerCapture.exe", runtime / "VulkanSceneRenderer.exe"
    batch = user_output / "capture batch"
    plan = json.loads(run.run("plan", cli, "validate", recipe).stdout)
    require((plan["schema"], plan["version"], plan["sampleCount"], plan["captureTarget"]) ==
            ("container.sensor-capture-batch", 1, 1, "offscreen"), "Unexpected native capture plan")
    require(plan["recipe"]["sha256"] == sha256(recipe) and plan["renderer"]["executable"] == fingerprint(renderer),
            "Plan used an unexpected recipe or renderer")
    report = diagnose(run, cli, recipe, batch, run.directory / "diagnostics.json", check_shader_inventory=not legacy_install,
                      check_runtime_dll_inventory=not legacy_install, check_package_manifest=not legacy_install,
                      require_capture_build_identity=not legacy_install)
    if negative_case:
        # A regular file in place of the parent blocks creation for any account.
        sentinel = run.directory / "existing user file.txt"
        sentinel.write_bytes(b"Unchanged user output\n")
        blocked = sentinel / "dataset"
        failed = diagnose(run, cli, recipe, blocked, run.directory / "unwritable-diagnostics.json",
                          expected=1, output_status="unwritable")
        error = run.run("unwritable-capture", cli, "run", recipe, "--output", blocked, expected=1)
        diagnostic = json.loads(error.stderr)
        require(diagnostic["schema"] == "container.capture-api-error" and diagnostic["code"] == "io"
                and "directory" in diagnostic["message"] and sentinel.read_bytes() == b"Unchanged user output\n",
                f"Wrong unwritable output failure or changed user file: {diagnostic}")
        report["unwritableOutput"] = {**failed, "condition": "existing-regular-file-at-parent-path"}
        report.update(failed_runtime_checks(run, runtime, recipe, unsupported_icd, old_loader))

    sample, record = capture_sample(run, cli, recipe, batch, plan)
    dataset = read_json(sample / "dataset.json")
    require((dataset["schema"], dataset["version"], dataset["sourceKind"], dataset["captureTarget"], dataset["frameCount"]) ==
            ("container.sensor-camera-dataset", 2, "gltf", "offscreen", 1)
            and dataset["sceneSource"]["primary"] == fingerprint(recipe.parent / "assembly.gltf")
            and dataset["splits"] == {"val": [0]}, "Unexpected calibrated committed dataset manifest")
    planes, probes = verify_pixels(sample)
    annotations = user_output / "annotation export"
    run.run("export", sys.executable, "-B", "-s", exporter, "--dataset", sample, "--output", annotations)
    review = {"batch": str(batch), "sample": str(sample), "reviewReceipt": record, "probes": probes,
              "annotations": verify_annotations(annotations, planes), "diagnostics": report}
    if not legacy_install:
        review["editorReview"] = verify_shipping_review(run, renderer, sample, annotations)
        recipe_directory = user_output / "relocated recipe"
        recipe_directory.mkdir()
        inputs = {}
        for name in FIXTURE_FILES:
            source = recipe.parent / name
            copied = recipe_directory / name
            shutil.copyfile(source, copied)
            inputs[name] = fingerprint(copied)
            require(inputs[name] == fingerprint(source), f"Relocated fixture differs: {name}")
        replay_recipe = recipe_directory / "capture.json"
        replay_batch = user_output / "replay batch"
        replay_plan = json.loads(run.run("replay-plan", cli, "validate", replay_recipe).stdout)
        require(replay_plan == plan, "Relocating the recipe changed the portable capture plan")
        sample_files, annotation_files = file_snapshot(sample), file_snapshot(annotations)
        replay_sample, replay_record = capture_sample(run, cli, replay_recipe, replay_batch, replay_plan, prefix="replay-")
        replay_plan_digest = sha256(replay_batch / "batch.json")
        require(replay_plan_digest == sha256(batch / "batch.json"), "Relocated capture changed the committed batch plan")
        require(replay_sample.relative_to(replay_batch) == sample.relative_to(batch) and replay_record == record,
                "Relocating the recipe changed the portable sample receipt or its relative location")
        source_refs = {"assembly.gltf": replay_record["source"]["asset"],
                       "assembly.labels.json": replay_record["source"]["labels"], "classes.json": replay_record["classMap"]}
        require(all(ref == {"path": name, **inputs[name]} for name, ref in source_refs.items()),
                "Replay receipts did not identify the relocated sources by relative path and fingerprint")
        require(file_snapshot(replay_sample) == sample_files, "Relocated capture changed committed sample files")

        replay_annotations = user_output / "replay annotation export"
        run.run("replay-export", sys.executable, "-B", "-s", exporter, "--dataset", replay_sample, "--output", replay_annotations)
        annotation_receipt = verify_annotations(replay_annotations, planes)
        require(file_snapshot(replay_annotations) == annotation_files, "Relocated capture changed the portable annotation export")
        editor_review = verify_shipping_review(run, renderer, replay_sample, replay_annotations, label="replay-editor")
        require(file_snapshot(sample) == sample_files and file_snapshot(annotations) == annotation_files,
                "Replay or Dataset Review changed the original sample or annotation export")
        review["relocatedReplay"] = {"recipe": str(replay_recipe), "inputs": inputs, "batch": str(replay_batch),
                                     "batchPlanSha256": replay_plan_digest, "sample": str(replay_sample),
                                     "sampleFileSha256": sample_files,
                                     "annotationFileSha256": annotation_files, "annotations": annotation_receipt,
                                     "editorReview": editor_review}
    return review


def package_version_key(label):
    pattern = r"[vV]?([0-9]+)\.([0-9]+)\.([0-9]+)(?:-([A-Za-z0-9.-]+))?"
    match = re.fullmatch(pattern, label) if isinstance(label, str) else None
    require(match is not None, f"Unexpected installer version: {label!r}")
    major, minor, patch, suffix = match.groups()
    identifiers = () if suffix is None else tuple(
        (0, int(identifier)) if identifier.isdecimal() else (1, identifier)
        for identifier in suffix.split("."))
    return (int(major), int(minor), int(patch)), suffix is None, identifiers


def installer_descriptor(executable, *, app_id=SMOKE_APP_ID):
    require(app_id in (SMOKE_APP_ID, RELEASE_APP_ID), f"Unexpected installer AppId: {app_id!r}")
    smoke_identity = app_id == SMOKE_APP_ID
    document = read_json(executable.with_suffix(".exe.json"))
    require(isinstance(document, dict)
            and document.get("schema") == "container.windows-offline-installer"
            and type(document.get("version")) is int and document["version"] == 1
            and document.get("appId") == app_id and document.get("smokeIdentity") is smoke_identity,
            f"Unexpected installer descriptor or AppId: {executable}")
    package_version = document.get("packageVersion")
    version_key = package_version_key(package_version)
    package_name = f"VulkanSceneRenderer-{package_version}-windows-x64"
    portable_zip = document.get("portableZip")
    require(portable_zip in (f"{package_name}.zip", f"{package_name}-robotics-preview.zip"),
            f"Installer descriptor has a noncanonical portable ZIP name: {executable}")
    setup_suffix = "-setup-smoke.exe" if smoke_identity else "-setup.exe"
    require(executable.name == portable_zip.removesuffix(".zip") + setup_suffix
            and document.get("installer") == executable.name,
            f"Installer and portable ZIP filenames do not identify the same package: {executable}")
    source_commit = document.get("sourceCommit")
    zip_sha256 = document.get("portableZipSha256")
    require(isinstance(source_commit, str) and re.fullmatch(r"[0-9a-f]{40}", source_commit)
            and isinstance(zip_sha256, str) and re.fullmatch(r"[0-9a-f]{64}", zip_sha256),
            f"Installer descriptor has an invalid source commit or portable ZIP checksum: {executable}")
    require(document.get("installerSha256") == sha256(executable),
            f"Installer checksum mismatch: {executable}")
    return document, version_key


def registry_rows(app_id):
    import winreg

    def field(key, name):
        try:
            return winreg.QueryValueEx(key, name)[0]
        except FileNotFoundError:
            return None

    rows = []
    for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
        for view in (winreg.KEY_WOW64_32KEY, winreg.KEY_WOW64_64KEY):
            root = r"Software\Microsoft\Windows\CurrentVersion\Uninstall"
            try:
                with winreg.OpenKey(hive, f"{root}\\{app_id}_is1", 0, winreg.KEY_READ | view) as key:
                    rows.append((hive, view, *(field(key, name) for name in
                                              ("DisplayVersion", "InstallLocation", "UninstallString"))))
            except FileNotFoundError:
                continue
    return rows


def owned_registrations(rows, install):
    import winreg

    # A user and machine registration can point to the same directory. Only a
    # current-user registration with the literal scratch path belongs to this run.
    return bool(rows) and install.resolve() == install and all(
        hive == winreg.HKEY_CURRENT_USER and isinstance(location, str) and Path(location) == install
        for hive, _, _, location, _ in rows)


def owned_uninstaller(registrations, install):
    require(owned_registrations(registrations, install),
            f"Refusing to uninstall outside the owned current-user scratch directory: {install}")
    commands = {entry[4] for entry in registrations}
    require(len(commands) == 1, "Unexpected divergent uninstall command")
    command, = commands
    require(isinstance(command, str), "The scratch installation has no uninstall command")
    command = command.strip()
    if command.startswith('"') and command.endswith('"'):
        command = command[1:-1]
    executable = Path(command)
    require(executable.parent == install and re.fullmatch(r"unins[0-9]+\.exe", executable.name)
            and executable.is_file() and executable.resolve(strict=True) == executable,
            "Uninstall executable is outside the expected install or is not a literal local file")
    return executable


def release_program_groups():
    import ctypes

    folder_path = ctypes.WinDLL("shell32").SHGetFolderPathW
    folder_path.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint, ctypes.c_wchar_p]
    folder_path.restype = ctypes.c_long
    program_groups = []
    for folder in (0x0002, 0x0017):  # CSIDL_PROGRAMS, CSIDL_COMMON_PROGRAMS
        value = ctypes.create_unicode_buffer(260)
        require(folder_path(None, folder, None, 0, value) == 0 and Path(value.value).is_absolute(),
                "Could not identify the Windows Start menu Programs folders")
        program_groups.append(Path(value.value) / "VulkanSceneRenderer")
    return tuple(program_groups)


def installed_identity(install, expected_version, expected_source_commit, *, app_id=SMOKE_APP_ID,
                       require_preview_local_links=True):
    rows = registry_rows(app_id)
    require(owned_registrations(rows, install) and all(row[2] == expected_version for row in rows),
            f"The installer did not register the expected current-user scratch install: {install}")
    manifest = verify_manifest(install, installed=True, require_preview_local_links=require_preview_local_links)
    require(manifest["version"] == expected_version and manifest["source_commit"] == expected_source_commit,
            f"The installed runtime manifest does not identify {expected_version} from {expected_source_commit}")
    return manifest


def file_snapshot(directory):
    return {path.relative_to(directory).as_posix(): sha256(path) for path in directory.rglob("*") if path.is_file()}


def verify_installed_payload(install, expected_runtime, installed_manifest):
    require(installed_manifest == read_json(expected_runtime / "build-info.json"),
            "The installed build-info.json differs from the verified ZIP manifest")
    expected_files = file_snapshot(expected_runtime)
    for name, digest in expected_files.items():
        path = install / safe_relative(name)
        require(path.is_file() and path.resolve(strict=True) == path and sha256(path) == digest,
                f"The installed file differs from the verified ZIP: {name}")
    return len(expected_files)


def verify_installer_archive(descriptor, archive, label):
    require(descriptor["packageVersion"] == archive["version"] and descriptor["sourceCommit"] == archive["sourceCommit"]
            and descriptor["portableZip"] == Path(archive["zip"]).name
            and descriptor["portableZipSha256"] == archive["sha256"],
            f"The {label} installer sidecar does not identify the verified portable ZIP")


def preview_files_to_retire(previous, current):
    require(previous.get("robotics_preview") is True and current.get("robotics_preview") is False,
            "Expected a verified robotics preview package followed by an ordinary package")
    previous_files = previous["runtime_sha256"]
    require(ROBOTICS_PREVIEW_PAYLOAD <= previous_files.keys(), "The prior preview inventory omits managed robotics files")
    current_names = {name.casefold() for name in current["runtime_sha256"]}
    obsolete = {name: previous_files[name] for name in sorted(ROBOTICS_PREVIEW_PAYLOAD)
                if name.casefold() not in current_names}
    require(obsolete, "The ordinary package does not omit any managed preview files")
    return obsolete


def ffmpeg_evidence_to_retire(previous, current):
    current_names = {name.casefold() for name in current["runtime_sha256"]}
    return sorted(name for name in previous["runtime_sha256"]
                  if name.casefold().rpartition("/")[0] == "third_party_licenses/ffmpeg"
                  and name.casefold() not in current_names)


def stage_installer(source, destination, descriptor):
    with source.open("rb") as original, destination.open("xb") as staged:
        shutil.copyfileobj(original, staged)
    expected_hash = descriptor["installerSha256"]
    require(sha256(destination) == expected_hash, f"Staged installer checksum mismatch: {source}")
    return {"executable": str(source), "sha256": expected_hash, "sourceCommit": descriptor["sourceCommit"]}


@contextmanager
def installer_lock():
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateMutexW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
    kernel.CreateMutexW.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    ctypes.set_last_error(0)
    handle = kernel.CreateMutexW(None, False, r"Global\Container.WindowsDatasetInstallerQualification")
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    already_exists = ctypes.get_last_error() == 183  # ERROR_ALREADY_EXISTS
    try:
        require(not already_exists, "Another Windows dataset installer qualification is running")
        yield
    finally:
        kernel.CloseHandle(handle)


@contextmanager
def deny_file_delete_sharing(path):
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                                  wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.restype = wintypes.BOOL
    generic_read = 0x80000000
    share_read_and_write = 0x01 | 0x02
    open_existing = 3
    file_attribute_normal = 0x80
    handle = kernel.CreateFileW(str(path), generic_read, share_read_and_write, None, open_existing,
                                file_attribute_normal, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        kernel.CloseHandle(handle)


def verify_locked_preview_preservation(run, install, app_id, other_app_id, groups, modified_preview, record_preview_edits):
    registrations = registry_rows(app_id)
    executable = owned_uninstaller(registrations, install)
    unrelated = registry_rows(other_app_id)
    script = install / safe_relative(PREVIEW_COLLISION_PATH)
    locked = install / safe_relative(PREVIEW_LOCK_PATH)
    require(locked.resolve(strict=True) == locked, f"Refusing to lock a linked preview file: {locked}")
    installed = file_snapshot(install)
    paths = sorted(entry.relative_to(install).as_posix() for entry in install.rglob("*"))
    shortcuts = [(os.path.lexists(group), file_snapshot(group)) for group in groups]
    log = run.directory / "locked-preview-uninstall.log"
    with deny_file_delete_sharing(locked):
        rejected = run.run("reject-locked-preview-uninstall", executable, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART",
                           f"/LOG={log}", expected=None)
        record_preview_edits("afterBlockedUninstall")
        text = log.read_text(encoding="utf-8-sig", errors="replace").casefold()
        staged = text.find(f"Temporarily preserved omitted robotics preview file: {script} in ".casefold())
        restored = text.find(f"Restored retained robotics preview file: {script}".casefold())
        result = {
            "lockedFile": PREVIEW_LOCK_PATH,
            "exitCode": rejected.returncode,
            "uninstallLog": str(log),
            "scriptStagedAndRestored": 0 <= staged < restored,
            "lockedFileDiagnostic": f"Could not protect the retained robotics preview file: {locked}".casefold() in text,
            "applicationUnchanged": (file_snapshot(install) == installed
                                     and sorted(entry.relative_to(install).as_posix() for entry in install.rglob("*")) == paths),
            "registrationsUnchanged": registry_rows(app_id) == registrations and registry_rows(other_app_id) == unrelated,
            "shortcutsUnchanged": [(os.path.lexists(group), file_snapshot(group)) for group in groups] == shortcuts,
            "editedFilesUnchanged": all(snapshots["afterBlockedUninstall"] == snapshots["beforeUninstall"]
                                        for snapshots in modified_preview.values()),
        }
        evidence = run.directory / "locked-preview-preservation.json"
        write_json(evidence, result)
        require(rejected.returncode != 0 and result["scriptStagedAndRestored"] and result["lockedFileDiagnostic"],
                f"The locked preview file did not abort uninstall and restore the already staged script. See {evidence}")
        require(all(result[name] for name in ("applicationUnchanged", "registrationsUnchanged", "shortcutsUnchanged",
                                              "editedFilesUnchanged")),
                f"The blocked uninstall changed application files, registration, shortcuts, or preview edits. See {evidence}")
    return result


def verify_vulkan_upgrade_failure(run, install, upgrade_setup, args, groups, other_app_id, recipe,
                                  loader, installed_loader, *, block_payload_install=False):
    project = recipe.parent.parent
    # This file is the first package payload written by the ordinary installers.
    locked = install / "BimRoboticsTwin.exe" if block_payload_install else loader
    lane = "rollback-vulkan-loader-upgrade" if block_payload_install else "locked-vulkan-loader-upgrade"
    installed = file_snapshot(install)
    project_files = file_snapshot(project)
    registrations = registry_rows(SMOKE_APP_ID)
    unrelated = registry_rows(other_app_id)
    shortcuts = [(os.path.lexists(group), file_snapshot(group)) for group in groups]
    log = run.directory / f"{lane}.log"
    evidence = run.directory / f"{lane}.json"
    require(loader.resolve(strict=True) == loader and fingerprint(loader) == installed_loader,
            "The Vulkan loader differs from the verified package")
    require(locked.resolve(strict=True) == locked and locked.is_file(), f"Refusing to lock an unexpected file: {locked}")
    with deny_file_delete_sharing(locked):
        upgrade = run.run(lane, upgrade_setup, *args, f"/DIR={install}", f"/LOG={log}", expected=None)
    log_text = log.read_text(encoding="utf-8-sig", errors="replace")
    manifest = read_json(install / "build-info.json")
    current = file_snapshot(install)
    if block_payload_install:
        # Inno can write its uninstaller internals before copying the package payload.
        for name in installed.keys() | current.keys():
            if re.fullmatch(r"unins\d+\.(exe|dat|msg)", name, re.IGNORECASE):
                installed.pop(name, None)
                current.pop(name, None)
    staged = log_text.find("Staged the verified app-local Vulkan loader before upgrade: ")
    restored = log_text.find("Restored the app-local Vulkan loader: ")
    result = {
        "lockedFile": locked.name, "exitCode": upgrade.returncode, "setupLog": str(log),
        "installedVersionAfterAttempt": manifest["version"],
        "installerDiagnostic": LOCKED_LOADER_DIAGNOSTIC in log_text and "Close any applications" in log_text,
        "failedRetirementLogged": f"Could not retire obsolete runtime file: {loader.name}" in log_text,
        "loaderStagedAndRestored": 0 <= staged < restored,
        "packagedLoaderUnchanged": loader.is_file() and fingerprint(loader) == installed_loader,
        "stagedLoaderAbsent": not os.path.lexists(install / VULKAN_LOADER_UPGRADE_BACKUP),
        "applicationPayloadUnchanged": current == installed,
        "projectUnchanged": file_snapshot(project) == project_files,
        "registrationsUnchanged": registry_rows(SMOKE_APP_ID) == registrations and registry_rows(other_app_id) == unrelated,
        "shortcutsUnchanged": [(os.path.lexists(group), file_snapshot(group)) for group in groups] == shortcuts,
    }
    write_json(evidence, result)
    if (not block_payload_install and upgrade.returncode == 0 and manifest["portable_vulkan_loader"] is False
            and result["packagedLoaderUnchanged"]):
        diagnostic = run.directory / "locked-upgrade-runtime-diagnostics.json"
        result["unreadyInstalledRuntime"] = diagnose(
            run, install / "ContainerCapture.exe", recipe, run.directory / "locked upgrade diagnostic batch",
            diagnostic, expected=1, renderer_status="unexpected-vulkan-loader")
        write_json(evidence, result)
    if block_payload_install:
        require(upgrade.returncode != 0 and result["loaderStagedAndRestored"] and f"Dest filename: {locked}" in log_text,
                f"The failed install did not restore the staged app-local Vulkan loader. See {evidence}")
    else:
        require(upgrade.returncode == 7 and result["installerDiagnostic"],
                f"Setup did not reject the locked app-local Vulkan loader during preflight. See {evidence}")
    require(all(result[name] for name in ("packagedLoaderUnchanged", "stagedLoaderAbsent", "applicationPayloadUnchanged", "projectUnchanged",
                                          "registrationsUnchanged", "shortcutsUnchanged")),
            f"The blocked upgrade changed the previous installation or user project. See {evidence}")
    return result


def installer_lifecycle(work, timeout, v1, v2, archive, *, app_id=SMOKE_APP_ID, expect_vulkan_loader_retirement=False,
                        expect_unowned_preview_collision=False, expect_modified_vulkan_loader_collision=False,
                        expect_modified_preview_preservation=False, expect_locked_preview_preservation=False,
                        expect_locked_vulkan_loader_retirement=False, expect_vulkan_loader_rollback=False):
    first, first_version = installer_descriptor(v1, app_id=app_id)
    second, second_version = installer_descriptor(v2, app_id=app_id)
    require(first_version < second_version, "The second installer must carry a newer version")
    verify_installer_archive(second, archive, "upgrade")
    upgrade_runtime = Path(archive["relocatedRuntime"])
    first_preview = first["portableZip"].endswith("-robotics-preview.zip")
    second_preview = second["portableZip"].endswith("-robotics-preview.zip")
    preview_upgrade = first_preview and not second_preview
    if expect_modified_preview_preservation:
        require(preview_upgrade, "Modified preview preservation requires a preview installer followed by an ordinary installer")
    if expect_unowned_preview_collision:
        require(app_id == SMOKE_APP_ID and not first_preview and second_preview and not expect_vulkan_loader_retirement,
                "Preview collision smoke requires an ordinary smoke installer followed by a newer robotics preview smoke installer")
    test_loader_rejection = (expect_modified_vulkan_loader_collision or expect_locked_vulkan_loader_retirement
                             or expect_vulkan_loader_rollback)
    if test_loader_rejection:
        require(app_id == SMOKE_APP_ID and expect_vulkan_loader_retirement and not first_preview and not second_preview,
                "Vulkan loader upgrade rejection requires two ordinary payloads with the smoke AppId")
    loader_name = "vulkan-1.dll"
    if preview_upgrade or expect_vulkan_loader_retirement or expect_unowned_preview_collision:
        upgrade_manifest = read_json(upgrade_runtime / "build-info.json")
    if expect_vulkan_loader_retirement:
        require(upgrade_manifest["portable_vulkan_loader"] is False
                and all(name.casefold() != loader_name for name in upgrade_manifest["runtime_sha256"])
                and not os.path.lexists(upgrade_runtime / loader_name),
                "The verified upgrade ZIP must use the installed system Vulkan loader")
    release = app_id == RELEASE_APP_ID
    other_app_id = SMOKE_APP_ID if release else RELEASE_APP_ID
    require(not registry_rows(app_id), f"An installation is already registered for {app_id}. Refusing to replace it.")
    other_before = registry_rows(other_app_id)
    groups = ()
    first_runtime = None
    if release:
        require(not other_before, f"An installation is already registered for {other_app_id}. Use a clean test host.")
        groups = release_program_groups()
        require(not any(os.path.lexists(group) for group in groups),
                "A VulkanSceneRenderer Start menu group already exists. Refusing to replace it.")
    elif expect_unowned_preview_collision or test_loader_rejection or expect_modified_preview_preservation:
        groups = tuple(group.with_name("VulkanSceneRenderer Installer Smoke Test") for group in release_program_groups())
        require(not any(os.path.lexists(group) for group in groups),
                "A VulkanSceneRenderer smoke Start menu group already exists. Refusing to replace it.")
    run = runner(work, timeout)
    if release or preview_upgrade or expect_unowned_preview_collision or test_loader_rejection:
        first_archive_work = work / "initial portable package"
        first_archive_work.mkdir()
        first_runtime, first_archive = extract_archive(v1.with_name(first["portableZip"]), first_archive_work,
                                                       require_preview_local_links=not preview_upgrade)
        verify_installer_archive(first, first_archive, "initial")
        if preview_upgrade:
            preview_obsolete = preview_files_to_retire(read_json(first_runtime / "build-info.json"), upgrade_manifest)
        if expect_unowned_preview_collision:
            initial_info = read_json(first_runtime / "build-info.json")
            collision_path = safe_relative(PREVIEW_COLLISION_PATH)
            require(initial_info.get("robotics_preview") is False and upgrade_manifest.get("robotics_preview") is True
                    and not os.path.lexists(first_runtime / collision_path)
                    and (upgrade_runtime / collision_path).is_file()
                    and PREVIEW_COLLISION_PATH in upgrade_manifest["runtime_sha256"],
                    "Verified ordinary and preview ZIPs do not introduce the expected preview script")
    install = (work / "fresh application directory").resolve()
    project = work / "user-owned project"
    project.mkdir()
    staged = work / "verified setup executables"
    staged.mkdir()
    initial_setup, upgrade_setup = staged / v1.name, staged / v2.name
    installers = [stage_installer(v1, initial_setup, first), stage_installer(v2, upgrade_setup, second)]
    preserve_note = release or expect_vulkan_loader_retirement or preview_upgrade
    user_note = install / "upgrade-user-note.txt"
    # This file shares the directory and extension of the preview script, but belongs to the user.
    user_script = install / "tools" / "user_camera_review.py"
    preservation_paths = [user_note] if preserve_note else []
    if preview_upgrade:
        preservation_paths.append(user_script)
    expected_after_uninstall = set(preservation_paths)
    modified_preview = {}
    preservation_witness = work / "modified-preview-preservation.json"

    def record_preview_edits(phase):
        if not modified_preview:
            return
        for name, result in modified_preview.items():
            path = install / safe_relative(name)
            result[phase] = fingerprint(path) if path.is_file() and path.resolve(strict=True) == path else None
        write_json(preservation_witness, {"installDirectory": str(install), "files": modified_preview})

    def uninstall_complete():
        remaining = {path for path in install.rglob("*") if path.is_file() or path.is_symlink()}
        return (not registry_rows(app_id) and not any(os.path.lexists(group) for group in groups)
                and remaining <= expected_after_uninstall)

    args = ("/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-")
    require(not os.path.lexists(install) and install.is_relative_to(work), "Refusing to install outside a fresh scratch directory")
    require(not registry_rows(app_id) and registry_rows(other_app_id) == other_before
            and not any(os.path.lexists(group) for group in groups), "Installer preflight state changed before setup")
    try:
        run.run("install-first", initial_setup, *args, f"/DIR={install}", f"/LOG={work / 'install-first.log'}")
        initial_manifest = installed_identity(install, first["packageVersion"], first["sourceCommit"], app_id=app_id,
                                              require_preview_local_links=not preview_upgrade)
        if first_runtime is not None:
            first_payload_count = verify_installed_payload(install, first_runtime, initial_manifest)
        if release:
            require(all((groups[0] / name).is_file() for name in ("VulkanSceneRenderer.lnk", "Quick Start.lnk")),
                    "The ordinary installer did not create its two current-user Start menu shortcuts")
        for path in preservation_paths:
            with path.open("xb") as stream:
                stream.write(b"# User-owned work in the application folder.\n")
        application_files = {path: fingerprint(path) for path in preservation_paths}
        if preview_upgrade:
            installed_preview = {name: fingerprint(install / safe_relative(name)) for name in preview_obsolete}
            require({name: value["sha256"] for name, value in installed_preview.items()} == preview_obsolete,
                    "Obsolete preview file did not match the initial manifest before upgrade")
            if expect_modified_preview_preservation:
                require(PREVIEW_LOCAL_EDITS.keys() <= preview_obsolete.keys(),
                        "The ordinary package must omit both preview files selected for editing")
                for name, change in PREVIEW_LOCAL_EDITS.items():
                    path = install / safe_relative(name)
                    require(path.resolve(strict=True) == path, f"Refusing to edit a linked preview file: {path}")
                    with path.open("ab") as stream:
                        stream.write(change)
                    application_files[path] = fingerprint(path)
                    expected_after_uninstall.add(path)
                    modified_preview[name] = {"packaged": installed_preview[name]}
                record_preview_edits("beforeUpgrade")
        if expect_vulkan_loader_retirement:
            app_loader = install / loader_name
            require(initial_manifest["portable_vulkan_loader"] is True and app_loader.is_file(),
                    "The first installer must include an app-local Vulkan loader")
            installed_loader = fingerprint(app_loader)
            require(installed_loader["sha256"] == initial_manifest["runtime_sha256"].get(loader_name),
                    "The app-local Vulkan loader differs from the first package's runtime manifest")
        # A historical preview is only the installed payload being retired. Use the verified current ZIP to seed user data.
        capture_runtime = upgrade_runtime if preview_upgrade else install
        recipe = shutil.copytree(capture_runtime / "examples" / "dataset", project / "recipe") / "capture.json"
        registrations = registry_rows(app_id)
        require(owned_registrations(registrations, install) and all(row[2] == first["packageVersion"] for row in registrations)
                and registry_rows(other_app_id) == other_before, "Installer registration changed before the upgrade")
        if test_loader_rejection:
            user_output = project / "existing-user-output.txt"
            with user_output.open("xb") as stream:
                stream.write(b"User-owned output predating the upgrade.\n")
        if expect_locked_vulkan_loader_retirement:
            locked_loader = verify_vulkan_upgrade_failure(run, install, upgrade_setup, args, groups, other_app_id,
                                                          recipe, app_loader, installed_loader)
        if expect_vulkan_loader_rollback:
            loader_rollback = verify_vulkan_upgrade_failure(run, install, upgrade_setup, args, groups, other_app_id,
                                                            recipe, app_loader, installed_loader,
                                                            block_payload_install=True)
        if expect_modified_vulkan_loader_collision:
            project_before = file_snapshot(project)
            system_loader = system_vulkan_loader()
            modified_loader = fingerprint(system_loader)
            require(modified_loader["sha256"] != installed_loader["sha256"],
                    "The test needs a native system loader different from the first package's bundled loader")
            require(app_loader.resolve(strict=True) == app_loader, "Refusing to replace a linked application loader")
            packaged_loader = work / "previous packaged vulkan-1.dll"
            shutil.copyfile(app_loader, packaged_loader)
            require(fingerprint(packaged_loader) == installed_loader, "The loader backup differs from the verified package")
            shutil.copyfile(system_loader, app_loader)
            require(fingerprint(app_loader) == modified_loader,
                    "The modified application loader differs from the native system loader")
            installed_before = file_snapshot(install)
            shortcuts_before = [(os.path.lexists(group), file_snapshot(group)) for group in groups]
            rejection_log = work / "modified-vulkan-loader-collision.log"
            rejected = run.run("reject-modified-vulkan-loader", upgrade_setup, *args,
                               f"/DIR={install}", f"/LOG={rejection_log}", expected=7)
            log_text = rejection_log.read_text(encoding="utf-8-sig", errors="replace")
            require(LOADER_COLLISION_DIAGNOSTIC in log_text and "Move the file out of the application directory" in log_text,
                    f"Setup did not explain how to resolve the app-local Vulkan loader conflict. See {rejection_log}")
            require(file_snapshot(install) == installed_before and fingerprint(app_loader) == modified_loader,
                    "Rejected setup changed the existing application or the modified Vulkan loader")
            require(file_snapshot(project) == project_before, "Rejected setup changed user-owned recipe or output bytes")
            require(registry_rows(app_id) == registrations and registry_rows(other_app_id) == other_before
                    and [(os.path.lexists(group), file_snapshot(group)) for group in groups] == shortcuts_before,
                    "Rejected setup changed installer registrations or shortcuts")
            require(fingerprint(system_loader) == modified_loader, "The native system loader changed during verification")
            # Move the user-supplied DLL aside within the scratch directory and restore the old package's loader.
            preserved_loader = work / "preserved modified vulkan-1.dll"
            require(app_loader.resolve(strict=True) == app_loader and not os.path.lexists(preserved_loader),
                    "Refusing to move the modified loader outside the owned scratch directory")
            app_loader.rename(preserved_loader)
            shutil.copyfile(packaged_loader, app_loader)
            require(fingerprint(app_loader) == installed_loader, "The restored application loader differs from the old package")
            loader_collision = {"file": loader_name, "exitCode": rejected.returncode,
                                "diagnostic": LOADER_COLLISION_DIAGNOSTIC, "setupLog": str(rejection_log),
                                "unchangedApplicationFiles": len(installed_before), "unchangedProjectFiles": len(project_before),
                                "registrationsAndShortcutsUnchanged": True,
                                "preservedLoader": {"file": str(preserved_loader), **modified_loader}}
        smoke = exercise(run, capture_runtime, recipe, capture_runtime / "tools/export_sensor_annotations.py", project,
                         negative_case=False, legacy_install=True)
        sample = Path(smoke["sample"])
        annotations = Path(smoke["annotations"]["export"]).parent
        if release and not preview_upgrade:
            initial_review = verify_shipping_review(run, install / "VulkanSceneRenderer.exe", sample, annotations,
                                                    label="review-initial")
        initial_equipment = None
        if initial_manifest.get("offline_equipment_example") and not preview_upgrade:
            initial_equipment = verify_equipment_review(run, install, project / "initial equipment replay",
                                                        initial_manifest["source_commit"], label="equipment-initial")
        original = file_snapshot(project)
        require(registry_rows(app_id) == registrations and registry_rows(other_app_id) == other_before,
                "Installer registration changed before the upgrade")
        if expect_unowned_preview_collision:
            collision = install / collision_path
            backup = work / "preserved collision.py"
            with collision.open("xb") as stream:
                stream.write(b"# User-owned script at the incoming preview path.\n")
            collision_fingerprint = fingerprint(collision)
            require(collision_fingerprint["sha256"] != upgrade_manifest["runtime_sha256"][PREVIEW_COLLISION_PATH],
                    "The seeded user file unexpectedly matches the incoming script")
            installed_before = file_snapshot(install)
            shortcuts_before = [(os.path.lexists(group), file_snapshot(group)) for group in groups]
            rejection_log = work / "preview-collision.log"
            rejected = run.run("reject-unowned-preview-collision", upgrade_setup, *args,
                               f"/DIR={install}", f"/LOG={rejection_log}", expected=7)
            diagnostic = PREVIEW_COLLISION_DIAGNOSTIC + PREVIEW_COLLISION_PATH
            log_text = rejection_log.read_text(encoding="utf-8-sig", errors="replace").replace("\\", "/")
            require(diagnostic.casefold() in log_text.casefold(),
                    f"Setup did not explain the collision at {PREVIEW_COLLISION_PATH}. See {rejection_log}")
            require(file_snapshot(install) == installed_before and fingerprint(collision) == collision_fingerprint,
                    "Rejected setup changed the existing application or user-owned script")
            require(file_snapshot(project) == original, "Rejected setup changed user-owned recipe or dataset bytes")
            require(registry_rows(app_id) == registrations and registry_rows(other_app_id) == other_before
                    and [(os.path.lexists(group), file_snapshot(group)) for group in groups] == shortcuts_before,
                    "Rejected setup changed installer registrations or shortcuts")
            require(collision.resolve(strict=True) == collision and backup.parent == work and not os.path.lexists(backup),
                    "Refusing to move the test collision outside the owned scratch directory")
            collision.rename(backup)
            collision_receipt = {"file": PREVIEW_COLLISION_PATH, "exitCode": rejected.returncode,
                                 "diagnostic": diagnostic, "setupLog": str(rejection_log),
                                 "unchangedApplicationFiles": len(installed_before), "unchangedProjectFiles": len(original),
                                 "registrationsAndShortcutsUnchanged": True,
                                 "preservedUserFile": {"file": str(backup), **collision_fingerprint}}
        run.run("upgrade", upgrade_setup, *args, f"/DIR={install}", f"/LOG={work / 'upgrade.log'}")
        record_preview_edits("afterUpgrade")
        if expect_vulkan_loader_retirement:
            require(not os.path.lexists(app_loader), f"The upgrade left the app-local Vulkan loader in place: {app_loader}")
            require(not os.path.lexists(install / VULKAN_LOADER_UPGRADE_BACKUP),
                    "The upgrade left an app-local Vulkan loader staging file in the installation")
        if preview_upgrade:
            remaining_preview = [name for name in sorted(installed_preview.keys() - modified_preview.keys())
                                 if os.path.lexists(install / safe_relative(name))]
            require(not remaining_preview, f"The upgrade left obsolete preview files in place: {remaining_preview}")
        installed_manifest = installed_identity(install, second["packageVersion"], second["sourceCommit"], app_id=app_id)
        upgraded_payload_count = verify_installed_payload(install, upgrade_runtime, installed_manifest)
        obsolete_ffmpeg = ffmpeg_evidence_to_retire(initial_manifest, installed_manifest)
        remaining_ffmpeg = [name for name in obsolete_ffmpeg if os.path.lexists(install / safe_relative(name))]
        require(not remaining_ffmpeg, f"The upgrade left obsolete FFmpeg redistribution files: {remaining_ffmpeg}")
        if expect_unowned_preview_collision:
            run.run("reinstall-unchanged-preview", upgrade_setup, *args, f"/DIR={install}",
                    f"/LOG={work / 'reinstall-unchanged-preview.log'}")
            reinstalled = installed_identity(install, second["packageVersion"], second["sourceCommit"], app_id=app_id)
            require(verify_installed_payload(install, upgrade_runtime, reinstalled) == upgraded_payload_count,
                    "Reinstalling the unchanged preview did not preserve the verified payload")
            collision_receipt.update(upgradeAfterMovingCollision=True, unchangedPreviewReinstalled=True)
        require(file_snapshot(project) == original, "Upgrade changed user-owned recipe or dataset bytes")
        for path, digest in application_files.items():
            require(path.is_file() and fingerprint(path) == digest, f"Upgrade changed or removed the user-owned file: {path}")
        if expect_vulkan_loader_retirement:
            upgraded_diagnostics = diagnose(run, install / "ContainerCapture.exe", recipe,
                                             run.directory / "upgraded system loader batch",
                                             run.directory / "upgraded-system-loader-diagnostics.json")
        opened = run.run("inspect-upgraded", install / "ContainerCapture.exe", "sample", smoke["batch"], SAMPLE)
        require(json.loads(opened.stdout) == smoke["reviewReceipt"], "Upgraded runtime could not reopen the committed sample")
        upgraded_review = verify_shipping_review(run, install / "VulkanSceneRenderer.exe", sample, annotations,
                                                  label="review-upgraded")
        upgraded_equipment = None
        preserved = original
        if installed_manifest.get("offline_equipment_example"):
            equipment_output = project / "upgraded equipment replay"
            upgraded_equipment = verify_equipment_review(run, install, equipment_output,
                                                         installed_manifest["source_commit"], label="equipment-upgraded")
            preserved = {**original, **{f"{equipment_output.name}/{name}": digest
                                       for name, digest in file_snapshot(equipment_output).items()}}
        if modified_preview:
            script = install / safe_relative(PREVIEW_COLLISION_PATH)
            require(script.resolve(strict=True) == script, f"Refusing to edit a linked preview script: {script}")
            with script.open("ab") as stream:
                stream.write(b"\n# Additional customization after the ordinary upgrade.\n")
            record_preview_edits("beforeUninstall")
            latest_script = modified_preview[PREVIEW_COLLISION_PATH]["beforeUninstall"]
            require(latest_script is not None and latest_script != application_files[script],
                    "The post-upgrade edit did not change the preview script")
            application_files[script] = latest_script
            for name, snapshots in modified_preview.items():
                require(snapshots["beforeUninstall"] == application_files[install / safe_relative(name)],
                        f"Unexpected preview file contents before uninstall: {name}")
        if expect_locked_preview_preservation:
            locked_preview = verify_locked_preview_preservation(run, install, app_id, other_app_id, groups, modified_preview,
                                                               record_preview_edits)
    finally:
        registrations = registry_rows(app_id)
        if registrations:
            executable = owned_uninstaller(registrations, install)
            run.run("uninstall", executable, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART",
                    f"/LOG={work / 'uninstall.log'}")
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not uninstall_complete():
                time.sleep(0.1)
        record_preview_edits("afterUninstall")
    require(uninstall_complete(), "Uninstall left application files, a registration, or an ordinary Start menu group")
    require(registry_rows(other_app_id) == other_before, "The lifecycle changed the unrelated installation registration")
    require(file_snapshot(project) == preserved, "Uninstall changed user-owned project files")
    receipt = {"appId": app_id, "versions": [first["packageVersion"], second["packageVersion"]], "installers": installers,
               "installDirectory": str(install), "userProject": str(project), "preservedFiles": preserved,
               "upgradedEditorReview": upgraded_review,
               "verifiedUpgradedPayloadFiles": upgraded_payload_count,
               "reopenedAfterUpgrade": True, "uninstalled": True}
    if initial_equipment is not None:
        receipt["initialEquipmentReview"] = initial_equipment
    if obsolete_ffmpeg:
        receipt["retiredFfmpegEvidence"] = obsolete_ffmpeg
    if upgraded_equipment is not None:
        receipt["upgradedEquipmentReview"] = upgraded_equipment
    for name, snapshots in modified_preview.items():
        require(snapshots["afterUninstall"] == snapshots["beforeUninstall"],
                f"Uninstall did not preserve the latest edited preview file: {name}. See {preservation_witness}")
    for path, digest in application_files.items():
        require(path.is_file() and fingerprint(path) == digest, f"Uninstall changed or removed the user-owned file: {path}")
    if preserve_note:
        receipt["preservedApplicationFile"] = {"file": user_note.name, **application_files[user_note]}
    if first_runtime is not None:
        receipt.update(initialArchive=first_archive, verifiedInitialPayloadFiles=first_payload_count)
    if release:
        receipt.update(smokeRegistrationUnchanged=True, ordinaryStartMenuGroupsRemoved=True)
        if not preview_upgrade:
            receipt["initialEditorReview"] = initial_review
    else:
        receipt["ordinaryRegistrationUnchanged"] = True
    if expect_vulkan_loader_retirement:
        receipt["vulkanLoaderRetirement"] = {"file": loader_name, "installedBeforeUpgrade": installed_loader,
                                            "absentAfterUpgrade": True, "upgradedDiagnostics": upgraded_diagnostics,
                                            "preservedApplicationFile": receipt["preservedApplicationFile"]}
    if expect_modified_vulkan_loader_collision:
        require(fingerprint(preserved_loader) == modified_loader, "Retry or uninstall changed the preserved Vulkan loader")
        receipt["modifiedVulkanLoaderCollision"] = {**loader_collision, "upgradeAfterRestoringPackagedLoader": True}
    if expect_locked_vulkan_loader_retirement:
        receipt["lockedVulkanLoaderRetirement"] = {**locked_loader, "upgradeAfterReleasingHandle": True}
    if expect_vulkan_loader_rollback:
        receipt["vulkanLoaderRollback"] = {**loader_rollback, "upgradeAfterReleasingHandle": True}
    if preview_upgrade:
        receipt["roboticsPreviewRetirement"] = {
            "installedBeforeUpgrade": installed_preview,
            "userProjectCaptureRuntime": str(upgrade_runtime),
            "preservedUnrelatedFile": {"file": user_script.relative_to(install).as_posix(), **application_files[user_script]},
        }
        if modified_preview:
            receipt["roboticsPreviewRetirement"]["retiredUnchangedFiles"] = sorted(
                installed_preview.keys() - modified_preview.keys())
            receipt["modifiedPreviewPreservation"] = {"evidence": str(preservation_witness), "files": modified_preview}
        else:
            receipt["roboticsPreviewRetirement"]["absentAfterUpgrade"] = True
    if expect_unowned_preview_collision:
        require(fingerprint(backup) == collision_fingerprint, "Retry or uninstall changed the preserved user-owned script")
        receipt["unownedPreviewCollision"] = collision_receipt
    if expect_locked_preview_preservation:
        receipt["lockedPreviewPreservation"] = locked_preview
    return receipt


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--archive", type=Path, help="Built Windows dataset ZIP beside its SHA-256 checksum")
    source.add_argument("--host-runtime", type=Path, help="Development build using checkout fixtures and exporter")
    parser.add_argument("--output", type=Path, required=True, help="Fresh scratch evidence directory")
    parser.add_argument("--installer-v1", type=Path, help="First installer plus adjacent .exe.json descriptor")
    parser.add_argument("--installer-v2", type=Path, help="Newer installer with the same AppId")
    parser.add_argument("--release-installers", action="store_true",
                        help="Exercise the ordinary installer identity on a clean host instead of the smoke identity")
    parser.add_argument("--deep-runtime-path", action="store_true",
                        help="Run the ZIP dataset and editor smoke with packaged shader paths beyond MAX_PATH")
    parser.add_argument("--expect-vulkan-loader-retirement", action="store_true",
                        help="Verify an installer upgrade from a bundled Vulkan loader to the installed system loader")
    parser.add_argument("--expect-modified-vulkan-loader-collision", action="store_true",
                        help="Verify a smoke installer preserves a modified app-local Vulkan loader and rejects the upgrade")
    parser.add_argument("--expect-locked-vulkan-loader-retirement", action="store_true",
                        help="Verify a smoke installer rejects an upgrade while the verified app-local Vulkan loader is in use")
    parser.add_argument("--expect-vulkan-loader-rollback", action="store_true",
                        help="Verify a smoke installer restores the staged Vulkan loader if payload installation fails")
    parser.add_argument("--expect-unowned-preview-collision", action="store_true",
                        help="Run the installer lifecycle for an unowned robotics preview script collision")
    parser.add_argument("--expect-modified-preview-preservation", action="store_true",
                        help="Verify edited preview files survive an ordinary upgrade and uninstall")
    parser.add_argument("--expect-locked-preview-preservation", action="store_true",
                        help="Verify uninstall safely aborts when an edited preview file cannot be moved")
    parser.add_argument("--unsupported-icd", type=Path, help="Optional installed ICD for an adapter below the renderer's Vulkan requirements")
    parser.add_argument("--old-vulkan-loader", type=Path, help="Optional Windows x64 Vulkan loader DLL below Vulkan 1.4")
    parser.add_argument("--verify-system-loader-layout", action="store_true",
                        help="Check that a system-loader archive rejects a Vulkan loader copied beside the renderer")
    parser.add_argument("--timeout", type=int, default=180, help="Timeout in seconds for each subprocess")
    args = parser.parse_args(argv)
    if os.name != "nt":
        parser.error("The runtime and installer smoke require Windows")
    if bool(args.installer_v1) != bool(args.installer_v2) or (args.host_runtime and args.installer_v1):
        parser.error("Provide both installer versions and an archive to exercise the installer lifecycle")
    if args.release_installers and not (args.archive and args.installer_v1 and args.installer_v2):
        parser.error("--release-installers requires the release ZIP and both ordinary installers")
    if args.deep_runtime_path and (not args.archive or args.installer_v1):
        parser.error("--deep-runtime-path requires a ZIP-only smoke without installers")
    if args.expect_vulkan_loader_retirement and not (args.archive and args.installer_v1 and args.installer_v2):
        parser.error("--expect-vulkan-loader-retirement requires the upgrade archive and both installers")
    if args.expect_modified_vulkan_loader_collision and (args.release_installers or not args.expect_vulkan_loader_retirement):
        parser.error("--expect-modified-vulkan-loader-collision requires smoke installers and --expect-vulkan-loader-retirement")
    if args.expect_locked_vulkan_loader_retirement and (args.release_installers or not args.expect_vulkan_loader_retirement):
        parser.error("--expect-locked-vulkan-loader-retirement requires smoke installers and --expect-vulkan-loader-retirement")
    if args.expect_vulkan_loader_rollback and (args.release_installers or not args.expect_vulkan_loader_retirement):
        parser.error("--expect-vulkan-loader-rollback requires smoke installers and --expect-vulkan-loader-retirement")
    if args.expect_unowned_preview_collision and (not (args.archive and args.installer_v1 and args.installer_v2)
                                                  or args.release_installers or args.expect_vulkan_loader_retirement):
        parser.error("--expect-unowned-preview-collision requires the preview ZIP and both smoke installers")
    if args.expect_modified_preview_preservation and not (args.archive and args.installer_v1 and args.installer_v2):
        parser.error("--expect-modified-preview-preservation requires the ordinary ZIP and both installers")
    if args.expect_locked_preview_preservation and not args.expect_modified_preview_preservation:
        parser.error("--expect-locked-preview-preservation requires --expect-modified-preview-preservation")
    if args.verify_system_loader_layout and not args.archive:
        parser.error("--verify-system-loader-layout requires an archive")
    if args.timeout <= 0:
        parser.error("Timeout must be positive")
    unsupported_icd = args.unsupported_icd.resolve() if args.unsupported_icd else None
    if unsupported_icd is not None and not unsupported_icd.is_file():
        parser.error("--unsupported-icd must refer to an existing ICD manifest file")
    old_loader = args.old_vulkan_loader.resolve() if args.old_vulkan_loader else None
    if old_loader is not None and not old_loader.is_file():
        parser.error("--old-vulkan-loader must refer to an existing Vulkan loader DLL")
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=False)
    report = {"schema": "container.windows-dataset-package-smoke", "version": 1, "passed": False,
              "scope": "development-host" if args.host_runtime else "offline-package",
              "environmentScope": "isolated-process-with-host-vulkan"}
    try:
        run = runner(work / "runtime verification", args.timeout)
        if args.archive:
            runtime, report["archive"] = extract_archive(args.archive.resolve(strict=True), work,
                                                         deep_runtime_path=args.deep_runtime_path)
            recipe, exporter = runtime / "examples/dataset/capture.json", runtime / "tools/export_sensor_annotations.py"
            if args.verify_system_loader_layout:
                report["systemLoaderLayout"] = system_loader_layout_failure_check(run, runtime, recipe)
        else:
            runtime = args.host_runtime.resolve(strict=True)
            recipe, exporter = ROOT / "examples/dataset/capture.json", ROOT / "tools/export_sensor_annotations.py"
        report["workingDirectory"] = str(run.cwd)
        # Installer failure lanes capture and reopen their datasets within the installed lifecycle.
        focused_installer = (args.expect_unowned_preview_collision or args.expect_modified_vulkan_loader_collision
                             or args.expect_modified_preview_preservation or args.expect_locked_vulkan_loader_retirement
                             or args.expect_vulkan_loader_rollback)
        if not focused_installer or unsupported_icd or old_loader:
            userdata = work / "user output"
            userdata.mkdir()
            report["dataset"] = exercise(run, runtime, recipe, exporter, userdata, negative_case=True,
                                         unsupported_icd=unsupported_icd, old_loader=old_loader)
            if args.archive and read_json(runtime / "build-info.json").get("offline_equipment_example"):
                report["equipment"] = verify_equipment_review(run, runtime, userdata / "equipment replay",
                                                              report["archive"]["sourceCommit"], label="equipment-zip")
        if args.installer_v1:
            with installer_lock():
                report["installer"] = installer_lifecycle(
                    work / "isolated installer lifecycle", args.timeout, args.installer_v1.resolve(strict=True),
                    args.installer_v2.resolve(strict=True), report["archive"],
                    app_id=RELEASE_APP_ID if args.release_installers else SMOKE_APP_ID,
                    expect_vulkan_loader_retirement=args.expect_vulkan_loader_retirement,
                    expect_unowned_preview_collision=args.expect_unowned_preview_collision,
                    expect_modified_vulkan_loader_collision=args.expect_modified_vulkan_loader_collision,
                    expect_modified_preview_preservation=args.expect_modified_preview_preservation,
                    expect_locked_preview_preservation=args.expect_locked_preview_preservation,
                    expect_locked_vulkan_loader_retirement=args.expect_locked_vulkan_loader_retirement,
                    expect_vulkan_loader_rollback=args.expect_vulkan_loader_rollback)
        report["passed"] = True
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, AssertionError,
            subprocess.SubprocessError, zipfile.BadZipFile) as error:
        report["error"] = str(error)
        print(f"Dataset package smoke failed: {error}", file=sys.stderr)
    finally:
        write_json(work / "results.json", report)
    print(f"Dataset package smoke evidence: {work / 'results.json'}")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
