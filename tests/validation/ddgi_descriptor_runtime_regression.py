#!/usr/bin/env python3
"""Check the DDGI raster descriptor boundary with an opt-in Vulkan Profiles override."""

import argparse
import math
from pathlib import Path
import subprocess
import sys

from msaa_attachment_capabilities_runtime_regression import (
    PROFILES, VALIDATION, layer_environment, layer_files, sha, verify_layers,
)


REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tests/visual-regression/ddgi"))

import device_matrix_correctness as correctness
from device_matrix_capabilities import match_capture_device, parse_vulkaninfo
from device_matrix_validation import clean_validation_environment, require_sync_validation, write_validation_settings


MIN_RESOURCES = 4143
IDENTITY_FIELDS = ("gpu", "vendorId", "deviceId", "vulkanApiVersion", "driverVersion")


def profile_environment(output, limit, validation, profiles, profile_name):
    configured = layer_environment(output, {"limits": {"maxPerStageResources": limit}}, validation, profiles,
                                   profile_name=profile_name, property_structure="VkPhysicalDeviceProperties")
    environment = clean_validation_environment(configured)
    for key in ("VK_INSTANCE_LAYERS", "VK_LAYER_SETTINGS_PATH", "VK_LOADER_DEBUG"):
        environment[key] = configured[key]
    environment.pop("VK_ADD_LAYER_PATH", None)
    environment["CONTAINER_DDGI_ASYNC_QUEUE"] = "serialized"
    settings_path = output / "vk_layer_settings.txt"
    profile_lines = [line for line in settings_path.read_text(encoding="utf-8").splitlines()
                     if line.startswith("khronos_profiles.")]
    with write_validation_settings(output).open("a", encoding="ascii", newline="\n") as settings:
        settings.write("\n".join(profile_lines) + "\n")
    return environment


def query_profile(vulkaninfo, environment, output, timeout):
    command = [vulkaninfo, "--text"]
    completed = subprocess.run(command, cwd=output, env=environment, timeout=timeout, capture_output=True)
    log = output / "vulkaninfo.txt"
    log.write_bytes(completed.stdout + b"\n" + completed.stderr)
    correctness.require(completed.returncode == 0, f"vulkaninfo failed with exit code {completed.returncode}. See {log}")
    return parse_vulkaninfo(completed.stdout.decode("utf-8-sig", errors="replace")), str(log)


def check_case(state, inventory, limit):
    # Properties emulation can hide UUIDs in vulkaninfo. Require the remaining
    # Vulkan identity to match exactly and uniquely instead of guessing an ordinal.
    capture_identity = {key: state[key] for key in IDENTITY_FIELDS}
    device = match_capture_device(inventory, capture_identity)
    selected = next(row for row in inventory["devices"] if row["index"] == device["deviceIndex"])
    correctness.require(selected["limits"].get("maxPerStageResources") == limit
                        and selected["features"].get("rayQuery") is True,
                        "The selected adapter did not report the expected profile limit and ray query feature")
    gi = state["ddgi"]
    correctness.check_route(gi, "serialized")
    correctness.require(state["rayShadows"]["supported"], "The profile unexpectedly removed renderer ray query support")
    if limit < MIN_RESOURCES:
        reason = correctness.check_fallback(state, forced_off=False)
        expected = (f"DDGI unavailable: raster read layout requires maxPerStageResources >= {MIN_RESOURCES} "
                    f"(device reports {limit})")
        correctness.require(reason == expected, f"Expected {expected!r}, got {reason!r}")
    else:
        correctness.require(gi["supported"] and gi["active"] and gi["updatedProbes"] > 0 and gi["tracedRays"] > 0,
                            "The exact required resource limit did not permit DDGI updates")
    return {"device": device, "maxPerStageResources": limit, "diagnostic": gi["status"], "tracedRays": gi["tracedRays"]}


def run(args):
    renderer = args.renderer.resolve(strict=True)
    validation = args.validation_layer.resolve(strict=True)
    profiles = args.profiles_layer.resolve(strict=True)
    validation_library, validation_identity = layer_files(validation, VALIDATION)
    profiles_library, profiles_identity = layer_files(profiles, PROFILES)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    scene = correctness.CORNELL
    model = correctness.read_json(scene)
    model_files = [scene, *(scene.parent / row["uri"] for row in model["buffers"] if not row["uri"].startswith("data:"))]
    inputs = [renderer, *model_files]
    source_hashes = {str(path): sha(path) for path in inputs}
    report = {"schema": "container.ddgi-descriptor-boundary", "version": 1, "passed": False,
              "scope": "vulkan-profiles-simulation", "revision": args.revision, "cases": [], "captures": [],
              "captureSha256": {}, "sourceHashes": source_hashes, "validationLayer": validation_identity,
              "profilesLayer": profiles_identity, "runtimeShaderSha256": correctness.run_glass.runtime_shader_hashes(renderer)}
    capture_devices = []
    try:
        for limit in (MIN_RESOURCES - 1, MIN_RESOURCES):
            case_output = output / str(limit)
            case_output.mkdir()
            profile_name = f"VP_CONTAINER_DDGI_RESOURCES_{limit}"
            environment = profile_environment(case_output, limit, validation, profiles, profile_name)
            inventory, inventory_log = query_profile(args.vulkaninfo, environment, case_output, args.timeout)

            def check_layers(log):
                require_sync_validation(log)
                verify_layers(log, validation_library, profiles_library, profile_name=profile_name)
                correctness.require("Ray queries: enabled" in log, "The profile unexpectedly disabled ray queries")

            for technique in correctness.queues.TECHNIQUES:
                case = correctness.runtime.Case(f"descriptor-{limit}-{technique}", technique,
                    ("--ray-shadows", "hard", "--ddgi-async", *correctness.FALLBACK_SKY),
                    frame_count=4, kind="unsupported" if limit < MIN_RESOURCES else "static")
                item, state = correctness.runtime_case(case, renderer, case_output, environment, args.timeout,
                                                        args.revision, report, check_layers)
                item["profile"] = profile_name
                item["deviceInventory"] = inventory_log
                try:
                    item.update(check_case(state, inventory, limit))
                except (AssertionError, KeyError, ValueError) as error:
                    item.update(passed=False, failure=str(error))
                    raise
                capture_devices.append({key: state[key] for key in IDENTITY_FIELDS + ("deviceUuid",) if key in state})
        correctness.require(all(device == capture_devices[0] for device in capture_devices),
                            "The selected physical adapter changed between descriptor cases")
        correctness.require(source_hashes == {str(path): sha(path) for path in inputs},
                            "The executable or fixture changed during the paired proof")
        report["passed"] = True
    except (OSError, ValueError, AssertionError, RuntimeError, subprocess.SubprocessError) as error:
        report["failure"] = str(error)
        raise
    finally:
        correctness.runtime.write_json(output / "results.json", report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True, help="Existing Release renderer with staged shaders")
    parser.add_argument("--revision", required=True, help="Expected build revision recorded by the renderer")
    parser.add_argument("--validation-layer", type=Path, required=True, help="Directory containing Khronos validation")
    parser.add_argument("--profiles-layer", type=Path, required=True, help="Directory containing Khronos Profiles")
    parser.add_argument("--vulkaninfo", default="vulkaninfo", help="Vulkan SDK utility, defaulting to PATH")
    parser.add_argument("--output", type=Path, required=True, help="Fresh evidence directory")
    parser.add_argument("--timeout", type=float, default=180, help="Timeout in seconds for each subprocess")
    args = parser.parse_args()
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be finite and positive")
    run(args)
    print(args.output.resolve() / "results.json")


if __name__ == "__main__":
    main()
