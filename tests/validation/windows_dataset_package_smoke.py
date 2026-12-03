"""Verify an offline Windows dataset ZIP and optional isolated Inno Setup upgrade."""

from __future__ import annotations

import argparse
from dataclasses import dataclass, replace
import json
import math
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import time
import zipfile

from bim_sensor_camera_runtime_regression import read_exr
from ltc_package_smoke import isolated_environment, require, safe_relative, sha256
from packaged_dataset_review_smoke import verify_shipping_review


ROOT = Path(__file__).resolve().parents[2]
FIXTURE_FILES = ("capture.json", "classes.json", "assembly.gltf", "assembly.labels.json")
EXPORT_FILES = ("export_sensor_annotations.py", "sensor_annotation_source.py", "sensor_annotation_formats.py",
                "bim_robotics_camera_exr.py")
REQUIRED_PAYLOAD = {
    "ContainerCapture.exe", "VulkanSceneRenderer.exe",
    *(f"examples/dataset/{name}" for name in FIXTURE_FILES), *(f"tools/{name}" for name in EXPORT_FILES),
}
SMOKE_APP_ID = "VulkanSceneRenderer.Windows.x64.Smoke"
RELEASE_APP_ID = "VulkanSceneRenderer.Windows.x64"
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


def verify_manifest(runtime, installed=False):
    info_path = runtime / "build-info.json"
    info = read_json(info_path)
    require(info["platform"] == "windows-x64" and info["configuration"] == "Release"
            and re.fullmatch(r"[a-f0-9]{40}", info["source_commit"]), f"Invalid runtime manifest: {info_path}")
    expected = info["runtime_sha256"]
    require(isinstance(expected, dict), f"Invalid runtime hash table: {info_path}")
    require(REQUIRED_PAYLOAD <= expected.keys(),
            f"Missing required dataset manifest entries: {sorted(REQUIRED_PAYLOAD - expected.keys())}")
    for name, digest in expected.items():
        path = (runtime / safe_relative(name)).resolve(strict=True)
        require(path.is_relative_to(runtime) and path.is_file() and sha256(path) == digest, f"Payload hash mismatch: {path}")
    executables = {path.name for path in runtime.glob("*.exe")}
    if installed:
        executables -= {name for name in executables if re.fullmatch(r"unins[0-9]+\.exe", name)}
    dlls = {path.name for path in runtime.glob("*.dll")}
    shaders = {f"spv_shaders/{path.name}" for path in (runtime / "spv_shaders").glob("*.spv")}
    require(bool(shaders) and len(shaders) == info["compiled_shader_count"] and len(dlls) == info["runtime_dll_count"]
            and executables | dlls | shaders <= expected.keys(), f"Runtime manifest omits executable, DLL or shader files: {runtime}")
    require({path.name for path in (runtime / "examples/dataset").iterdir()} == set(FIXTURE_FILES),
            "The installed dataset example does not match the fixture allowlist")
    return info


def extract_archive(archive, work):
    checksum = archive.with_suffix(".zip.sha256")
    if not checksum.is_file():
        checksum = archive.parent / "SHA256SUMS.txt"
    hashes = {}
    for row in checksum.read_text(encoding="utf-8-sig").splitlines():
        match = re.fullmatch(r"([0-9a-fA-F]{64})\s+\*?(.+)", row)
        if match:
            hashes[match[2]] = match[1].lower()
    digest = sha256(archive)
    require(hashes.get(archive.name) == digest, f"ZIP checksum mismatch: {archive}")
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
    runtime = work / "relocated ZIP runtime"
    (extracted / archive.stem).rename(runtime)
    info = verify_manifest(runtime)
    return runtime, {"zip": str(archive), "sha256": digest, "relocatedRuntime": str(runtime),
                     "version": info["version"], "sourceCommit": info["source_commit"],
                     "verifiedPayloadFiles": len(info["runtime_sha256"])}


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


def diagnose(run, cli, recipe, target, report, *, expected=0, renderer_status="ready", output_status="writable",
             check_shader_inventory=True):
    run.run(report.stem, cli, "diagnose", "--output", report, "--recipe", recipe, "--dataset-output", target, expected=expected)
    document = read_json(report)
    require((document["schema"], document["version"], document["ok"]) ==
            ("container.capture-diagnostics", 1, expected == 0), f"Unexpected explicit diagnostics report: {report}")
    require(document["captureApp"]["build"] == fingerprint(cli)
            and document["renderer"]["executable"] == fingerprint(cli.parent / "VulkanSceneRenderer.exe")
            and document["renderer"]["status"] == renderer_status
            and document["recipe"]["supportedSchema"] == "container.sensor-capture-recipe"
            and document["recipe"]["status"] == "valid" and document["recipe"]["supportedVersion"] == 1,
            f"Missing or incorrect packaged runtime capabilities in {report}")
    renderer = document["renderer"]
    device, backends = document["device"], document["backends"]
    failure_stage = {"unsupported-device": "vulkan-device", "unsupported-loader": "vulkan-loader",
                     "startup-failed": "renderer-startup"}.get(renderer_status)
    if failure_stage:
        require(device is None and not backends["vulkanOffscreen"]["enabled"] and not backends["deferredRaster"]["supported"]
                and renderer["error"]["stage"] == failure_stage and renderer["error"]["message"] and renderer["error"]["action"],
                f"Missing actionable {failure_stage} failure in {report}")
    else:
        require(device["name"] and device["driverName"] and type(device["driverVersion"]) is int
                and backends["vulkanOffscreen"]["enabled"] and backends["vulkanOffscreen"]["transferSource"]
                and backends["deferredRaster"]["supported"], f"Missing native Vulkan capabilities in {report}")
    if renderer_status == "startup-failed":
        require(renderer.get("build") is None, f"Diagnostics reported a native build without a renderer startup: {report}")
    manifest_path = cli.parent / "build-info.json"
    shader_scope = "core-sensor-shaders"
    if manifest_path.is_file():
        manifest = read_json(manifest_path)
        if any(name.startswith("spv_shaders/") and name.endswith(".spv") for name in manifest.get("runtime_sha256", {})):
            shader_scope = "packaged-shader-inventory"
        expected_package = {key: manifest[key] for key in ("version", "source_commit", "configuration", "platform", "vulkan_api")}
        require(document["captureApp"]["package"] == document["renderer"]["package"] == expected_package,
                f"Diagnostics did not use the installed package manifest: {report}")
        if renderer_status != "startup-failed":
            require(renderer["build"]["revision"] == manifest["source_commit"],
                    f"Packaged renderer build revision differs from build-info.json: {report}")
    require(document["output"]["status"] == output_status and (output_status != "unwritable" or document["output"]["action"]),
            f"Missing requested output capability in {report}")
    if renderer_status == "ready" and check_shader_inventory:
        inventory = renderer["shaderInventory"]
        require(inventory["scope"] == shader_scope
                and inventory["missing"] == inventory["changed"] == [], f"Incomplete runtime shader inventory in {report}")
    require(not target.exists(), f"Diagnostics created a dataset instead of just probing: {target}")
    return {"path": str(report), "sha256": sha256(report)}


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
        failures[key] = {**observed, "dependency": dll, "elapsedSeconds": elapsed, "error": error}
        if not startup_codes:
            failures[key]["loader"] = fingerprint(dependency)
    return failures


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
    if manifest_path.is_file() and shader_key in read_json(manifest_path).get("runtime_sha256", {}):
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
        report = run.directory / "invalid-shaders-diagnostics.json"
        changed = diagnose(run, partial / cli.name, recipe, run.directory / "invalid shaders batch", report,
                           expected=1, renderer_status="invalid-shaders")
        renderer = read_json(report)["renderer"]
        inventory = renderer["shaderInventory"]
        require(inventory["scope"] == "packaged-shader-inventory" and inventory["missing"] == []
                and inventory["changed"] == [shader_key] and renderer["error"]["stage"] == "compiled-shaders"
                and renderer["error"]["action"] and sha256(original) == original_digest,
                f"The altered scratch shader was not identified independently of the installed payload: {report}")
        failures["invalidShader"] = {**changed, "changedShader": shader_key, "inventory": inventory}
    return failures


def exercise(run, runtime, recipe, exporter, user_output, *, negative_case, unsupported_icd=None, old_loader=None,
             legacy_install=False):
    cli, renderer = runtime / "ContainerCapture.exe", runtime / "VulkanSceneRenderer.exe"
    batch = user_output / "capture batch"
    plan = json.loads(run.run("plan", cli, "validate", recipe).stdout)
    require((plan["schema"], plan["version"], plan["sampleCount"], plan["captureTarget"]) ==
            ("container.sensor-capture-batch", 1, 1, "offscreen"), "Unexpected native capture plan")
    require(plan["recipe"]["sha256"] == sha256(recipe) and plan["renderer"]["executable"] == fingerprint(renderer),
            "Plan used an unexpected recipe or renderer")
    report = diagnose(run, cli, recipe, batch, run.directory / "diagnostics.json", check_shader_inventory=not legacy_install)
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

    events = run.run("capture", cli, "run", recipe, "--output", batch).stdout.splitlines()
    complete = json.loads(events[-1])
    require(complete["state"] == "complete" and complete["completed"] == 1, f"Incomplete packaged capture: {complete}")
    inspect = json.loads(run.run("inspect", cli, "inspect", batch, "--samples").stdout)
    summary = {key: plan[key] for key in ("captureTarget", "recipe", "sampleCount")}
    summary.update(renderer=plan["renderer"]["executable"], sourceCount=len(plan["sources"]))
    require(inspect["batch"] == summary and read_json(batch / "batch.json") == plan
            and inspect["progress"]["state"] == "complete" and inspect["progress"]["completed"] == 1,
            "Reopened batch plan differs from validation")
    committed, = inspect["samples"]
    require(committed["id"] == SAMPLE and committed["state"] == "complete", f"Missing committed sample: {committed}")
    sample = batch / safe_relative(committed["path"])
    record = json.loads(run.run("sample", cli, "sample", batch, SAMPLE).stdout)
    require(record == read_json(sample / "sample.json") and record["sampleId"] == SAMPLE, "Reopened sample receipt changed")
    require(record["outputs"] == {name: fingerprint(sample / name) for name in (
        "dataset.json", "labels.json", f"{FRAME}.json", f"{FRAME}.exr")}, "Committed capture sample fingerprint mismatch")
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
    return review


def installer_descriptor(executable):
    document = read_json(executable.with_suffix(".exe.json"))
    require((document["schema"], document["version"], document["appId"], document["smokeIdentity"]) ==
            ("container.windows-offline-installer", 1, SMOKE_APP_ID, True)
            and document["installer"] == executable.name and document["installerSha256"] == sha256(executable),
            f"Refusing an installer without the exact smoke AppId and verified checksum: {executable}")
    match = re.fullmatch(r"v?(\d+)\.(\d+)\.(\d+)(?:-[A-Za-z0-9.-]+)?", document["packageVersion"])
    require(match is not None, f"Unexpected installer version: {document['packageVersion']}")
    return document, tuple(map(int, match.groups()))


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


def installed_identity(install, expected_version):
    import winreg

    rows = registry_rows(SMOKE_APP_ID)
    require(bool(rows) and all(hive == winreg.HKEY_CURRENT_USER and isinstance(location, str) and Path(location).resolve() == install
                              and version == expected_version for hive, _, version, location, _ in rows),
            f"The installer did not register the expected current-user scratch install: {install}")
    manifest = verify_manifest(install, installed=True)
    require(manifest["version"] == expected_version,
            f"The installed runtime manifest does not match {expected_version}")
    return manifest


def file_snapshot(directory):
    return {path.relative_to(directory).as_posix(): sha256(path) for path in directory.rglob("*") if path.is_file()}


def installer_lifecycle(work, timeout, v1, v2, archive, *, expect_vulkan_loader_retirement=False):
    first, first_version = installer_descriptor(v1)
    second, second_version = installer_descriptor(v2)
    require(first_version < second_version, "The second smoke installer must carry a newer version")
    require(second["packageVersion"] == archive["version"] and second["sourceCommit"] == archive["sourceCommit"]
            and second["portableZip"] == Path(archive["zip"]).name and second["portableZipSha256"] == archive["sha256"],
            "The upgrade installer sidecar does not identify the verified portable ZIP")
    loader_name = "vulkan-1.dll"
    if expect_vulkan_loader_retirement:
        upgrade_runtime = Path(archive["relocatedRuntime"])
        upgrade_manifest = read_json(upgrade_runtime / "build-info.json")
        require(upgrade_manifest["portable_vulkan_loader"] is False
                and all(name.casefold() != loader_name for name in upgrade_manifest["runtime_sha256"])
                and not os.path.lexists(upgrade_runtime / loader_name),
                "The verified upgrade ZIP must use the installed system Vulkan loader")
    require(not registry_rows(SMOKE_APP_ID), "A smoke install is already registered. Refusing to replace it.")
    release_before = registry_rows(RELEASE_APP_ID)
    run = runner(work, timeout)
    install = (work / "fresh application directory").resolve()
    project = work / "user-owned project"
    project.mkdir()
    args = ("/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-")
    require(not install.exists() and install.is_relative_to(work), "Refusing to install outside a fresh scratch directory")
    try:
        run.run("install-first", v1, *args, f"/DIR={install}", f"/LOG={work / 'install-first.log'}")
        initial_manifest = installed_identity(install, first["packageVersion"])
        if expect_vulkan_loader_retirement:
            app_loader = install / loader_name
            require(initial_manifest["portable_vulkan_loader"] is True and app_loader.is_file(),
                    "The first smoke installer must include an app-local Vulkan loader")
            installed_loader = fingerprint(app_loader)
            require(installed_loader["sha256"] == initial_manifest["runtime_sha256"].get(loader_name),
                    "The app-local Vulkan loader differs from the first package's runtime manifest")
            user_note = install / "upgrade-user-note.txt"
            with user_note.open("xb") as stream:
                stream.write(b"User-owned note in the application folder.\n")
            original_note = fingerprint(user_note)
        recipe = shutil.copytree(install / "examples" / "dataset", project / "recipe") / "capture.json"
        smoke = exercise(run, install, recipe, install / "tools/export_sensor_annotations.py", project,
                         negative_case=False, legacy_install=True)
        original = file_snapshot(project)
        run.run("upgrade", v2, *args, f"/DIR={install}", f"/LOG={work / 'upgrade.log'}")
        if expect_vulkan_loader_retirement:
            require(not os.path.lexists(app_loader), f"The upgrade left the app-local Vulkan loader in place: {app_loader}")
        installed_manifest = installed_identity(install, second["packageVersion"])
        require(file_snapshot(project) == original, "Upgrade changed user-owned recipe or dataset bytes")
        if expect_vulkan_loader_retirement:
            require(installed_manifest == upgrade_manifest, "The upgraded installation differs from the verified ZIP manifest")
            require(user_note.is_file() and fingerprint(user_note) == original_note,
                    "Upgrade changed or removed the user-owned note in the application folder")
            upgraded_diagnostics = diagnose(run, install / "ContainerCapture.exe", recipe,
                                             run.directory / "upgraded system loader batch",
                                             run.directory / "upgraded-system-loader-diagnostics.json")
        opened = run.run("inspect-upgraded", install / "ContainerCapture.exe", "sample", smoke["batch"], SAMPLE)
        require(json.loads(opened.stdout) == smoke["reviewReceipt"], "Upgraded runtime could not reopen the committed sample")
        upgraded_review = verify_shipping_review(run, install / "VulkanSceneRenderer.exe", Path(smoke["sample"]),
                                                 Path(smoke["annotations"]["export"]).parent, label="review-upgraded")
    finally:
        registrations = registry_rows(SMOKE_APP_ID)
        if registrations:
            require(all(isinstance(row[3], str) and isinstance(row[4], str) and Path(row[3]).resolve() == install
                        for row in registrations),
                    f"Refusing to uninstall outside the owned scratch directory: {install}")
            uninstall = {Path(row[4].strip('"')).resolve() for row in registrations}
            require(len(uninstall) == 1, "Unexpected divergent uninstall command")
            executable, = uninstall
            require(executable.parent == install and executable.is_file()
                    and re.fullmatch(r"unins[0-9]+\.exe", executable.name), "Uninstall executable is outside the expected install")
            run.run("uninstall", executable, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART",
                    f"/LOG={work / 'uninstall.log'}")
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and (
                    registry_rows(SMOKE_APP_ID) or any((install / name).exists() for name in
                                                     ("ContainerCapture.exe", "VulkanSceneRenderer.exe"))):
                time.sleep(0.1)
    require(not registry_rows(SMOKE_APP_ID) and not any((install / name).exists() for name in
            ("ContainerCapture.exe", "VulkanSceneRenderer.exe")), "Smoke uninstall left the application")
    require(registry_rows(RELEASE_APP_ID) == release_before, "Smoke lifecycle changed an ordinary installation registration")
    require(file_snapshot(project) == original, "Uninstall changed user-owned recipe or dataset bytes")
    receipt = {"appId": SMOKE_APP_ID, "versions": [first["packageVersion"], second["packageVersion"]],
               "installDirectory": str(install), "userProject": str(project), "preservedFiles": original,
               "upgradedEditorReview": upgraded_review,
               "reopenedAfterUpgrade": True, "uninstalled": True, "ordinaryRegistrationUnchanged": True}
    if expect_vulkan_loader_retirement:
        require(user_note.is_file() and fingerprint(user_note) == original_note,
                "Uninstall changed or removed the user-owned note in the application folder")
        receipt["vulkanLoaderRetirement"] = {"file": loader_name, "installedBeforeUpgrade": installed_loader,
                                            "absentAfterUpgrade": True, "upgradedDiagnostics": upgraded_diagnostics,
                                            "preservedApplicationFile": {"file": user_note.name, **original_note}}
    return receipt


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--archive", type=Path, help="Built Windows dataset ZIP beside its SHA-256 checksum")
    source.add_argument("--host-runtime", type=Path, help="Development build using checkout fixtures and exporter")
    parser.add_argument("--output", type=Path, required=True, help="Fresh scratch evidence directory")
    parser.add_argument("--installer-v1", type=Path, help="First smoke installer plus adjacent .exe.json descriptor")
    parser.add_argument("--installer-v2", type=Path, help="Newer installer with the same smoke AppId")
    parser.add_argument("--expect-vulkan-loader-retirement", action="store_true",
                        help="Verify an installer upgrade from a bundled Vulkan loader to the installed system loader")
    parser.add_argument("--unsupported-icd", type=Path, help="Optional installed ICD for an adapter below the renderer's Vulkan requirements")
    parser.add_argument("--old-vulkan-loader", type=Path, help="Optional Windows x64 Vulkan loader DLL below Vulkan 1.4")
    parser.add_argument("--timeout", type=int, default=180, help="Timeout in seconds for each subprocess")
    args = parser.parse_args(argv)
    if os.name != "nt":
        parser.error("The runtime and installer smoke require Windows")
    if bool(args.installer_v1) != bool(args.installer_v2) or (args.host_runtime and args.installer_v1):
        parser.error("Provide both smoke installer versions and an archive to exercise the installer lifecycle")
    if args.expect_vulkan_loader_retirement and not (args.archive and args.installer_v1 and args.installer_v2):
        parser.error("--expect-vulkan-loader-retirement requires the upgrade archive and both smoke installers")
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
            runtime, report["archive"] = extract_archive(args.archive.resolve(strict=True), work)
            recipe, exporter = runtime / "examples/dataset/capture.json", runtime / "tools/export_sensor_annotations.py"
        else:
            runtime = args.host_runtime.resolve(strict=True)
            recipe, exporter = ROOT / "examples/dataset/capture.json", ROOT / "tools/export_sensor_annotations.py"
        report["workingDirectory"] = str(run.cwd)
        userdata = work / "user output"
        userdata.mkdir()
        report["dataset"] = exercise(run, runtime, recipe, exporter, userdata, negative_case=True,
                                     unsupported_icd=unsupported_icd, old_loader=old_loader)
        if args.installer_v1:
            report["installer"] = installer_lifecycle(
                work / "isolated installer lifecycle", args.timeout, args.installer_v1.resolve(strict=True),
                args.installer_v2.resolve(strict=True), report["archive"],
                expect_vulkan_loader_retirement=args.expect_vulkan_loader_retirement)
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
