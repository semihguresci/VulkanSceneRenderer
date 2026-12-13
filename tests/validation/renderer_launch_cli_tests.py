"""Verify the renderer's launch adapter without initializing a GPU."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def check(exe: Path):
    cases = []
    # These requests conflict after the AppConfig adapter runs, before either
    # preset can be written or the application can start. Keep them first so
    # the parser still sees a missing value at the end of the command line.
    guard = ["--save-sky-preset", "sky.json", "--save-display-grade", "grade.json"]
    reached_adapter = "Select one preset output per invocation"

    with tempfile.TemporaryDirectory(prefix="renderer-launch-") as work:
        def invoke(arguments, diagnostic=reached_adapter, *, help_request=False):
            result = subprocess.run([str(exe), *guard, *arguments], cwd=work,
                                    capture_output=True, text=True, errors="replace", timeout=20,
                                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            output = result.stdout if help_request else result.stderr
            files = list(Path(work).iterdir())
            if files or result.returncode != (0 if help_request else 1) or diagnostic not in output:
                raise AssertionError((arguments, diagnostic, result.returncode, result.stdout, result.stderr, files))
            cases.append(dict(arguments=arguments, returnCode=result.returncode,
                              diagnostic=output.splitlines()[0] if help_request else output.strip()))
            return output

        # Help takes precedence even over a preceding unknown option.
        help_text = invoke(["--unknown-option", "--help"], "Usage: VulkanSceneRenderer", help_request=True)
        for option in ("--model", "--review-project", "--width", "--height", "--capture-frame",
                       "--render-technique", "--hidden", "--sensor-headless", "--screenshot-offscreen"):
            if option not in help_text.split():
                raise AssertionError(f"Missing launch option in renderer help: {option}")
        invoke(["--unknown-option"], "unknown argument: --unknown-option")

        # The last explicit model wins over a positional model. A second
        # positional value must never replace a previously specified source.
        label_export = ["--write-sensor-gltf-labels", "labels.json", "--sensor-headless"]
        invoke(["site.ifc", "--model", "assets.glb", *label_export])
        invoke(["assets.glb", "--model", "site.IFC", *label_export],
               "--write-sensor-gltf-labels requires one glTF or GLB model")
        invoke(["--model", "assets.glb", "site.ifc"], "unknown argument: site.ifc")
        project = ["--review-project", "review.vsrproject"]
        invoke(["--trusted-metadata", *project, "--save-review-project", "saved.vsrproject"])
        for args in (["site.ifc", *project], [*project, "--model", "assets.glb"],
                     ["--bim-model", "site.ifc", *project], [*project, "--vdb-volume", "fog.vdb"]):
            invoke(args, "--review-project supplies the source models")

        # A hidden window still supports editor UI. Sensor and screenshot
        # offscreen modes have distinct output requirements.
        invoke(["--hidden", "--review-dataset", "dataset"])
        invoke(["--review-dataset", "dataset", "--no-ui"], "--review-dataset requires the editor UI")
        invoke(["--hidden", "--sensor-headless"], "--sensor-headless requires")
        invoke(["--sensor-camera", "camera.json", "--sensor-headless"], "--sensor-camera requires --sensor-output")
        invoke(["--screenshot-offscreen"], "--screenshot-offscreen requires --screenshot FILE.png or FILE.exr")
        invoke(["--screenshot", "first.png", "--screenshot-offscreen", "--visual-regression-capture", "last.jpg"],
               "--screenshot-offscreen requires --screenshot FILE.png or FILE.exr")
        invoke(["--visual-regression-capture", "first.jpg", "--screenshot", "last.EXR", "--screenshot-offscreen"],
               "--screenshot-offscreen cannot be combined with preset export")

        # Representative CaptureWorker and visual queue argument sets. The
        # sensor guard must fire before any camera or label file is opened.
        invoke(["--model", "assets.glb", "--gltf-scene", "0", "--import-scale", "1.0", "--gltf-variant", "-1",
                "--sensor-camera", "camera.json", "--sensor-gltf-labels", "labels.json", "--sensor-output", "dataset",
                "--render-technique", "deferred-raster", "--msaa", "1", "--no-taa", "--sky", "gradient",
                "--validation", "--sensor-headless"], "--sensor-camera owns the capture sequence")
        invoke(["--model", "assets.glb", "--import-scale", "1", "--hidden", "--no-ui", "--frames-in-flight", "1",
                "--display-mode", "lit", "--width", "1920", "--height", "1080", "--render-technique", "forward-raster",
                "--fixed-dt", ".016666667", "--warmup-frames", "0", "--capture-frame", "1", "--no-validation",
                "--msaa", "4", "--no-taa", "--no-ddgi", "--no-ray-query", "--ray-shadows", "raster",
                "--gltf-camera-node", "0", "--screenshot", "out.png", "--screenshot-viewport"])

        for alias in ("forward-rendering", "real-time-rendering", "realtime-rendering", "real-time"):
            invoke(["--render-technique", alias])
        invoke(["--taa", "--msaa", "4", "--no-taa"])
        invoke(["--no-taa", "--msaa", "4", "--taa"], "TAA requires --msaa 1")
        invoke(["--msaa", "3", "--fixed-dt", "-0.1",
                "--warmup-frames", "4294967293", "--capture-frame", "4294967294"])
        for option in ("--model", "--width", "--render-technique", "--capture-frame", "--screenshot"):
            invoke([option], option)
        for option, value in (("--width", "4294967296"), ("--height", "-1"), ("--fixed-dt", "nan"),
                              ("--width", "2147483648"), ("--height", "0"),
                              ("--import-scale", "1e55"), ("--bim-import-scale", "inf"),
                              ("--warmup-frames", "4294967294"), ("--capture-frame", "4294967295"),
                              ("--render-technique", "unknown-technique")):
            invoke([option, value], option)

    return dict(passed=True, gpuInitialized=False, caseCount=len(cases), cases=cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    result = check(args.exe.resolve(strict=True))
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("x", encoding="utf-8") as stream:
            json.dump(result, stream, indent=2)
            stream.write("\n")
    print("PASS", result["caseCount"], "launch adapter checks without GPU initialization")


if __name__ == "__main__":
    main()
