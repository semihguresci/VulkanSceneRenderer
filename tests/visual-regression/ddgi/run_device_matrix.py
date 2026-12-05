#!/usr/bin/env python3
"""Run the opt-in DDGI and ray-query validation matrix on one Vulkan adapter."""

import argparse
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import sys
import time
from urllib.parse import unquote, urlsplit

from device_matrix_capabilities import match_capture_device, parse_vulkaninfo, select_device
from device_matrix_correctness import CORNELL, check_fallback, run_correctness
from device_matrix_ctest import (CPU_TESTS, DEVICE_UUID_ENV, GPU_TESTS, SPIRV_TESTS, registered_shader_inputs,
                                 run_registered_tests)
from device_matrix_timing import run_timing
from device_matrix_validation import (clean_validation_environment, require_no_validation_layer,
                                      require_sync_validation, timing_environment, validation_environment,
                                      write_validation_settings)
from run_performance import Config, ERROR_PATTERN, read_capture_telemetry, validate_config, validate_png_capture


REPO = Path(__file__).resolve().parents[3]
VENDOR_IDS = {0x1002: "AMD", 0x8086: "Intel", 0x10DE: "NVIDIA"}
IDENTITY_FIELDS = ("vendorId", "deviceId", "gpu", "driverVersion", "vulkanApiVersion")
DEVICE_OVERRIDES = (
    "VK_DRIVER_FILES", "VK_ADD_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_LOADER_DRIVERS_SELECT",
    "VK_LOADER_DRIVERS_DISABLE", "VK_LOADER_DEVICE_SELECT", "VK_LOADER_DISABLE_SELECT",
    "MESA_VK_DEVICE_SELECT", "DRI_PRIME", "VK_LAYER_PATH", "VK_ADD_LAYER_PATH", "VK_LOADER_LAYERS_DISABLE",
    DEVICE_UUID_ENV,
)
DATA_SUFFIXES = {".ifc", ".ifcx", ".gltf", ".glb", ".bin", ".ktx2", ".dds", ".jpg", ".jpeg", ".webp"}


def now():
    return datetime.now(timezone.utc).isoformat()


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return {"path": str(path), "sha256": digest.hexdigest(), "sizeBytes": path.stat().st_size}


def write_json(path, data):
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n", encoding="utf-8", newline="\n")
    temporary.replace(path)


def dependencies(model):
    files = [model]
    suffix = model.suffix.lower()
    if suffix not in {".gltf", ".glb"}:
        return files
    if suffix == ".glb":
        # Read only the leading JSON chunk to look up external buffers and images.
        with model.open("rb") as stream:
            header = stream.read(20)
            if len(header) != 20:
                raise ValueError(f"{model}: incomplete GLB header")
            magic, version, length, json_length, kind = struct.unpack("<4sIII4s", header)
            if (magic != b"glTF" or version != 2 or length != os.fstat(stream.fileno()).st_size
                    or kind != b"JSON" or not 0 < json_length <= length - len(header) or json_length % 4):
                raise ValueError(f"{model}: invalid GLB header or JSON chunk")
            data = stream.read(json_length)
            if len(data) != json_length:
                raise ValueError(f"{model}: truncated GLB JSON chunk")
    else:
        data = model.read_bytes()
    document = json.loads(data)
    if not isinstance(document, dict):
        raise ValueError(f"{model}: expected a glTF JSON object")
    for table in ("buffers", "images"):
        resources = document.get(table, [])
        if not isinstance(resources, list) or not all(isinstance(resource, dict) for resource in resources):
            raise ValueError(f"{model}: expected an array of objects in glTF {table}")
        for resource in resources:
            if "uri" not in resource:
                continue
            uri = resource["uri"]
            if not isinstance(uri, str) or not uri:
                raise ValueError(f"{model}: expected a nonempty URI in glTF {table}")
            if uri.startswith("data:"):
                continue
            parsed = urlsplit(uri)
            if parsed.scheme or parsed.netloc or parsed.query or parsed.fragment:
                raise ValueError(f"Use local glTF dependencies for reproducible captures: {uri}")
            files.append((model.parent / unquote(parsed.path)).resolve(strict=True))
    return list(dict.fromkeys(files))


def environment_for_run():
    # Ignore inherited validation forcing and GoogleTest filters. Preserve the
    # caller's driver/ICD selection so inventory, captures and tests see it.
    removed = {"CONTAINER_DDGI_ASYNC_QUEUE", "CONTAINER_RUN_GPU_DDGI", "CONTAINER_RUN_GPU_RAY_QUERY"}
    return {k: v for k, v in clean_validation_environment(os.environ).items()
            if k.upper() not in removed and not k.upper().startswith("GTEST_")}


def invoke(command, log, *, cwd, environment, timeout, attached_console=False):
    result = {"command": command, "workingDirectory": str(cwd), "log": str(log), "status": "failed"}
    started = time.monotonic()
    with log.open("wb") as stream:
        try:
            proc = subprocess.run(command, cwd=cwd, env=environment, stdin=subprocess.DEVNULL, stdout=stream,
                                  stderr=subprocess.STDOUT, timeout=timeout,
                                  creationflags=0 if attached_console else getattr(subprocess, "CREATE_NO_WINDOW", 0))
            result.update(exitCode=proc.returncode, status="passed" if proc.returncode == 0 else "failed")
        except (OSError, subprocess.TimeoutExpired) as error:
            result["reason"] = str(error)
    result["elapsedSeconds"] = time.monotonic() - started
    return result


def read_validation_manifest(value):
    path = value.resolve(strict=True)
    if path.is_dir():
        path = path / "VkLayer_khronos_validation.json"
    manifest = json.loads(path.read_bytes())["layer"]
    if path.name != "VkLayer_khronos_validation.json" or manifest["name"] != "VK_LAYER_KHRONOS_validation":
        raise ValueError(f"Expected the Khronos validation layer manifest, got {path}")
    binary = path.parent / manifest["library_path"]
    record = {"manifest": fingerprint(path), "apiVersion": manifest.get("api_version"),
              "libraryPath": manifest["library_path"]}
    if binary.is_file():
        record["library"] = fingerprint(binary.resolve())
    return path, record


def probe_renderer(exe, scene, output, environment, validated, execute):
    sequence = output / "startup.sequence.json"
    write_json(sequence, {"schemaVersion": 1, "frames": 3, "sampleFrames": [3]})
    image = output / "startup.png"
    command = [str(exe), "--model", str(scene), "--hidden", "--no-ui",
               "--validation" if validated else "--no-validation", "--width", "160", "--height", "120",
               "--render-technique", "deferred-raster", "--display-mode", "lit", "--msaa", "1",
               "--no-bloom", "--no-taa", "--fixed-dt", str(1 / 60), "--ddgi", "--ray-shadows", "raster",
               "--screenshot-viewport", "--capture-sequence", str(sequence), "--screenshot", str(image)]
    result = execute(command, output / "startup.log", cwd=exe.parent, environment=environment)
    if result["status"] != "passed":
        raise RuntimeError(f"Renderer startup capture failed. See {result['log']}")
    log = Path(result["log"]).read_text(encoding="utf-8", errors="replace")
    if ERROR_PATTERN.search(log):
        raise RuntimeError(f"Renderer startup reported a validation or runtime error. See {result['log']}")
    try:
        if validated:
            if 'Inserted device layer "VK_LAYER_KHRONOS_validation"' not in log:
                raise ValueError("The loader did not confirm Khronos device validation")
            result["synchronizationValidationInstances"] = require_sync_validation(log)
        else:
            require_no_validation_layer(log)
    except ValueError as error:
        raise RuntimeError(f"{error}. See {result['log']}") from error
    path = image.with_suffix(".telemetry.json")
    telemetry = read_capture_telemetry(path)
    if telemetry.get("validationEnabled") is not validated:
        raise ValueError(f"{path}: the startup capture did not confirm the requested validation state")
    capture = validate_png_capture(image, telemetry, source="viewport")
    result.update(telemetry=str(path), build=telemetry["build"], ddgi=telemetry["ddgi"], capture=capture)
    return result, telemetry


def match_renderer_device(inventory, state, intended_device, *, require_uuid=False):
    match = match_capture_device(inventory, state, intended_device=intended_device)
    if require_uuid and "deviceUUID" not in match["matchedBy"]:
        raise ValueError("The pinned Vulkan device must be confirmed by a capture UUID")
    return match


def match_all_captures(paths, inventory, device, validated, build, *, require_uuid=False):
    if not paths:
        raise ValueError("The lane produced no device-verifiable capture telemetry")
    for file in paths:
        path = Path(file)
        state = json.loads(path.read_bytes())
        try:
            match_renderer_device(inventory, state, device, require_uuid=require_uuid)
            if state["validationEnabled"] is not validated or state["build"] != build:
                raise ValueError("capture validation mode or renderer build changed")
        except (KeyError, ValueError) as error:
            raise ValueError(f"{path}: {error}") from error
    return len(paths)


def receipt(result, hardware, index, validate, build, *, require_uuid=False):
    result["status"] = result.get("status", "passed") if result["passed"] else "failed"
    try:
        result["matchedCaptures"] = match_all_captures(result["captures"], hardware, index, validate, build,
                                                       require_uuid=require_uuid)
    except (KeyError, OSError, ValueError) as error:
        result.update(status="failed", passed=False, captureVerificationFailure=str(error))
    return result


def matrix_status(mode, phases, failure):
    if failure or phases["failed"]:
        return "failed"
    if mode == "timing" and phases["unsupported"]:
        return "unsupported"
    if phases["partial"] or phases["unsupported"] or phases["untested"]:
        return "partial"
    return "passed"


def production_spirv(exe, output, validator, execute, environment):
    shaders = exe.parent / "spv_shaders"
    required = ("ddgi_update.comp.spv", "ddgi_trace.comp.spv", "ddgi_debug.vert.spv", "ddgi_debug.frag.spv")
    output.mkdir()
    cases = []
    for name in required:
        path = shaders / name
        if not path.is_file():
            cases.append({"name": name, "status": "failed", "reason": f"Missing production shader {path}"})
            continue
        command = [validator, "--target-env", "vulkan1.4", str(path)]
        result = execute(command, output / f"{name}.log", cwd=exe.parent, environment=environment)
        cases.append({**result, "name": name, "shader": fingerprint(path)})
    return {"status": "passed" if all(case["status"] == "passed" for case in cases) else "failed", "cases": cases}


def resolve_executable(build, configuration):
    name = "VulkanSceneRenderer.exe" if os.name == "nt" else "VulkanSceneRenderer"
    for folder in (build / configuration, build):
        if (folder / name).is_file():
            return folder / name
    raise FileNotFoundError(f"Build {name} under {build} or pass --exe")


def run_matrix(args):
    output = args.output.resolve()
    output.mkdir(parents=True)
    report_file = output / "matrix.json"
    report = {"schema": "container.ddgi-device-matrix", "version": 1, "startedUtc": now(),
              "host": platform.platform(), "mode": args.mode, "status": "running", "phases": {}, "inputFiles": []}
    write_json(report_file, report)
    environment = environment_for_run()
    input_files = {}

    def track_inputs(paths):
        for path in paths:
            if path not in input_files:
                input_files[path] = fingerprint(path)
                report["inputFiles"].append(input_files[path])

    def track_model(scene):
        # Snapshot the model before reading its dependency list.
        track_inputs((scene,))
        track_inputs(dependencies(scene))

    def execute(command, log, *, cwd, environment):
        return invoke(command, log, cwd=cwd, environment=environment, timeout=args.timeout)

    def phase(name, work):
        print(f"Running {name}", flush=True)
        started = time.monotonic()
        try:
            result = work()
        except (AssertionError, KeyError, OSError, RuntimeError, ValueError) as error:
            result = {"status": "failed", "reason": str(error)}
        result["elapsedSeconds"] = time.monotonic() - started
        report["phases"][name] = result
        write_json(report_file, report)
        return result

    def run():
        build = args.build_dir.resolve(strict=True)
        exe = args.exe.resolve(strict=True) if args.exe else resolve_executable(build, args.configuration)
        scene = args.scene.resolve(strict=True)
        track_inputs((exe,))
        track_model(scene)
        inputs = sorted((exe.parent / "spv_shaders").rglob("*.spv"))
        scripts = Path(__file__).resolve().parent
        inputs.extend(sorted(scripts.glob("device_matrix_*.py")))
        inputs.extend(scripts / name for name in ("run_runtime.py", "run_glass.py", "run_performance.py"))
        inputs.extend((Path(__file__).resolve(), REPO / "tests/validation/ddgi_queue_runtime_regression.py"))
        track_inputs(inputs)
        report.update(configuration=args.configuration, buildDirectory=str(build),
                      deviceEnvironment={key: environment[key] for key in DEVICE_OVERRIDES if key in environment})

        def registered_phase(names, inventory, folder, test_environment, **kwargs):
            track_inputs(registered_shader_inputs(names, inventory, build))
            result = run_registered_tests(names, inventory, build, output / folder, execute, fingerprint,
                                          test_environment, **kwargs)
            for test in result.get("tests", []):
                for shader in test.get("shaderInputs", []):
                    if input_files.get(Path(shader["path"])) != shader:
                        reason = f"{test['name']}: shader input differs from the matrix fingerprint: {shader['path']}"
                        result.update(status="failed", inputVerificationFailure=reason)
                        return result
            return result

        if args.mode != "timing":
            log = output / "ctest-inventory.json"
            inventory_run = execute([args.ctest, "--test-dir", str(build), "-C", args.configuration,
                                     "--show-only=json-v1"], log, cwd=build, environment=environment)
            report["ctestInventory"] = inventory_run
            if inventory_run["status"] != "passed":
                raise RuntimeError(f"Failed to read registered CTest commands. See {log}")
            inventory = {row["name"]: row for row in json.loads(log.read_bytes())["tests"]}
            phase("cpu-contracts", lambda: registered_phase(CPU_TESTS, inventory, "cpu", environment))
            phase("contract-spirv", lambda: registered_phase(SPIRV_TESTS, inventory, "contract-spirv", environment))
            phase("production-spirv", lambda: production_spirv(
                exe, output / "production-spirv", args.spirv_val, execute, environment))
        if args.mode == "cpu":
            return

        raw = output / "vulkaninfo.txt"
        # On Windows, vulkaninfo can stall at shutdown when launched without a
        # console, even when all of its output has been redirected to a file.
        report["vulkaninfo"] = invoke([args.vulkaninfo, "--text", "--show-formats"], raw, cwd=output,
                                      environment=environment, timeout=args.timeout, attached_console=True)
        if report["vulkaninfo"]["status"] != "passed":
            raise RuntimeError(f"vulkaninfo failed. See {raw}")
        report["vulkaninfo"]["rawOutput"] = fingerprint(raw)
        hardware = parse_vulkaninfo(raw.read_bytes().decode("utf-8", errors="replace"))
        write_json(output / "vulkan-inventory.json", hardware)
        report["hardwareInventory"] = str(output / "vulkan-inventory.json")
        intended_device = args.select_device if args.select_device is not None else args.device
        if intended_device is not None:
            requested_adapter = select_device(hardware, intended_device)
        renderer_env = environment.copy()
        pinned_uuid = None
        if args.select_device is not None:
            pinned_uuid = requested_adapter["identity"].get("deviceUUID")
            if pinned_uuid is None:
                raise ValueError(f"Intended adapter {intended_device!r} has no usable Vulkan device UUID")
            if select_device(hardware, pinned_uuid)["index"] != requested_adapter["index"]:
                raise ValueError("The intended adapter's Vulkan device UUID identifies a different adapter")
            renderer_env[DEVICE_UUID_ENV] = pinned_uuid
            report["deviceEnvironment"][DEVICE_UUID_ENV] = pinned_uuid
            report["deviceSelection"] = {"selector": intended_device, "uuid": pinned_uuid,
                                         "deviceIndex": requested_adapter["index"]}

        validated = args.mode != "timing"
        if validated:
            manifest, report["validationLayer"] = read_validation_manifest(args.validation_layer)
            write_validation_settings(output)
            validation_env = validation_environment(renderer_env, layer_dir=manifest.parent, settings_dir=output)
            validation_env.update(CONTAINER_RUN_GPU_DDGI="1", CONTAINER_RUN_GPU_RAY_QUERY="1")
        startup_env = validation_env if validated else timing_environment(renderer_env)
        startup, telemetry = probe_renderer(exe, scene, output, startup_env, validated, execute)
        report["startup"] = startup
        device = match_renderer_device(hardware, telemetry, intended_device,
                                       require_uuid=pinned_uuid is not None)
        index = device["deviceIndex"]
        report["device"] = device
        report["otherEnumeratedAdapters"] = [
            {"index": row["index"], "identity": row["identity"], "status": "untested"}
            for row in hardware["devices"] if row["index"] != index
        ]
        seen = {row["identity"]["vendorId"] for row in hardware["devices"]}
        report["vendorsNotEnumerated"] = [name for id_, name in VENDOR_IDS.items() if id_ not in seen]
        app = {key: telemetry[key] for key in IDENTITY_FIELDS}
        if "deviceUUID" in device["matchedBy"]:
            app["deviceUuid"] = device["deviceIdentity"]["deviceUUID"]
        build_id = telemetry["build"]
        write_json(report_file, report)

        if validated:
            if len(hardware["devices"]) == 1 or pinned_uuid is not None:
                phase("gpu-contracts", lambda: registered_phase(
                    GPU_TESTS, inventory, "gpu", validation_env,
                    allow_skips=True, verify_validation=True, expected_device_uuid=pinned_uuid))
            else:
                phase("gpu-contracts", lambda: {"status": "untested", "reason":
                      "Multiple adapters are visible without a verified pin. Use --select-device or expose one Vulkan device."})

            def correctness():
                track_model(CORNELL.resolve(strict=True))
                dest = output / "correctness"
                result = run_correctness(exe, dest, build_id["revision"], manifest,
                                         timeout=args.timeout, environment=validation_env)
                result["fixtures"] = [fingerprint(path) for path in sorted(dest.rglob("*"))
                                      if path.is_file() and path.suffix.lower() in DATA_SUFFIXES]
                return receipt(result, hardware, index, True, build_id, require_uuid=pinned_uuid is not None)

            phase("native-correctness", correctness)

        if args.mode in {"all", "timing"}:
            gi = telemetry["ddgi"]
            if not isinstance(gi, dict) or any(type(gi.get(key)) is not bool for key in ("supported", "active")):
                raise ValueError("Startup telemetry has no valid DDGI support or activity state")
            if not gi["active"]:
                reason = check_fallback(telemetry, forced_off=False)
                phase("release-timing", lambda: {"status": "unsupported", "startupDdgi": gi,
                                                "reason": reason})
            else:
                if not gi["supported"]:
                    raise ValueError("Startup telemetry reported active DDGI without device support")
                def timing():
                    config = Config(warmup=args.warmup, samples=args.samples, repeats=args.repeats,
                                    width=args.width, height=args.height)
                    result = run_timing(exe, scene, output / "timing", renderer_env, app,
                                        timeout=args.timeout, config=config)
                    return receipt(result, hardware, index, False, build_id, require_uuid=pinned_uuid is not None)

                phase("release-timing", timing)

    completed = False
    try:
        run()
        for path, before in input_files.items():
            if fingerprint(path) != before:
                raise ValueError(f"Matrix input changed while collecting evidence: {path}")
        completed = True
    except (AssertionError, KeyError, OSError, RuntimeError, TypeError, ValueError) as error:
        report["failure"] = str(error) or type(error).__name__
    except KeyboardInterrupt:
        report["failure"] = "Interrupted before completing the requested phases"
        raise
    finally:
        if not completed:
            report.setdefault("failure", "The matrix stopped before verifying all requested phases")
        statuses = Counter(phase["status"] for phase in report["phases"].values())
        report.update(finishedUtc=now(), phaseCounts=dict(statuses),
                      status=matrix_status(args.mode, statuses, report.get("failure")))
        write_json(report_file, report)
    print(f"{report['status'].upper()}: {report_file}", flush=True)
    if report.get("failure"):
        print(report["failure"], file=sys.stderr)
    return {"failed": 1, "unsupported": 2}.get(report["status"], 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--exe", type=Path, help="renderer path, if staged outside the build directory")
    parser.add_argument("--output", type=Path, required=True, help="new directory for all evidence")
    parser.add_argument("--configuration", default="Release")
    parser.add_argument("--mode", choices=("all", "cpu", "correctness", "timing"), default="all")
    adapter = parser.add_mutually_exclusive_group()
    adapter.add_argument("--device", help="assert the observed vulkaninfo index, full device UUID or exact device name")
    adapter.add_argument("--select-device", help="pin a vulkaninfo index, full device UUID or exact device name")
    parser.add_argument("--validation-layer", type=Path, help="path to VkLayer_khronos_validation.json or its directory")
    parser.add_argument("--scene", type=Path, default=CORNELL)
    parser.add_argument("--ctest", default=shutil.which("ctest") or "ctest")
    parser.add_argument("--spirv-val", default=shutil.which("spirv-val") or "spirv-val")
    parser.add_argument("--vulkaninfo", default=shutil.which("vulkaninfo") or "vulkaninfo")
    parser.add_argument("--timeout", type=float, default=300, help="maximum seconds for one process")
    parser.add_argument("--warmup", type=int, default=120)
    parser.add_argument("--samples", type=int, default=90)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--height", type=int, default=768)
    args = parser.parse_args()
    if args.mode in {"all", "correctness"} and args.validation_layer is None:
        parser.error("--validation-layer is required for synchronization-validated correctness")
    if args.device is not None and args.device.isdecimal():
        args.device = int(args.device)
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be positive and finite")
    if args.mode in {"all", "timing"}:
        try:
            validate_config(Config(warmup=args.warmup, samples=args.samples, repeats=args.repeats,
                                   width=args.width, height=args.height))
        except AssertionError as error:
            parser.error(str(error))
    try:
        return run_matrix(args)
    except OSError as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    sys.exit(main())
