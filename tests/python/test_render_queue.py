"""Exercise the render queue CLI with a CPU-only renderer subprocess."""

from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

from vulkan_validation_cases import BENIGN, DEVICE, INSTANCE, INVALID, LAYERS


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("render_queue", ROOT / "tools/render_queue.py")
render_queue = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = render_queue
SPEC.loader.exec_module(render_queue)

ACTIVE_LAYERS = LAYERS.encode()

FAKE_RENDERER = r'''
import json
import os
from pathlib import Path
import sys
import time


def flag(name):
    return sys.argv[sys.argv.index(name) + 1]


target = Path(flag("--screenshot"))
width, height = (int(flag(option)) for option in ("--width", "--height"))
technique = flag("--render-technique")
png = target.suffix.lower() == ".png"
target.write_bytes((b"\x89PNG\r\n\x1a\n" if png else b"\x76\x2f\x31\x01") + b"fake-render")
if "--validation" in sys.argv:
    debug_flags = os.environ.get("VK_LOADER_DEBUG", "").lower().split(",")
    if "layer" not in debug_flags and "all" not in debug_flags:
        sys.exit("missing loader diagnostics")
    sys.stdout.buffer.write(Path(flag("--test-log")).read_bytes())
    sys.stdout.buffer.flush()
if "--wait-for-cancel-in-test" in sys.argv:
    time.sleep(30)
if "--fail-in-test" in sys.argv:
    print("intentional renderer failure", file=sys.stderr)
    sys.exit(19)

capture = {"schemaVersion": 1, "source": "viewport" if png else "raster-scene-composite",
           "width": width, "height": height, "includesUi": False,
           "colorSpace": "sRGB" if png else "linear-sRGB"}
telemetry = {"resolution": [width, height], "technique": technique,
             "msaaSamples": int(flag("--msaa")), "taa": {"enabled": "--taa" in sys.argv},
             "build": {"revision": "fake-renderer"}}
if "--gltf-camera-node" in sys.argv:
    telemetry["gltfAnimation"] = {"selectedCameraNode": int(flag("--gltf-camera-node"))}
if technique == "path-tracing":
    if not png:
        capture["source"] = "path-trace-mean"
    capture["referencePath"] = {
        "attemptedSamplesPerPixel": int(flag("--path-samples")),
        "sampleLimit": int(flag("--path-samples")),
        "samplesPerFrame": int(flag("--path-spp")),
        "maxBounces": int(flag("--path-bounces")),
        "seed": int(flag("--path-seed")),
        "unsupportedSamples": 0, "rejectedSamples": 0,
    }
if "--wrong-size-in-test" in sys.argv:
    telemetry["resolution"][0] += 1
if "--invalid-shape-in-test" in sys.argv:
    telemetry["taa"] = None
Path(f"{target}.capture.json").write_text(json.dumps(capture), encoding="utf-8")
target.with_suffix(".telemetry.json").write_text(json.dumps(telemetry), encoding="utf-8")
'''


class RenderQueueTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="render-queue-tests-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.scene = self.root / "model with spaces.gltf"
        self.scene.write_text(json.dumps({
            "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
            "nodes": [{"camera": 0, "translation": [0, 1, 4]}],
            "cameras": [{"type": "perspective", "perspective": {"yfov": .8, "znear": .1}}],
        }), encoding="utf-8")
        self.fake = self.root / "fake_renderer.py"
        self.fake.write_text(FAKE_RENDERER, encoding="utf-8")
        self.executable = str(Path(sys.executable).resolve())
        self.plan = self.root / "render jobs.json"
        self.calls = []
        self.child_images = []
        self.fail_calls = set()
        self.validation_logs = {}
        self.wrong_size_calls = set()
        self.invalid_shape_calls = set()
        self.concurrent_images = {}
        self.interrupt_calls = set()
        self.interrupted_processes = []
        self.popen = subprocess.Popen

    def still(self, name, output, renderer="deferred-raster"):
        return {"name": name, "scene": self.scene.name, "renderer": renderer,
                "width": 80, "height": 60, "output": output, "cameraNode": 0}

    def orbit(self, name, output):
        job = self.still(name, output, "forward-raster")
        del job["cameraNode"]
        job["orbit"] = {"target": [0, 1, 0], "radius": 4, "height": 1, "frames": 3}
        return job

    def write_queue(self, *jobs):
        self.plan.write_text(json.dumps({"schemaVersion": 1, "jobs": jobs}), encoding="utf-8")
        return self.plan

    def fake_popen(self, argv, **kwargs):
        argv = list(map(str, argv))
        self.assertEqual(Path(argv[0]).resolve(), Path(self.executable))
        self.calls.append(argv)
        target = Path(argv[argv.index("--screenshot") + 1])
        self.child_images.append(Path(kwargs.get("cwd") or Path.cwd()) / target)
        extra = []
        if "--validation" in argv:
            log = self.root / f"validation-{len(self.calls)}.bin"
            log.write_bytes(self.validation_logs.get(len(self.calls), ACTIVE_LAYERS))
            extra.extend(("--test-log", str(log)))
        if len(self.calls) in self.fail_calls:
            extra.append("--fail-in-test")
        if len(self.calls) in self.wrong_size_calls:
            extra.append("--wrong-size-in-test")
        if len(self.calls) in self.invalid_shape_calls:
            extra.append("--invalid-shape-in-test")
        foreign = self.concurrent_images.get(len(self.calls))
        if foreign is not None:
            # The child is about to render, after queue preflight and before publication.
            foreign.write_bytes(b"concurrent output")
        interrupt = len(self.calls) in self.interrupt_calls
        if interrupt:
            extra.append("--wait-for-cancel-in-test")
        process = self.popen([self.executable, str(self.fake), *argv[1:], *extra], **kwargs)
        if interrupt:
            self.interrupt_first_wait(process, self.child_images[-1])
        return process

    def interrupt_first_wait(self, process, child_image):
        original_wait = process.wait

        def cleanup():
            if process.poll() is None:
                process.kill()
                original_wait(timeout=5)

        def interrupt(*args, **kwargs):
            process.wait = original_wait
            deadline = time.monotonic() + 5
            while not child_image.exists() and process.poll() is None and time.monotonic() < deadline:
                time.sleep(.01)
            self.assertTrue(child_image.exists(), "fake renderer did not start writing the current frame")
            raise KeyboardInterrupt

        self.addCleanup(cleanup)
        self.interrupted_processes.append(process)
        process.wait = interrupt

    def invoke(self, *args):
        stdout = io.StringIO()
        stderr = io.StringIO()
        with (redirect_stdout(stdout), redirect_stderr(stderr),
              mock.patch.object(render_queue.subprocess, "Popen", side_effect=self.fake_popen)):
            try:
                code = render_queue.main(list(map(str, args)))
            except SystemExit as exit_:
                code = exit_.code
        return code, stdout.getvalue() + stderr.getvalue()

    def run_queue(self):
        return self.invoke("run", "--renderer", self.executable, self.plan)

    def assert_published(self, filename, technique):
        image = self.root / filename
        self.assertTrue(image.is_file(), image)
        capture = json.loads(Path(f"{image}.capture.json").read_bytes())
        self.assertEqual((capture["width"], capture["height"]), (80, 60))
        self.assertIs(capture["includesUi"], False)
        telemetry = json.loads(image.with_suffix(".telemetry.json").read_bytes())
        self.assertEqual(telemetry["resolution"], [80, 60])
        self.assertEqual(telemetry["technique"], technique)

    def assert_unpublished(self, filename):
        image = self.root / filename
        for path in (image, Path(f"{image}.capture.json"), image.with_suffix(".telemetry.json")):
            self.assertFalse(path.exists(), path)

    def test_validate_save_as_preserves_scene_and_output_across_directories(self):
        self.write_queue(self.still("Saved still", "job.png"), self.orbit("Saved orbit", "turn.exr"))
        copy_folder = self.root / "other folder"
        copy_folder.mkdir()
        saved = copy_folder / "saved.json"

        code, messages = self.invoke("validate", self.plan, "--save-as", saved)

        self.assertEqual(code, 0, messages)
        self.assertEqual(self.calls, [])
        data = json.loads(saved.read_bytes())
        self.assertEqual(data["schemaVersion"], 1)
        self.assertEqual([job["name"] for job in data["jobs"]], ["Saved still", "Saved orbit"])
        for job in data["jobs"]:
            self.assertEqual(Path(job["scene"]), self.scene)
        self.assertEqual(Path(data["jobs"][0]["output"]), self.root / "job.png")
        self.assertEqual(Path(data["jobs"][1]["output"]), self.root / "turn.exr")
        self.assert_unpublished("job.png")

    def test_validate_rejects_conflicting_camera_settings(self):
        job = self.orbit("Ambiguous camera", "invalid.png")
        job["cameraNode"] = 0
        self.write_queue(job)
        saved = self.root / "invalid.json"

        code, messages = self.invoke("validate", self.plan, "--save-as", saved)

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(self.calls, [])
        self.assertFalse(saved.exists())

    def test_authored_camera_and_orbit_publish_deterministic_views(self):
        self.write_queue(self.still("Authored still", "still.png"), self.orbit("Turntable", "turn.exr"))

        code, messages = self.run_queue()

        self.assertEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 4)
        still, *orbit = self.calls
        self.assertEqual(still[still.index("--gltf-camera-node") + 1], "0")
        self.assertNotIn("--camera-position", still)
        offsets = []
        for command in orbit:
            self.assertNotIn("--gltf-camera-node", command)
            self.assertIn("--capture-frame", command)
            index = command.index("--camera-target")
            self.assertEqual(tuple(map(float, command[index + 1:index + 4])), (0, 1, 0))
            index = command.index("--camera-position")
            x, y, z = map(float, command[index + 1:index + 4])
            self.assertAlmostEqual(math.hypot(x, z), 4)
            offsets.append((x, y, z))
        self.assertEqual(len(set(offsets)), 3)
        for point, other in zip(offsets, offsets[1:] + offsets[:1]):
            self.assertAlmostEqual(point[1], other[1])
            self.assertAlmostEqual(point[0] * other[0] + point[2] * other[2], -8)
        self.assert_published("still.png", "deferred-raster")
        for frame in range(1, 4):
            self.assert_published(f"turn.{frame:04d}.exr", "forward-raster")
        self.assert_unpublished("turn.exr")

    def test_child_failure_preserves_completed_turntable_views_and_continues(self):
        self.fail_calls = {2}
        self.write_queue(self.orbit("Partial turntable", "partial.png"), self.still("Later still", "later.png"))

        code, messages = self.run_queue()

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 3)
        self.assert_published("partial.0001.png", "forward-raster")
        self.assert_unpublished("partial.0002.png")
        self.assert_unpublished("partial.0003.png")
        self.assertFalse(self.child_images[1].exists())
        self.assert_published("later.png", "deferred-raster")
        self.assertIn("Partial turntable", messages)
        self.assertIn("Later still", messages)

    def test_validation_rejects_successful_child_and_keeps_raw_evidence(self):
        diagnostic = b"Undefined-Value-StorageImage-FormatMismatch-ImageView"
        # Split the identifier across a 64 KiB read and keep it outside the error tail.
        bad_log = ACTIVE_LAYERS + b"\xff" * (65536 - len(ACTIVE_LAYERS) - 5) + diagnostic + b"\r\n" + b"x" * 8192
        self.validation_logs = {1: bad_log}
        self.write_queue(self.still("Rejected", "bad.png"), self.still("Next", "ok.png"))

        with mock.patch.dict(os.environ, {"VK_LOADER_DEBUG": "warn"}):
            code, messages = self.invoke("run", "--validation", "--renderer", self.executable, self.plan)

        self.assertEqual(code, 1, messages)
        self.assertIn("undefined-storage-image", messages)
        self.assertIn(diagnostic.decode(), messages)
        self.assertIn("line 3", messages)
        self.assert_unpublished("bad.png")
        self.assert_published("ok.png", "deferred-raster")
        (retained,) = self.root.glob("render-validation-*/renderer.log")
        self.assertIn(str(retained), messages)
        self.assertEqual(retained.read_bytes(), bad_log)
        self.assertFalse(any(self.root.glob(".render-queue-*")))

    def test_validation_corpus_before_publication(self):
        controls = [*INVALID, "\r\n".join(BENIGN)]
        self.validation_logs = {i: (LAYERS + text).encode() for i, text in enumerate(controls, 1)}
        self.write_queue(*(self.still(f"Frame {n}", f"frame{n}.png") for n in self.validation_logs))
        code, messages = self.invoke("run", "--validation", "--renderer", self.executable, self.plan)
        self.assertEqual(code, 1, messages)
        for n, category in enumerate(INVALID.values(), 1):
            self.assertIn(f"{category} at line 3, byte ", messages)
            self.assert_unpublished(f"frame{n}.png")
        self.assert_published(f"frame{len(controls)}.png", "deferred-raster")

    def test_validation_requires_both_layers_and_successful_exit(self):
        self.validation_logs = {1: INSTANCE.encode(), 2: DEVICE.encode(), 3: b"Renderer initialized\n", 4: b""}
        self.fail_calls = {4, 5}
        self.write_queue(*(self.still(f"Frame {n}", f"frame{n}.png") for n in range(1, 7)))

        code, messages = self.invoke("run", "--validation", "--renderer", self.executable, self.plan)

        self.assertEqual(code, 1, messages)
        self.assertEqual(messages.count("Vulkan validation unavailable"), 4, messages)
        self.assertEqual(messages.count("renderer exited with status 19"), 2, messages)
        for n in range(1, 6):
            self.assert_unpublished(f"frame{n}.png")
        self.assert_published("frame6.png", "deferred-raster")
        self.assertEqual(len(list(self.root.glob("render-validation-*/renderer.log"))), 5)

    def test_relocated_cli_loads_sibling_helper_in_isolated_python(self):
        relocated = self.root / "installed tools"
        relocated.mkdir()
        for filename in ("render_queue.py", "vulkan_diagnostics.py", "renderer_launch_options.json"):
            shutil.copyfile(ROOT / "tools" / filename, relocated / filename)
        self.write_queue(self.still("Portable queue", "portable.png"))

        result = subprocess.run([self.executable, "-I", "-S", str(relocated / "render_queue.py"),
                                 "validate", str(self.plan)], cwd=self.root, capture_output=True, text=True,
                                timeout=15)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Validated 1 jobs", result.stdout)

        (relocated / "renderer_launch_options.json").unlink()
        result = subprocess.run([self.executable, "-I", "-S", str(relocated / "render_queue.py"),
                                 "validate", str(self.plan)], cwd=self.root, capture_output=True, text=True,
                                timeout=15)
        self.assertEqual(result.returncode, 2)
        self.assertIn("renderer_launch_options.json", result.stderr)

    def test_inconsistent_caller_rejected_before_launch_or_output_creation(self):
        self.write_queue(self.still("First job", "renders/first.png"))
        emit = render_queue.launch_argument

        def stale_caller(options, name, *args):
            return emit(options, "--window-width" if name == "--width" else name, *args)

        with mock.patch.object(render_queue, "launch_argument", side_effect=stale_caller):
            code, messages = self.run_queue()
        self.assertEqual(code, 2, messages)
        self.assertIn("--window-width", messages)
        self.assertEqual(self.calls, [])
        self.assertFalse((self.root / "renders").exists())

    def test_launch_options_reject_wrong_caller_values(self):
        options = render_queue.read_launch_options()
        for name, kind, value in (("--width", "uint", 1.5), ("--height", "uint", -1),
                                  ("--screenshot", "path", ""), ("--import-scale", "float", "1e55"),
                                  ("--fixed-dt", "float", "nan"), ("--fixed-dt", "float", "1e9999")):
            with self.subTest(name=name, value=value), self.assertRaisesRegex(ValueError, name):
                render_queue.launch_argument(options, name, kind, value)

    def test_launch_contract_preflights_every_job_against_local_description(self):
        self.write_queue(dict(self.still("First job", "renders/first.exr"), sampling={"taa": True}),
                         self.still("Second job", "renders/second.png", "path-tracing"))
        contract = self.root / "renderer_launch_options.json"
        for name, changes, expected_job in (
                ("--validation", {"arity": 1}, 1),
                ("--fixed-dt", {"type": "uint"}, 1),
                ("--height", {"maximum": 59}, 1),
                ("--taa", {"arity": 1}, 1),
                ("--no-taa", {"type": "uint"}, 2),
                ("--render-technique", {"choices": ["deferred-raster"]}, 2),
                ("--screenshot-viewport", {"name": "--viewport-only"}, 2)):
            with self.subTest(name=name):
                description = json.loads(render_queue.LAUNCH_OPTIONS.read_bytes())
                option = next(row for row in description["options"] if row["name"] == name)
                option.update(changes)
                contract.write_text(json.dumps(description), encoding="utf-8")
                with mock.patch.object(render_queue, "LAUNCH_OPTIONS", contract):
                    code, messages = self.invoke("run", "--validation", "--renderer", self.executable, self.plan)
                self.assertEqual(code, 2, messages)
                self.assertIn(f"job {expected_job}", messages)
                self.assertIn(name, messages)
                self.assertEqual(self.calls, [])
                self.assertFalse((self.root / "renders").exists())

    def test_invalid_launch_description_rejected_before_saving_queue(self):
        self.write_queue(self.still("Job", "output.png"))
        saved = self.root / "saved" / "queue.json"
        contract = self.root / "renderer_launch_options.json"
        description = json.loads(render_queue.LAUNCH_OPTIONS.read_bytes())
        for broken in (dict(description, version=True), dict(description, version=2),
                       dict(description, options=description["options"] * 2)):
            contract.write_text(json.dumps(broken), encoding="utf-8")
            with mock.patch.object(render_queue, "LAUNCH_OPTIONS", contract):
                code, messages = self.invoke("validate", self.plan, "--save-as", saved)
            self.assertEqual(code, 2, messages)
            self.assertIn("renderer_launch_options.json", messages)
            self.assertFalse(saved.parent.exists())

    def test_path_sample_count_sets_the_number_of_capture_frames(self):
        job = self.still("Path-traced still", "reference.exr", "path-tracing")
        job["sampling"] = {"samples": 9, "samplesPerFrame": 4, "bounces": 3, "seed": 29}
        self.write_queue(job)

        code, messages = self.run_queue()

        self.assertEqual(code, 0, messages)
        (command,) = self.calls
        self.assertEqual(command[command.index("--warmup-frames") + 1], "0")
        self.assertEqual(command[command.index("--capture-frame") + 1], "3")
        self.assert_published("reference.exr", "path-tracing")

    def test_preflight_leaves_existing_files_and_shared_destinations_unmodified(self):
        existing = self.root / "existing.capture.png"
        sidecar = existing.with_suffix(".telemetry.json")
        sidecar.write_text("existing receipt", encoding="utf-8")
        self.write_queue(self.still("Occupied", existing.name),
                         self.orbit("Conflicting turntable", "collision.png"),
                         self.still("Conflicting still", "collision.0002.png"),
                         self.still("Disjoint still", "valid.png"))

        code, messages = self.run_queue()

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 1, messages)
        self.assertEqual(sidecar.read_text(encoding="utf-8"), "existing receipt")
        self.assertFalse(existing.exists())
        self.assertFalse(Path(f"{existing}.capture.json").exists())
        for frame in range(1, 4):
            self.assert_unpublished(f"collision.{frame:04d}.png")
        self.assert_published("valid.png", "deferred-raster")

    def test_a_concurrent_image_is_preserved_and_staged_sidecars_roll_back(self):
        other_image = self.root / "race.png"
        self.concurrent_images[1] = other_image
        self.write_queue(self.still("Racing destination", other_image.name),
                         self.still("Independent destination", "independent.png"))

        code, messages = self.run_queue()

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 2)
        self.assertEqual(other_image.read_bytes(), b"concurrent output")
        self.assertFalse(Path(f"{other_image}.capture.json").exists())
        self.assertFalse(other_image.with_suffix(".telemetry.json").exists())
        self.assert_published("independent.png", "deferred-raster")

    def test_cancel_active_job_reaps_child_and_continues_queue(self):
        self.interrupt_calls = {2}
        self.write_queue(self.orbit("Cancelled turntable", "cancel.png"), self.still("Next job", "next.png"))

        code, messages = self.run_queue()

        self.assertEqual(code, 130, messages)
        self.assertEqual(len(self.calls), 3)
        self.assertEqual(len(self.interrupted_processes), 1)
        self.assertIsNotNone(self.interrupted_processes[0].returncode)
        self.assertFalse(self.child_images[1].exists())
        self.assert_published("cancel.0001.png", "forward-raster")
        self.assert_unpublished("cancel.0002.png")
        self.assert_unpublished("cancel.0003.png")
        self.assert_published("next.png", "deferred-raster")

    def test_a_successful_child_exit_needs_matching_capture_telemetry(self):
        self.wrong_size_calls = {1}
        self.write_queue(self.still("Bad receipt", "bad.png"), self.still("Valid receipt", "good.png"))

        code, messages = self.run_queue()

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 2)
        self.assert_unpublished("bad.png")
        self.assert_published("good.png", "deferred-raster")


    def test_malformed_json_receipt_fails_one_job_and_continues(self):
        self.invalid_shape_calls = {1}
        self.write_queue(self.still("Malformed receipt", "malformed.png"),
                         self.still("Valid receipt", "valid.png"))

        code, messages = self.run_queue()

        self.assertNotEqual(code, 0, messages)
        self.assertEqual(len(self.calls), 2)
        self.assert_unpublished("malformed.png")
        self.assert_published("valid.png", "deferred-raster")


if __name__ == "__main__":
    unittest.main()
