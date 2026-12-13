#!/usr/bin/env python3
"""Run the three required Windows release journeys against one relocated ZIP."""

import argparse
from contextlib import contextmanager
import importlib
import json
import os
from pathlib import Path
import platform
import re
import sys
import time
import traceback

from ltc_package_smoke import isolated_environment, require, safe_relative, sha256


# Declare requirements independently of what the drivers happen to execute.
# No optional hardware fallback can satisfy one of these operations.
JOURNEYS = {
    "review": (3, ("author", "relocate", "relink", "checkpoint", "recover", "reopen")),
    "rendering": (2, ("render-plan-fixture", "render-plan-viewport", "verify-plan-viewport",
                      "render-plan-linear", "verify-plan-linear")),
    "capture": (5, ("capture-plan", "capture-baseline", "capture-cancel", "capture-resume",
                    "capture-export", "capture-review", "capture-tamper")),
}
GATES = {
    "80": "cross-vendor GPU coverage", "167": "native WSI clipping",
    "226": "original Forward overlay reproduction", "284": "Isaac host execution",
    "470": "clean offline installation", "538": "physical decode-only device",
}
DEVICE = ("gpu", "deviceUuid", "vendorId", "deviceId", "driverVersion", "vulkanApiVersion")
RENDERER = "VulkanSceneRenderer.exe"
CAPTURE = "ContainerCapture.exe"


def save(path, data):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(data, indent=2, allow_nan=False, default=str) + "\n", encoding="utf-8")
    temporary.replace(path)


def verify_product(info, product):
    require(product.get("schema") == "container.product-artifacts" and product.get("version") == 1
            and product["configuration"] == info["configuration"] == "Release"
            and product["revision"] == info["source_commit"]
            and re.fullmatch("[0-9a-f]{40}", product["revision"]), "Wrong or dirty Release product revision")
    payload = info["runtime_sha256"]
    renderer = product["renderer"]
    require(safe_relative(renderer["path"]).name == RENDERER and renderer["sha256"] == payload[RENDERER]
            and renderer["buildIdentity"]["catalogSha256"] == info["selected_dependency_catalog_sha256"],
            "Renderer or dependency catalog differs from the verified product")
    shaders = {row["path"]: row["sha256"] for row in product["shaders"]}
    packaged = {name: digest for name, digest in payload.items() if name.endswith(".spv")}
    require(shaders and len(shaders) == product["shaderCount"] == len(product["shaders"])
            and shaders == packaged, "Packaged shader inventory or hashes differ from the verified product")
    return shaders


def release_notes(output, report):
    build = report["candidate"]
    device = build["device"]
    lines = [
        "# Windows candidate qualification",
        "",
        f"Release {build['version']} from `{build['sourceCommit']}` passed the "
        "[mixed-workflow profile](index.json) on "
        f"{device['gpu']} with Vulkan driver value `{device['driverVersion']}`.",
        f"The verified ZIP has SHA-256 `{build['sha256']}`.",
        "",
        "* [Review](review/receipt.json) preserved the IFC ruler, glTF attachment and recording "
        "reference through relocation, relink and checkpoint recovery.",
        "* [Rendering](rendering/receipt.json) preserved visible floor plans in both raster "
        "viewports and excluded linework from scene-linear captures.",
        "* [Capture](capture/receipt.json) resumed a cancelled two-sample batch, reproduced "
        "uninterrupted output, checked annotations and rejected modified pixels.",
        "",
        "## Remaining qualification",
        "",
        "The profile leaves path-traced and ray-traced BIM overlays and video decoding unqualified. "
        "Results apply only to the tested configuration. Track the remaining release gates below.",
        "",
    ]
    for number, gate in GATES.items():
        lines.append(f"* [#{number}](https://github.com/semihguresci/VulkanSceneRenderer/issues/{number}) — {gate}")
    (output / "release-notes.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


@contextmanager
def validation_environment(work):
    # Keep only the explicit validation layer configuration. No development
    # DLL paths, renderer overrides, alternate capture CLIs or asset roots.
    original = dict(os.environ)
    env, _ = isolated_environment()
    for key in list(env):
        if key.upper().startswith(("CONTAINER_", "PYTHON", "VCPKG_", "CMAKE_")):
            del env[key]
    if original.get("VK_LAYER_PATH"):
        env["VK_LAYER_PATH"] = original["VK_LAYER_PATH"]
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env.update(VK_LOADER_DEBUG="layer", VK_LOADER_LAYERS_DISABLE="~implicit~",
               VK_LAYER_SETTINGS_PATH=str(work), OPENCV_IO_ENABLE_OPENEXR="1")
    try:
        os.environ.clear()
        os.environ.update(env)
        yield
    finally:
        os.environ.clear()
        os.environ.update(original)


class Candidate:
    def __init__(self, output, root, info, ffmpeg):
        self.output, self.root, self.info, self.ffmpeg = output, root, info, ffmpeg
        self.renderer, self.capture = root / RENDERER, root / CAPTURE
        self.revision = info["source_commit"]
        self.device = None
        self.active = None
        self.allowed = {self.renderer: RENDERER, self.capture: CAPTURE, ffmpeg: "fixture generator",
                        Path(sys.executable).resolve(): "Python"}

    def observe_launch(self, event, args):
        # The CLI runs in its own interpreter. Observe even nested replay helpers
        # without requiring those helpers to report their own process launches.
        if event != "subprocess.Popen" or self.active is None:
            return
        executable, command = args[:2]
        if executable is None:
            # Windows passes a list2cmdline string and lets CreateProcess infer
            # the image. Accept only the plain or fully quoted absolute path
            # forms produced by our drivers, never a shell or PATH lookup.
            match = re.match(r'(?:"([^"]+)"|([^"\s]+))(?=\s|$)', command)
            require(match is not None, f"Missing executable in command: {command}")
            executable = match[1] or match[2]
        path = Path(os.fsdecode(executable))
        require(path.is_absolute() and path.resolve(strict=True) in self.allowed,
                f"Unexpected executable during qualification: {path}")
        self.active["launches"].append(self.allowed[path.resolve()])

    def fixture(self, path):
        path = Path(path).resolve(strict=True)
        require(path.is_relative_to(self.work) or path.is_relative_to(self.root),
                f"Fixture outside this candidate or journey: {path}")
        name = path.relative_to(self.output).as_posix()
        require(name not in self.receipt["fixtures"], f"Duplicate fixture {name}")
        self.receipt["fixtures"][name] = sha256(path)

    @contextmanager
    def step(self, name, source, backend):
        require(self.active is None and name and source and backend, f"Invalid step {name}")
        row = {"operation": name, "source": str(source), "backend": backend, "status": "failed", "launches": []}
        self.receipt["steps"].append(row)
        self.active = row
        print(f"{self.work.name} / {name} ({backend})", flush=True)
        start = time.monotonic()
        try:
            yield
            row["status"] = "passed"
        except BaseException as error:
            row["error"] = str(error)
            raise
        finally:
            self.active = None
            row["seconds"] = round(time.monotonic() - start, 3)
            current = {p.relative_to(self.work).as_posix(): p.stat().st_mtime_ns
                       for p in self.work.rglob("*") if p.is_file() and p != self.work / "receipt.json"}
            row["artifacts"] = sorted(key for key, stamp in current.items() if self.observed.get(key) != stamp)
            self.observed = current
            save(self.work / "receipt.json", self.receipt)

    def verify_telemetry(self):
        paths = sorted(self.work.rglob("*.telemetry.json"))
        require(paths, f"No native telemetry in {self.work}")
        for path in paths:
            state = json.loads(path.read_bytes())
            identity = {key: state[key] for key in DEVICE}
            identity["build"] = state["build"]
            require(identity["gpu"] and identity["deviceUuid"] and identity["driverVersion"]
                    and identity["build"]["revision"] == self.revision
                    and identity["build"]["configuration"] == "Release", f"Invalid device or build in {path}")
            if self.device is None:
                self.device = identity
            require(identity == self.device, f"Mixed renderer, GPU or driver in {path}")
        self.receipt["telemetryFiles"] = len(paths)

    def journey(self, name, driver):
        count, expected = JOURNEYS[name]
        self.work = self.output / name
        self.work.mkdir()
        self.observed = {}
        self.receipt = {"status": "failed", "revision": self.revision, "steps": [], "fixtures": {}}
        receipt = self.work / "receipt.json"
        try:
            results = driver(self, self.work)
            steps = self.receipt["steps"]
            require(tuple(row["operation"] for row in steps) == expected
                    and all(row["status"] == "passed" for row in steps),
                    f"Missing, repeated or out-of-order {name} operations, expected {expected}")
            require(len(self.receipt["fixtures"]) == count, f"Expected {count} distinct {name} fixture inputs")
            for row in steps:
                operation = row["operation"]
                if operation.startswith("verify-") or operation == "render-plan-fixture":
                    continue
                program = {"capture-export": "Python", "capture-review": RENDERER}.get(
                    operation, CAPTURE if name == "capture" else RENDERER)
                require(program in row["launches"], f"{operation} did not launch {program}")
                if operation == "author":
                    require("fixture generator" in row["launches"], "Missing media fixture generation")
            require(isinstance(results, dict) and results.get("capabilities"), f"Missing {name} capability results")
            self.verify_telemetry()
            self.receipt["results"] = results
            self.receipt["status"] = "passed"
        except BaseException as error:
            self.receipt["error"] = str(error)
            raise
        finally:
            save(receipt, self.receipt)
        return {"status": "passed", "receipt": f"{name}/receipt.json", "sha256": sha256(receipt),
                "fixtures": self.receipt["fixtures"], "operations": len(expected),
                "telemetryFiles": self.receipt["telemetryFiles"]}


def qualify(args, report):
    # Import the native drivers lazily so contract tests need no image libraries.
    from windows_dataset_package_smoke import extract_archive, file_snapshot
    require(__debug__, "Do not disable assertions in the native replay drivers")
    require(os.name == "nt", "The packaged candidate profile requires Windows")
    root, archive = extract_archive(args.archive, args.output)
    info = json.loads((root / "build-info.json").read_bytes())
    product_path = args.output / "product.json"
    product_path.write_bytes(args.product.read_bytes())
    product = json.loads(product_path.read_bytes())
    shaders = verify_product(info, product)
    original = file_snapshot(root)
    ffmpeg = args.ffmpeg.resolve(strict=True)
    require(ffmpeg.is_file() and ffmpeg.name.lower() == "ffmpeg.exe", "Specify the FFmpeg fixture generator")
    candidate = Candidate(args.output, root, info, ffmpeg)
    report["candidate"] = {
        **archive, "platform": platform.platform(), "configuration": info["configuration"],
        "manifest": (root / "build-info.json").relative_to(args.output).as_posix(),
        "manifestSha256": original["build-info.json"], "product": product_path.name, "productSha256": sha256(product_path),
        "rendererSha256": original[RENDERER], "captureSha256": original[CAPTURE],
        "shaders": shaders, "fixtureGeneratorSha256": sha256(ffmpeg),
        "options": {key: value for key, value in info.items() if key.endswith("_enabled") or key in
                    ("vulkan_api", "vulkan_loader_version", "reference_oidn", "reference_optix", "fsr_sdk",
                     "dlss_upscaler", "dlss_ray_reconstruction", "robotics_preview")},
    }
    drivers = {name: importlib.import_module("candidate_" + name) for name in JOURNEYS}
    sys.addaudithook(candidate.observe_launch)
    with validation_environment(args.output):
        for name, driver in drivers.items():
            report["operation"] = name
            report["journeys"][name] = {"status": "failed", "receipt": f"{name}/receipt.json"}
            report["journeys"][name] = candidate.journey(name, driver.run)
            report["candidate"]["device"] = candidate.device
            report.setdefault("capabilities", {})[name] = candidate.receipt["results"]["capabilities"]
            require(all((root / key).is_file() and sha256(root / key) == value for key, value in original.items()),
                    f"{name} changed packaged files")
            require(not [path for path in root.rglob("*") if path.suffix.lower() in (".exe", ".dll", ".spv")
                         and path.relative_to(root).as_posix() not in original], f"{name} introduced runtime files")
            save(args.output / "index.json", report)
    require(sha256(args.archive) == archive["sha256"], "Candidate archive changed during the run")


def execute(args):
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    report = {"schema": "container.candidate-qualification", "version": 1, "status": "unqualified",
              "operation": "verify package", "journeys": {}, "unqualified": GATES}
    index = args.output / "index.json"
    save(index, report)
    print(f"Candidate report: {index}", flush=True)
    try:
        qualify(args, report)
        require(set(report["journeys"]) == set(JOURNEYS)
                and all(row["status"] == "passed" for row in report["journeys"].values()),
                "Required candidate journeys did not complete")
        release_notes(args.output, report)
        report["releaseNotes"] = "release-notes.md"
        report.pop("operation")
        report["status"] = "passed"
    except BaseException as error:
        report.update(status="failed", error=str(error), diagnostics="failure.log")
        (args.output / "failure.log").write_text(traceback.format_exc(), encoding="utf-8")
        raise
    finally:
        save(index, report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("archive", "product", "ffmpeg", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    execute(parser.parse_args())


if __name__ == "__main__":
    main()
