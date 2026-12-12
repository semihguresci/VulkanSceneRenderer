"""Exercise validation at the capture runners' process boundaries without a GPU."""

from importlib.util import find_spec
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

from vulkan_validation_cases import BENIGN, INVALID, LAYERS


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
import bim_sensor_camera_runtime_regression as bim
import gltf_sensor_camera_runtime_regression as gltf
import headless_sensor_camera_runtime_regression as headless
import keyboard_review_windows_runtime_regression as keyboard
import review_project_windows_runtime_regression as review
import sensor_capture_recipe_regression as recipe
from display_capture_test_support import capture_environment


CLEAN = LAYERS + "\r\n".join(BENIGN)
LONG_HAZARD = "WRITE_AFTER_WRITE " + "." * 85000 + " hazard"


class VulkanRunnerTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name).resolve()
        self.renderer = self.work / "renderer"
        self.model = self.work / "model.gltf"
        self.camera = self.work / "camera.json"

    def invoke(self, launch, payload, status=0):
        def child(command, *, env, stdout, stderr, **kwargs):
            self.assertIn("--validation", command)
            self.assertEqual(stderr, subprocess.STDOUT)
            self.assertEqual(env["VK_LAYER_SETTINGS_PATH"], str(self.work))
            self.assertEqual(set(env["VK_LOADER_DEBUG"].split(",")), {"warn", "layer"})
            # A native child writes bytes even when the parent opened a text file.
            getattr(stdout, "buffer", stdout).write(payload.encode("utf-8"))
            process = Mock(returncode=status)
            process.wait.return_value = status
            return process

        with (patch.dict(os.environ, VK_LOADER_DEBUG="warn"),
              patch.object(subprocess, "run", child), patch.object(subprocess, "Popen", child)):
            return launch()

    def check_rejections(self, launch):
        for message, category in (*INVALID.items(), (LONG_HAZARD, "synchronization")):
            with self.subTest(message=message[:80]):
                with self.assertRaises(ValueError) as error:
                    self.invoke(launch, LAYERS + message)
                self.assertIn(category + " at line 3, byte ", str(error.exception))
                self.assertIn(".log", str(error.exception))
        instance, device = LAYERS.splitlines()
        for present, missing in ((instance, "device"), (device, "instance")):
            with self.subTest(missing=missing), self.assertRaisesRegex(ValueError, missing):
                self.invoke(launch, present)
        for payload in ("", CLEAN):
            with self.subTest(clean_log=bool(payload)), self.assertRaisesRegex(RuntimeError, r"\.log"):
                self.invoke(launch, payload, status=17)

    def gltf_capture(self, failure=None):
        return gltf.capture(self.renderer, self.work, self.model, self.work / "labels.json",
                            self.camera, "gltf", failure=failure)

    def bim_capture(self, failure=None):
        return bim.capture(self.renderer, self.work, self.work / "model.ifc", self.camera,
                           self.work / "bim", log_name="bim.log", failure=failure)

    def headless_capture(self, failure=None):
        args = headless.capture_args(self.model, self.work / "labels.json", self.camera,
                                     self.work / "offscreen", headless=True)
        return headless.run_renderer(self.renderer, self.work / "headless.log", args,
                                     headless.child_environment(self.work, True), failure=bool(failure))

    def test_sensor_cameras(self):
        for capture in (self.gltf_capture, self.bim_capture, self.headless_capture):
            with self.subTest(camera=capture.__name__):
                self.check_rejections(capture)
                self.invoke(capture, CLEAN)

    def test_expected_rejections_may_precede_vulkan_but_still_reject_diagnostics(self):
        for capture in (self.gltf_capture, self.bim_capture, self.headless_capture):
            with self.subTest(camera=capture.__name__):
                def reject():
                    return capture(failure="stale")

                self.invoke(reject, "stale", status=1)
                with self.assertRaises(RuntimeError):
                    self.invoke(reject, "stale", status=0)
                with self.assertRaises(ValueError):
                    self.invoke(reject, "stale\n" + next(iter(INVALID)), status=1)

    def test_review_capture_and_editor_shutdown(self):
        def release():
            return review.release_capture(self.renderer, self.work, capture_environment(self.work),
                                          ["--validation"], self.work / "project", self.work / "resaved")

        def close_editor():
            editor = keyboard.Editor(self.renderer, self.work)
            with patch.object(editor, "command"):
                editor.close()

        (self.work / "reopened-review.png").touch()
        (self.work / "reopened-review.telemetry.json").write_bytes(b"{}")
        for launch in (release, close_editor):
            with self.subTest(launch=launch.__name__):
                self.check_rejections(launch)
                self.invoke(launch, CLEAN)

    def test_recipe_validates_before_reading_dataset(self):
        def capture():
            return recipe.native_capture(self.work, "sample", self.renderer, self.work / "recipe.json",
                                         {"sampleId": "part:0"}, self.work / "sample")

        self.check_rejections(capture)
        with self.assertRaisesRegex(FileNotFoundError, r"dataset\.json"):
            self.invoke(capture, CLEAN)

    @unittest.skipUnless(find_spec("PIL"), "Display grading requires Pillow")
    def test_display_grade_validates_before_reading_image(self):
        import display_grade_runtime_regression as grade

        def capture():
            return grade.capture(self.renderer, self.work, self.model, "forward-raster", "case", [])

        self.check_rejections(capture)
        with patch.object(grade, "RECORDS", []), self.assertRaisesRegex(FileNotFoundError, r"\.png"):
            self.invoke(capture, CLEAN)

    @unittest.skipUnless(find_spec("PIL") and find_spec("numpy"), "Material runners require Pillow and NumPy")
    def test_materials_validate_before_checking_capture_artifacts(self):
        import gltf_extended_materials_runtime_regression as materials
        import gltf_extended_materials_ddgi_runtime_regression as ddgi

        fixtures = {"asset": {"path": str(self.model)}}
        case = {"name": "case", "fixture": "asset", "lighting": "environment", "intensity": 4}

        def raster():
            return materials.launch(self.renderer, self.work, case, fixtures, "deferred-raster", [], 10)

        def indirect():
            return ddgi.capture(self.renderer, self.work, case, {"fixtures": fixtures},
                                "deferred-raster", 10, {"attempts": []})

        for launch in (raster, indirect):
            with self.subTest(launch=launch.__name__):
                self.check_rejections(launch)
                with self.assertRaisesRegex(RuntimeError, "Missing fresh"):
                    self.invoke(launch, CLEAN)


if __name__ == "__main__":
    unittest.main()
