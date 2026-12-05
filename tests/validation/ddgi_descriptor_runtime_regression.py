#!/usr/bin/env python3
"""Check DDGI raster descriptor limits, automatic queue routing and Forward reflections."""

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
FORWARD_REFLECTION_RESOURCES = MIN_RESOURCES + 4
FORWARD_REFLECTION_NO_DDGI_RESOURCES = FORWARD_REFLECTION_RESOURCES - 5
IDENTITY_FIELDS = ("gpu", "vendorId", "deviceId", "vulkanApiVersion", "driverVersion")


def profile_environment(output, limit, validation, profiles, profile_name):
    overrides = {} if limit is None else {"limits": {"maxPerStageResources": limit}}
    configured = layer_environment(output, overrides, validation, profiles,
                                   profile_name=profile_name, property_structure="VkPhysicalDeviceProperties")
    environment = clean_validation_environment(configured)
    for key in ("VK_INSTANCE_LAYERS", "VK_LAYER_SETTINGS_PATH", "VK_LOADER_DEBUG"):
        environment[key] = configured[key]
    environment.pop("VK_ADD_LAYER_PATH", None)
    settings_path = output / "vk_layer_settings.txt"
    profile_lines = [line for line in settings_path.read_text(encoding="utf-8").splitlines()
                     if line.startswith("khronos_profiles.")]
    with write_validation_settings(output).open("a", encoding="ascii", newline="\n") as settings:
        settings.write("\n".join(profile_lines) + "\n")
    return environment


def query_inventory(vulkaninfo, environment, output, timeout):
    command = [vulkaninfo, "--text"]
    completed = subprocess.run(command, cwd=output, env=environment, timeout=timeout, capture_output=True)
    log = output / "vulkaninfo.txt"
    log.write_bytes(completed.stdout + b"\n" + completed.stderr)
    correctness.require(completed.returncode == 0, f"vulkaninfo failed with exit code {completed.returncode}. See {log}")
    return parse_vulkaninfo(completed.stdout.decode("utf-8-sig", errors="replace")), str(log)


def physical_device(inventory, match):
    return next(row for row in inventory["devices"] if row["index"] == match["deviceIndex"])


def auto_queue_inventory(state, profiled, stock_inventory):
    identity = {key: state[key] for key in IDENTITY_FIELDS + ("deviceUuid",) if key in state}
    device = match_capture_device(stock_inventory, identity)
    physical = physical_device(stock_inventory, device)
    fields = ("index", "queueCount", "queueFlags", "presentSupport")
    families = [{key: row[key] for key in fields} for row in physical["queueFamilies"]]
    profiled_families = [{key: row[key] for key in fields} for row in profiled["queueFamilies"]]
    timeline = physical["features"].get("timelineSemaphore")
    correctness.require(families == profiled_families and type(timeline) is bool
                        and timeline == profiled["features"].get("timelineSemaphore")
                        and physical["features"].get("rayQuery") is True,
                        "Profiles changed the queue inventory, timeline support, or ray query feature")
    correctness.require(families and [row["index"] for row in families] == list(range(len(families)))
                        and all(type(row["presentSupport"]) is bool for row in families),
                        "Expected a complete queue and presentation inventory for the selected physical device")
    gi = state["ddgi"]
    graphics = gi["graphicsQueueFamily"]
    render_flags = {"QUEUE_GRAPHICS_BIT", "QUEUE_COMPUTE_BIT"}
    correctness.require(0 <= graphics < len(families) and render_flags <= set(families[graphics]["queueFlags"]),
                        "The selected graphics family is absent or incompatible in the physical queue inventory")
    present = graphics if families[graphics]["presentSupport"] else next(
        (family["index"] for family in families if family["presentSupport"]), None)
    correctness.require(present is not None, "The window capture needs a presentation queue")
    # A compute-only family used for presentation must have another queue.
    dedicated = [family["index"] for family in families
                 if render_flags.intersection(family["queueFlags"]) == {"QUEUE_COMPUTE_BIT"}
                 and family["queueCount"] > int(family["index"] == present)]
    route, family = "serialized", None
    if timeline and dedicated:
        route, family = "dedicated", dedicated[0]
    elif timeline and families[graphics]["queueCount"] >= 2:
        route, family = "same-family", graphics
    return {"device": device, "physicalQueueFamilies": families, "timelineSemaphore": timeline,
            "presentFamily": present, "dedicatedQueueFamilies": dedicated,
            "expectedSupportedRoute": route, "expectedSupportedFamily": family}


def check_case(state, inventory, limit, *, stock_inventory=None):
    # Properties emulation can hide UUIDs in vulkaninfo. Require the remaining
    # Vulkan identity to match exactly and uniquely instead of guessing an ordinal.
    capture_identity = {key: state[key] for key in IDENTITY_FIELDS}
    device = match_capture_device(inventory, capture_identity)
    selected = physical_device(inventory, device)
    correctness.require(selected["limits"].get("maxPerStageResources") == limit
                        and selected["features"].get("rayQuery") is True,
                        "The selected adapter did not report the expected profile limit and ray query feature")
    gi = state["ddgi"]
    correctness.require(state["rayShadows"]["supported"], "The profile unexpectedly removed renderer ray query support")
    if limit < MIN_RESOURCES:
        reason = correctness.check_fallback(state, forced_off=False)
        expected = (f"DDGI unavailable: raster read layout requires maxPerStageResources >= {MIN_RESOURCES} "
                    f"(device reports {limit})")
        correctness.require(reason == expected, f"Expected {expected!r}, got {reason!r}")
    else:
        correctness.require(gi["supported"] and gi["active"] and gi["updatedProbes"] > 0 and gi["tracedRays"] > 0,
                            "The exact required resource limit did not permit DDGI updates")
    result = {"device": device, "maxPerStageResources": limit,
              "diagnostic": gi["status"], "tracedRays": gi["tracedRays"]}
    if stock_inventory is None:
        correctness.check_route(gi, "serialized")
        return result

    capability = auto_queue_inventory(state, selected, stock_inventory)
    expected_route = capability["expectedSupportedRoute"] if limit >= MIN_RESOURCES else "serialized"
    expected_family = capability["expectedSupportedFamily"] if limit >= MIN_RESOURCES else None
    correctness.require(gi["queueRoute"] == expected_route and gi.get("asyncQueueFamily") == expected_family,
                        f"Descriptor limit {limit}: expected {expected_route} queue family {expected_family}, "
                        f"got {gi['queueRoute']} family {gi.get('asyncQueueFamily')}")
    route = correctness.check_route(gi, "auto")
    if limit < MIN_RESOURCES:
        correctness.require(gi.get("asyncGpuMs") is None, "Unavailable DDGI recorded asynchronous GPU timing")
    return {**result, "autoQueueInventory": capability, "queue": route}


def check_reflections(state, limit, technique):
    minimum = (FORWARD_REFLECTION_RESOURCES if limit >= MIN_RESOURCES
               else FORWARD_REFLECTION_NO_DDGI_RESOURCES)
    active = technique != "forward-raster" or limit >= minimum
    reason = "" if active else f"Forward screen reflections require maxPerStageResources >= {minimum} (device reports {limit})"
    reflections = state["screenReflections"]
    correctness.require(reflections["mode"] == 2 and reflections["active"] is active and
                        (reflections["recordedSamples"] > 0) is active and reflections["unavailableReason"] == reason,
                        f"Expected {technique} SSR High active={active} with reason {reason!r}: {reflections}")
    return reflections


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

    def run_cases(limit, context, *, stock_inventory=None, techniques=correctness.queues.TECHNIQUES, reflections=False):
        case_output, profile_name, environment, inventory, inventory_log = context
        automatic = stock_inventory is not None
        preference = "auto" if automatic else "serialized"
        environment = dict(environment, CONTAINER_DDGI_ASYNC_QUEUE=preference)
        unavailable = limit < MIN_RESOURCES

        def check_layers(log):
            require_sync_validation(log)
            verify_layers(log, validation_library, profiles_library, profile_name=profile_name)
            correctness.require("Ray queries: enabled" in log, "The profile unexpectedly disabled ray queries")

        for technique in techniques:
            name = f"descriptor-{limit}-auto-{technique}" if automatic else f"descriptor-{limit}-{technique}"
            extra = ("--ray-shadows", "hard", "--ddgi-async", *correctness.FALLBACK_SKY)
            if reflections:
                name += "-ssr"
                extra += ("--screen-reflections", "high", "--no-screen-reflections-history")
            case = correctness.runtime.Case(name, technique, extra,
                frame_count=16 if automatic and not unavailable else 4,
                kind="unsupported" if unavailable else "static")
            frame_check = (correctness.check_available_probe if automatic and not unavailable
                           else correctness.runtime.check_frames)
            item, state = correctness.runtime_case(case, renderer, case_output, environment, args.timeout,
                                                    args.revision, report, check_layers, frame_check=frame_check)
            item["profile"] = profile_name
            item["deviceInventory"] = inventory_log
            try:
                item.update(check_case(state, inventory, limit, stock_inventory=stock_inventory))
                if reflections:
                    item["screenReflections"] = check_reflections(state, limit, technique)
            except (AssertionError, KeyError, ValueError) as error:
                item.update(passed=False, failure=str(error))
                raise
            capture_devices.append({key: state[key] for key in IDENTITY_FIELDS + ("deviceUuid",) if key in state})

    try:
        contexts = {}

        def context_for(limit):
            if limit not in contexts:
                case_output = output / str(limit)
                case_output.mkdir()
                profile_name = f"VP_CONTAINER_DDGI_RESOURCES_{limit}"
                environment = profile_environment(case_output, limit, validation, profiles, profile_name)
                inventory, inventory_log = query_inventory(args.vulkaninfo, environment, case_output, args.timeout)
                contexts[limit] = (case_output, profile_name, environment, inventory, inventory_log)
            return contexts[limit]

        if not args.verify_forward_reflections or args.verify_auto_queue:
            for limit in (MIN_RESOURCES - 1, MIN_RESOURCES):
                run_cases(limit, context_for(limit))
        if args.verify_forward_reflections:
            for limit in (FORWARD_REFLECTION_RESOURCES - 1, FORWARD_REFLECTION_RESOURCES,
                          FORWARD_REFLECTION_NO_DDGI_RESOURCES, FORWARD_REFLECTION_NO_DDGI_RESOURCES - 1):
                techniques = correctness.queues.TECHNIQUES if limit == FORWARD_REFLECTION_RESOURCES - 1 else ("forward-raster",)
                run_cases(limit, context_for(limit), techniques=techniques, reflections=True)
        if args.verify_auto_queue:
            native_output = output / "physical-device"
            native_output.mkdir()
            environment = profile_environment(native_output, None, validation, profiles, None)
            stock, inventory_log = query_inventory(args.vulkaninfo, environment, native_output, args.timeout)
            verify_layers(Path(inventory_log).read_text(encoding="utf-8-sig", errors="replace"),
                          validation_library, None)
            report["autoQueuePhysicalInventory"] = inventory_log
            for limit in (MIN_RESOURCES, MIN_RESOURCES - 1):
                run_cases(limit, contexts[limit], stock_inventory=stock)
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
    parser.add_argument("--verify-auto-queue", action="store_true",
                        help="Also exercise automatic DDGI routing against the physical device queue inventory")
    parser.add_argument("--verify-forward-reflections", action="store_true",
                        help="Exercise the Forward SSR resource boundary with and without the DDGI read layout")
    args = parser.parse_args()
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be finite and positive")
    run(args)
    print(args.output.resolve() / "results.json")


if __name__ == "__main__":
    main()
