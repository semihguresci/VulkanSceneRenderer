"""Verify application pipeline-cache reuse across fresh native Vulkan processes."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import tempfile
import time

from native_vulkan_ray_tracing_runtime_regression import (
    NATIVE, SAMPLES, capture, check_geometry, fixture, require, shader_hashes,
)


OPT_IN = "CONTAINER_RUN_GPU_NATIVE_RAY_CACHE"


def run_capture(renderer, model, output, cache_dir, name, expected_load, environment, report, *, cache_args=()):
    extra_args = ["--native-ray-cache-dir", str(cache_dir), *cache_args]
    started = time.perf_counter()
    image, = capture(renderer, model, output, name, [(4, NATIVE, SAMPLES)], [], environment,
                     report, query_disabled=True, extra_args=extra_args)
    duration_ms = (time.perf_counter() - started) * 1000
    run = report["runs"][-1]
    telemetry = json.loads((output / f"{name}.telemetry.json").read_bytes())
    diagnostics = telemetry["referencePath"]["nativePipelineCache"]
    run["captureWallMs"] = round(duration_ms, 3)
    run["device"] = {key: telemetry.get(key) for key in (
        "gpu", "deviceId", "deviceUuid", "driverVersion", "vulkanApiVersion",
    )}
    run["nativePipelineCache"] = diagnostics
    require(diagnostics == run["captures"][0]["referencePath"]["nativePipelineCache"],
            f"Telemetry and capture cache diagnostics differ in {name}")
    require(diagnostics["load"] == expected_load,
            f"Expected cache load status {expected_load} in {name}: {diagnostics}")
    loaded = expected_load == "loaded"
    require(diagnostics["cacheLoaded"] is loaded and diagnostics["driverRejected"] is False,
            f"Unexpected effective cache state in {name}: {diagnostics}")
    require((diagnostics["inputBytes"] > 0) == loaded,
            f"Unexpected seed byte count in {name}: {diagnostics}")
    require(math.isfinite(diagnostics["creationMs"]) and diagnostics["creationMs"] >= 0,
            f"Invalid pipeline creation duration in {name}: {diagnostics}")
    if expected_load == "disabled":
        require(diagnostics["write"] == "not-written" and diagnostics["outputBytes"] == 0,
                f"Disabled cache was used for output in {name}: {diagnostics}")
    else:
        writes = ("stored", "unchanged", "preserved") if loaded else ("stored",)
        require(diagnostics["write"] in writes and diagnostics["outputBytes"] > 0,
                f"Expected published or reusable cache data in {name}: {diagnostics}")
    check_geometry(image)
    return image


def read_cache(cache_dir, run):
    matches = list(cache_dir.glob("*.bin"))
    require(len(matches) == 1, f"Expected a single device cache in {cache_dir}: {matches}")
    cache = matches[0]
    data = cache.read_bytes()
    require(len(data) >= 32, f"Invalid cache size in {run['name']}")
    diagnostics = run["nativePipelineCache"]
    if diagnostics["write"] == "stored":
        require(len(data) >= diagnostics["outputBytes"], f"Cache omitted pipeline data in {run['name']}")
    run["cacheFile"] = {
        "name": cache.name,
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    return cache, data


def compare_captures(captures, report):
    import numpy as np

    cold = captures[0]
    first = report["runs"][0]
    for image, run in zip(captures, report["runs"], strict=True):
        require(first["device"] == run["device"], f"Vulkan device or driver changed in {run['name']}")
        require(first["captures"][0]["camera"] == run["captures"][0]["camera"],
                f"Camera changed in {run['name']}")
        require(cold.shape == image.shape and np.array_equal(cold, image),
                f"Decoded scene-linear pixels differ in {run['name']}")
        run["decodedSceneLinearSha256"] = hashlib.sha256(image.tobytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-manifest", type=Path)
    parser.add_argument("--check-reset", action="store_true", help="Also verify cache reset and repopulation")
    parser.add_argument("--driver-cache-state",
                        default="Left in place with the inherited driver settings. Only the application cache is isolated.",
                        help="Describe the state of the driver's separate cache in the evidence report")
    args = parser.parse_args()
    if os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 on a device supporting native Vulkan ray tracing")
        return 77

    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=args.output)).resolve()
    print(f"Captures: {output}", flush=True)
    environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_manifest is not None:
        manifest = args.layer_manifest.resolve(strict=True)
        require(manifest.is_file(), f"Invalid validation layer manifest: {manifest}")
        environment["VK_LAYER_PATH"] = str(manifest.parent)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    cache_dir = output / "application-pipeline-cache"
    model = output / "emitters.gltf"
    fixture(model)
    renderer_hash = hashlib.sha256(renderer.read_bytes()).hexdigest()
    report = {
        "passed": False,
        "driverCacheState": args.driver_cache_state,
        "rendererSha256": renderer_hash,
        "nativeShaderSha256": shader_hashes(renderer),
        "modelSha256": hashlib.sha256(model.read_bytes()).hexdigest(),
        "runs": [],
    }
    try:
        cold = run_capture(renderer, model, output, cache_dir, "cold", "missing", environment, report)
        cold_run = report["runs"][-1]
        cold_file, _ = read_cache(cache_dir, cold_run)
        warm = run_capture(renderer, model, output, cache_dir, "warm", "loaded", environment, report)
        warm_run = report["runs"][-1]
        warm_file, warm_data = read_cache(cache_dir, warm_run)
        require(cold_file == warm_file, "Device cache path changed in the matched warm launch")
        require(warm_run["nativePipelineCache"]["inputBytes"] == cold_run["nativePipelineCache"]["outputBytes"],
                "Warm run did not load the bytes written by the cold run")

        # Preserve the envelope and Vulkan header shape while corrupting a payload byte.
        corrupt_data = bytearray(warm_data)
        corrupt_data[-1] ^= 0x80
        warm_file.write_bytes(corrupt_data)
        recovered = run_capture(renderer, model, output, cache_dir, "corrupt", "invalid", environment, report)
        repaired_file, repaired_data = read_cache(cache_dir, report["runs"][-1])
        require(repaired_file == warm_file and repaired_data != corrupt_data, "Corrupt cache was not replaced")

        original_mtime = repaired_file.stat().st_mtime_ns
        disabled = run_capture(renderer, model, output, cache_dir, "disabled", "disabled", environment, report,
                               cache_args=("--no-native-ray-cache",))
        require(repaired_file.read_bytes() == repaired_data and repaired_file.stat().st_mtime_ns == original_mtime,
                "Capture with cache disabled changed the usable file in the override directory")

        captures = [cold, warm, recovered, disabled]
        if args.check_reset:
            reset = run_capture(renderer, model, output, cache_dir, "reset", "missing", environment, report,
                                cache_args=("--reset-native-ray-cache",))
            reset_file, _ = read_cache(cache_dir, report["runs"][-1])
            require(reset_file == repaired_file, "Reset did not repopulate the active device cache")
            captures.append(reset)

        compare_captures(captures, report)
        require(hashlib.sha256(renderer.read_bytes()).hexdigest() == renderer_hash, "Renderer changed during the run")
        require(shader_hashes(renderer) == report["nativeShaderSha256"], "Native shaders changed during the run")
        require(hashlib.sha256(model.read_bytes()).hexdigest() == report["modelSha256"], "Model changed during the run")
        report["passed"] = True
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    for run in report["runs"]:
        statistics = run["nativePipelineCache"]
        print(f"{run['name']}: {statistics['creationMs']:.3f} ms native pipeline creation, "
              f"{run.get('cacheFile', {}).get('bytes', 0)} bytes persisted")
    print("Verified application pipeline-cache behavior with identical scene-linear pixels.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
