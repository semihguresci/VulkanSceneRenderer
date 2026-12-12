"""Check validation before publishing calibrated samples, using a CPU-only child process."""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from vulkan_validation_cases import BENIGN, INVALID, LAYERS


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import run_sensor_capture_batch as batch
import run_sensor_capture_recipe as recipe


ACTIVE_LAYERS = LAYERS.encode()
FAKE_RENDERER = """
import json, os, sys
from pathlib import Path

assert "--validation" in sys.argv and "layer" in os.environ["VK_LOADER_DEBUG"]
dataset = Path(sys.argv[sys.argv.index("--sensor-output") + 1])
labels = Path(sys.argv[sys.argv.index("--sensor-gltf-labels") + 1]).read_bytes()
dataset.mkdir()
(dataset / "labels.json").write_bytes(labels)
(dataset / "frame-00000000.json").write_text("{}")
(dataset / "frame-00000000.exr").write_bytes(b"fixture")
(dataset / "dataset.json").write_text(json.dumps({
    "schema": "container.sensor-camera-dataset", "version": 2, "sourceKind": "gltf",
    "frameCount": 1, "labels": "labels.json", "sceneSource": json.loads(labels)["source"],
    "materialVariantIndex": None, "normals": {},
    "build": {"revision": "fixture", "configuration": "test", "compiler": "test"},
}))
sys.stderr.buffer.write(Path(sys.argv[1]).read_bytes())
sys.exit(int(sys.argv[2]))
"""


class SensorValidationTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name).resolve()
        self.log = self.work / "child.log"
        self.recipe = ROOT / "examples/dataset/capture.json"

    def invoke(self, output, payload, *, action="capture-sample", status=0):
        self.log.write_bytes(payload)
        renderer_args = recipe.renderer_args

        def fake_child(*args):
            command = renderer_args(*args)
            return [command[0], "-c", FAKE_RENDERER, str(self.log), str(status), *command[1:]]

        single = action == "capture-sample"
        entry = recipe.main if single else batch.main
        args = [action, str(self.recipe)]
        if single:
            args.append("assembly:0")
        args.extend(["--renderer", sys.executable, "--output", str(output), "--validation"])
        stdout, stderr = io.BytesIO(), io.StringIO()
        with (patch.object(recipe, "renderer_args", side_effect=fake_child),
              patch.object(tempfile, "tempdir", str(self.work)),
              patch.dict(os.environ, VK_LOADER_DEBUG="warn"),
              io.TextIOWrapper(stdout, encoding="utf-8", write_through=True) as console,
              redirect_stdout(console), redirect_stderr(stderr)):
            code = entry(args)
            return code, stdout.getvalue(), stderr.getvalue()

    def test_validation_corpus_before_publication(self):
        for action in ("capture-sample", "run"):
            for index, (message, category) in enumerate(INVALID.items()):
                with self.subTest(action=action, message=message):
                    output = self.work / f"{action}-{index}"
                    code, _, error = self.invoke(output, (LAYERS + message).encode(), action=action)
                    self.assertEqual(code, 1, error)
                    if action == "run":
                        progress = json.loads((output / "progress.json").read_bytes())
                        error = progress["diagnostic"]["message"]
                        self.assertEqual(progress["completed"], 0)
                    else:
                        self.assertFalse(output.exists())
                    self.assertIn(f"{category} at line 3, byte ", error)
            output = self.work / f"{action}-clean"
            code, _, error = self.invoke(output, (LAYERS + "\r\n".join(BENIGN)).encode(), action=action)
            self.assertEqual(code, 0, error)

    def test_single_sample_requires_active_clean_validation_and_successful_exit(self):
        output = self.work / "sample"
        for payload, status, expected in (
            (ACTIVE_LAYERS + b"\xff Undefined-Value-StorageImage-FormatMismatch-ImageView\n", 0, "undefined-storage-image"),
            (ACTIVE_LAYERS.splitlines()[0], 0, "Vulkan validation unavailable"),
            (ACTIVE_LAYERS, 17, "renderer exited with status 17"),
        ):
            with self.subTest(expected=expected):
                code, stdout, stderr = self.invoke(output, payload, status=status)
                self.assertEqual(code, 1, stderr)
                self.assertIn(expected, stderr)
                self.assertIn(payload, stdout)
                self.assertFalse(output.exists())
                retained = list(self.work.glob("sensor-capture-*.log"))
                self.assertEqual(len(retained), 1, stderr)
                self.assertIn(str(retained[0]), stderr)
                self.assertEqual(retained[0].read_bytes(), payload)
                retained[0].unlink()
        code, stdout, stderr = self.invoke(output, ACTIVE_LAYERS + b"Renderer initialized")
        self.assertEqual(code, 0, stderr)
        self.assertIn(ACTIVE_LAYERS + b"Renderer initialized", stdout)
        self.assertTrue((output / "sample.json").is_file())
        self.assertFalse(list(self.work.glob("sensor-capture-*.log")))

    def test_failed_batch_keeps_log_and_resumes_without_a_published_sample(self):
        output = self.work / "batch"
        payload = ACTIVE_LAYERS + b"READ_AFTER_WRITE " + b"." * 131072 + b" synchronization hazard\n"
        code, _, stderr = self.invoke(output, payload, action="run")
        self.assertEqual(code, 1, stderr)
        progress = json.loads((output / "progress.json").read_bytes())
        self.assertEqual((progress["state"], progress["completed"]), ("failed", 0))
        diagnostic = progress["diagnostic"]
        self.assertIn("synchronization", diagnostic["message"])
        self.assertIn("line 3", diagnostic["message"])
        self.assertEqual((output / diagnostic["log"]).read_bytes(), payload)
        sample = batch.sample_path(output, "assembly:0")
        self.assertFalse(sample.exists())
        code, _, stderr = self.invoke(output, ACTIVE_LAYERS, action="resume")
        self.assertEqual(code, 0, stderr)
        self.assertTrue((sample / "sample.json").is_file())


if __name__ == "__main__":
    unittest.main()
