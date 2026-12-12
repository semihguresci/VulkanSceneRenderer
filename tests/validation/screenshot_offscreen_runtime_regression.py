"""Compare offscreen screenshots with the existing windowed capture routes."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from display_capture_test_support import emitter_fixture, validation_log_error


DISPLAY_ENV = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XDG_RUNTIME_DIR", "MIR_SOCKET")
START = (640, 480)
RESIZED = (672, 480)
# Change both slots' content after each pass through the two-slot ring.
FRAMES = {3: (START, True), 4: (START, True), 5: (START, False), 6: (START, False),
          7: (RESIZED, True), 8: (RESIZED, True), 9: (RESIZED, False), 10: (RESIZED, False)}
OFFSCREEN_LOG = "Vulkan capture target: offscreen"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def run_renderer(renderer, env, log, arguments, report, *, offscreen=False, failure=None):
    environment = env.copy()
    if offscreen:
        for name in DISPLAY_ENV:
            environment.pop(name, None)
    command = [str(renderer), *arguments]
    with log.open("wb") as stream:
        process = subprocess.run(command, cwd=renderer.parent, env=environment, stdin=subprocess.DEVNULL,
                                 stdout=stream, stderr=subprocess.STDOUT, timeout=120,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    text = log.read_text(encoding="utf-8", errors="replace")
    run = {"command": command, "log": str(log), "exitCode": process.returncode, "captures": []}
    report["runs"].append(run)
    require(not validation_log_error(text), f"Vulkan validation failed: {log}")
    if failure:
        require(process.returncode != 0 and failure in text, f"Expected {failure!r}: {log}")
    else:
        require(process.returncode == 0, f"Renderer failed: {log}")
        for action in ("Insert instance", "Inserted device"):
            require(f'{action} layer "VK_LAYER_KHRONOS_validation"' in text,
                    f"Khronos validation layer missing from {action}: {log}")
        require((OFFSCREEN_LOG in text) == offscreen, f"Wrong Vulkan initialization path: {log}")
    return run


def common_arguments(model, technique):
    return ["--model", str(model), "--import-scale", "1", "--render-technique", technique,
            "--validation", "--frames-in-flight", "2", "--msaa", "1", "--no-taa", "--no-bloom",
            "--no-ddgi", "--no-ray-query", "--ray-shadows", "raster",
            "--width", str(START[0]), "--height", str(START[1]), "--camera-fov", "45",
            "--camera-position", "0", "0", "4", "--camera-target", "0", "0", "0",
            "--sky", "plain", "--sky-horizon", "0", "0", "0",
            "--directional-intensity", "0", "--environment-intensity", "0", "--bounce-intensity", "0",
            "--exposure", "1", "--tone-map", "reinhard", "--fixed-dt", ".016666667"]


def read_capture(path, extent, technique, *, offscreen, ui):
    import cv2
    import numpy as np
    from PIL import Image

    metadata = json.loads(Path(f"{path}.capture.json").read_bytes())
    state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
    require((metadata["width"], metadata["height"]) == extent and metadata["includesUi"] is ui,
            f"Wrong capture extent or UI state: {path}")
    if offscreen:
        require(metadata.get("captureTarget") == "offscreen", f"Missing offscreen capture target: {path}")
        require(state["framesInFlight"] == state["swapchainImages"] == 2,
                f"Did not use the two offscreen frame slots: {path}")
    else:
        require("captureTarget" not in metadata, f"Legacy screenshot metadata changed: {path}")
    require(state["validationEnabled"] and state["technique"] == technique
            and state["resolution"] == list(extent) and state["deviceUuid"], f"Wrong native capture state: {path}")
    if path.suffix == ".exr":
        require(metadata["source"] == "raster-scene-composite" and metadata["colorSpace"] == "linear-sRGB"
                and not metadata["exposureApplied"] and not metadata["toneMappingApplied"], f"Wrong radiance scope: {path}")
        bgr = cv2.imdecode(np.frombuffer(path.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
        require(bgr is not None and bgr.shape == (extent[1], extent[0], 3)
                and bgr.dtype == np.float32 and np.isfinite(bgr).all(), f"Invalid float RGB EXR: {path}")
        pixels = bgr[:, :, ::-1]
    else:
        require(metadata["source"] == ("window" if ui else "viewport") and metadata["colorSpace"] == "sRGB"
                and metadata["exposureMode"] == "manual" and metadata["manualExposure"] == 1.
                and metadata["toneMapper"] == 1, f"Wrong display scope or grade: {path}")
        with Image.open(path) as image:
            require(image.format == "PNG" and image.size == extent, f"Invalid PNG: {path}")
            pixels = np.array(image.convert("RGBA"))
        require((pixels[:, :, 3] == 255).all(), f"Nonopaque screenshot alpha: {path}")
    return pixels, state, metadata


def capture_sequence(renderer, env, output, model, sequence, technique, report, suffix, *, offscreen):
    import numpy as np

    mode = "offscreen" if offscreen else "hidden-window"
    target = output / f"{technique}-{mode}{suffix}"
    flags = ["--screenshot-offscreen"] if offscreen else [
        "--hidden", "--no-ui", "--display-mode", "lit", "--screenshot-viewport"]
    run = run_renderer(renderer, env, target.with_suffix(suffix + ".log"),
                       [*common_arguments(model, technique), *flags,
                        "--capture-sequence", str(sequence), "--screenshot", str(target)], report, offscreen=offscreen)
    samples = {}
    for frame, (extent, visible) in FRAMES.items():
        path = target if frame == max(FRAMES) else target.with_stem(f"{target.stem}.frame-{frame:04d}")
        pixels, state, metadata = read_capture(path, extent, technique, offscreen=offscreen, ui=False)
        y, x = extent[1] // 2, extent[0] // 2
        center = pixels[y, x].tolist()
        if suffix == ".exr":
            black = np.max(np.abs(pixels), axis=-1) <= .008
            emitter = np.max(np.abs(pixels - [4, 2, 1]), axis=-1) <= .008
            require((black | emitter).all(), f"Unexpected scene-linear pixels: {path}")
            lit_pixels = int(np.count_nonzero(emitter))
            require((emitter[y, x] and emitter.size // 10 < lit_pixels < emitter.size // 2)
                    if visible else lit_pixels == 0, f"Wrong EXR frame or stale slot {path}: {lit_pixels} lit pixels")
        else:
            black = np.max(pixels[:, :, :3], axis=-1) <= 1
            red, green, blue = np.moveaxis(pixels[:, :, :3], 2, 0)
            emitter = (red > green) & (green > blue) & (red > 180)
            require((black | emitter).all(), f"Unexpected viewport colors: {path}")
            lit_pixels = int(np.count_nonzero(emitter))
            require((emitter[y, x] and emitter.size // 10 < lit_pixels < emitter.size // 2)
                    if visible else lit_pixels == 0, f"Wrong PNG frame or stale slot {path}: {lit_pixels} lit pixels")
        run["captures"].append({"frame": frame, "path": str(path), "center": center, "litPixels": lit_pixels,
                                "metadata": metadata, "decodedSha256": hashlib.sha256(pixels.tobytes()).hexdigest()})
        samples[frame] = (pixels, state["deviceUuid"])
    return samples


def compare_images(windowed, offscreen, suffix):
    import numpy as np

    deltas = {}
    for frame in FRAMES:
        reference, window_uuid = windowed[frame]
        actual, offscreen_uuid = offscreen[frame]
        require(window_uuid == offscreen_uuid, f"Frame {frame} did not use the same physical adapter")
        if suffix == ".png":
            delta = int(np.max(np.abs(actual.astype(np.int16) - reference)))
            require(delta <= 1, f"Frame {frame} offscreen PNG differs from windowed viewport by {delta} levels")
        else:
            delta = float(np.max(np.abs(actual - reference)))
            require(delta <= 1e-5, f"Frame {frame} offscreen EXR differs from windowed radiance by {delta}")
        deltas[frame] = delta
    return deltas


def verify_window_ui(renderer, env, output, model, technique, subject, report):
    import numpy as np

    target = output / f"{technique}-window-ui.png"
    run = run_renderer(renderer, env, target.with_suffix(".log"),
                       [*common_arguments(model, technique), "--hidden", "--display-mode", "lit",
                        "--editor-layout", str(output / f"{technique}-layout.ini"),
                        "--capture-frame", "3", "--screenshot", str(target)], report)
    pixels, state, metadata = read_capture(target, START, technique, offscreen=False, ui=True)
    viewport, uuid = subject[3]
    changed = int(np.count_nonzero(np.any(np.abs(pixels.astype(np.int16) - viewport) > 1, axis=-1)))
    require(state["deviceUuid"] == uuid and changed > 1000, f"Window PNG lost visible UI pixels: {target}")
    run["captures"].append({"path": str(target), "metadata": metadata, "uiChangedPixels": changed})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--validation-layer-dir", type=Path)
    parser.add_argument("--compare-windowed", action="store_true", help="Also exercise viewport parity and real ImGui window captures")
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_SCREENSHOT_OFFSCREEN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SCREENSHOT_OFFSCREEN=1 to run")
        return 77
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="screenshot-offscreen-", dir=args.output)).resolve()
    print(f"Captures: {output}", flush=True)
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    env = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer",
               VK_LOADER_LAYERS_DISABLE="~implicit~")
    if args.validation_layer_dir:
        env["VK_LAYER_PATH"] = str(args.validation_layer_dir.resolve(strict=True))
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")

    model = output / "emitter.gltf"
    asset = emitter_fixture(model, {"emissiveFactor": [.5, .25, .125],
        "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 8}},
        "pbrMetallicRoughness": {"baseColorFactor": [0, 0, 0, 1]}})
    asset["nodes"][0]["name"] = "Emitter"
    model.write_text(json.dumps(asset), encoding="utf-8")
    sequence = output / "sequence.json"
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(FRAMES), sampleFrames=list(FRAMES),
        objectName="Emitter", events=[dict(frame=5, objectVisible=False),
                                     dict(frame=7, resize=RESIZED, objectVisible=True),
                                     dict(frame=9, objectVisible=False)])), encoding="utf-8")
    renderer_hash = hashlib.sha256(renderer.read_bytes()).hexdigest()
    report = {"rendererSha256": renderer_hash, "passed": False, "windowParityRequested": args.compare_windowed,
              "runs": [], "comparisons": {}}
    try:
        run_renderer(renderer, env, output / "missing-screenshot.log", ["--screenshot-offscreen"], report,
                     offscreen=True, failure="--screenshot-offscreen requires --screenshot FILE.png or FILE.exr")
        invalid = output / "depth.exr"
        run_renderer(renderer, env, invalid.with_suffix(".log"),
                     [*common_arguments(model, "deferred-raster"), "--screenshot-offscreen", "--display-mode", "depth",
                      "--screenshot", str(invalid)], report, offscreen=True,
                     failure="select Lit view before exporting a scene-linear EXR")
        require(not any(path.exists() for path in (invalid, Path(f"{invalid}.capture.json"),
                    invalid.with_suffix(".telemetry.json"))), "Rejected offscreen EXR published an artifact")
        invalid_sequence = output / "minimized-sequence.json"
        invalid_sequence.write_text(json.dumps(dict(schemaVersion=1, frames=1, sampleFrames=[1],
            events=[dict(frame=1, minimized=True)])), encoding="utf-8")
        minimized = output / "minimized.png"
        run_renderer(renderer, env, minimized.with_suffix(".log"),
                     [*common_arguments(model, "deferred-raster"), "--screenshot-offscreen", "--display-mode", "lit",
                      "--capture-sequence", str(invalid_sequence), "--screenshot", str(minimized)], report, offscreen=True,
                     failure="Window and swapchain events require a windowed capture")
        require(not any(path.exists() for path in (minimized, Path(f"{minimized}.capture.json"),
                    minimized.with_suffix(".telemetry.json"))), "Window-only event published an offscreen artifact")
        for technique in ("deferred-raster", "forward-raster"):
            for suffix in (".png", ".exr"):
                offscreen = capture_sequence(renderer, env, output, model, sequence, technique, report, suffix,
                                             offscreen=True)
                if args.compare_windowed:
                    windowed = capture_sequence(renderer, env, output, model, sequence, technique, report, suffix,
                                                offscreen=False)
                    differences = report["comparisons"].setdefault(technique, {})
                    differences[suffix] = compare_images(windowed, offscreen, suffix)
                    if suffix == ".png":
                        verify_window_ui(renderer, env, output, model, technique, windowed, report)
            print(f"{technique}: offscreen PNG and EXR passed resize and slot reuse", flush=True)
        require(hashlib.sha256(renderer.read_bytes()).hexdigest() == renderer_hash, "Renderer changed during the test")
        report["passed"] = True
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    raise SystemExit(main())
