"""Verify the render queue hands off only complete, verified display frames."""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import render_queue


class RenderQueueVideoTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="queue-video-test-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.scene = self.root / "source.gltf"
        self.scene.write_bytes(b"fixture")
        self.plan = self.root / "jobs.json"
        self.executable = Path(sys.executable)
        self.calls = []
        self.encodes = []
        self.fail_capture_at = None
        self.capture_color = "sRGB"
        self.video_frames_written = None

    def job(self, output="orbit.png", video="inspect.mkv"):
        return {
            "name": output, "scene": self.scene.name, "renderer": "deferred-raster",
            "output": output, "width": 80, "height": 60,
            "orbit": {"target": [0, 0, 0], "radius": 4, "height": 1, "frames": 3},
            "video": {"output": video, "encoding": "ffv1Matroska",
                      "timeBase": {"numerator": 1, "denominator": 1000},
                      "frameRate": {"numerator": 25, "denominator": 1}},
        }

    def invoke(self, jobs, *flags):
        self.plan.write_text(json.dumps({"schemaVersion": 1, "jobs": jobs}), encoding="utf-8")
        output = io.StringIO()
        with (mock.patch.object(render_queue, "run_capture", side_effect=self.capture),
              mock.patch.object(render_queue, "run_renderer", side_effect=self.encode),
              redirect_stdout(output), redirect_stderr(output)):
            result = render_queue.main(list(map(str, (*flags, self.plan))))
        return result, output.getvalue()

    def run_queue(self, *jobs):
        return self.invoke(jobs, "run", "--renderer", self.executable)

    def capture(self, renderer, job, frame, staged, validation, check_cancel):
        check_cancel()
        self.calls.append((job.name, frame))
        if len(self.calls) == self.fail_capture_at:
            raise ValueError("fixture capture failed")
        staged.write_bytes(b"\x89PNG\r\n\x1a\nfixture")
        metadata, telemetry, _ = render_queue.capture_files(staged)
        metadata.write_text(json.dumps({"width": 80, "height": 60, "source": "viewport",
                                       "colorSpace": self.capture_color, "includesUi": False}), encoding="utf-8")
        telemetry.write_text(json.dumps({"resolution": [80, 60], "technique": "deferred-raster",
                                        "msaaSamples": 1, "taa": {"enabled": False}}), encoding="utf-8")
        render_queue.verify_capture(staged, job)

    def encode(self, renderer, command, log, check_cancel):
        check_cancel()
        self.assertEqual(command[:2], [str(renderer), "--export-video"])
        request = json.loads(Path(command[2]).read_bytes())
        manifest = json.loads(Path(request["input"]).read_bytes())
        for frame in manifest["frames"]:
            self.assertTrue(all(path.is_file() for path in render_queue.capture_files(Path(frame["path"]))))
        self.encodes.append((request, manifest))
        output = Path(request["output"])
        receipt, movie = render_queue.video_files(output)
        receipt.write_text(json.dumps({"framesWritten": len(manifest["frames"]) if self.video_frames_written is None
                                       else self.video_frames_written,
                                       "droppedQueueFrames": 0, "missingSourceFrames": 0,
                                       "stopReason": "complete", "includesUi": False}), encoding="utf-8")
        movie.write_bytes(b"fixture media")
        log.write_text("test exporter\n", encoding="utf-8")
        return 0

    def test_published_png_order_camera_angles_and_display_policy(self):
        code, messages = self.run_queue(self.job())
        self.assertEqual(code, 0, messages)
        ((request, manifest),) = self.encodes
        self.assertEqual(self.calls, [("orbit.png", 1), ("orbit.png", 2), ("orbit.png", 3)])
        self.assertEqual({key: request[key] for key in ("source", "timing", "orientation", "color", "includesUi")},
                         {"source": "renderQueue", "timing": "cfr", "orientation": "topLeft",
                          "color": "displaySrgb", "includesUi": False})
        self.assertEqual(manifest["timeBase"], {"numerator": 1, "denominator": 25})
        self.assertEqual([frame["tick"] for frame in manifest["frames"]], [0, 1, 2])
        self.assertEqual([frame["frameIndex"] for frame in manifest["frames"]], [1, 2, 3])
        self.assertEqual([Path(frame["path"]).name for frame in manifest["frames"]],
                         ["orbit.0001.png", "orbit.0002.png", "orbit.0003.png"])
        for index, frame in enumerate(manifest["frames"]):
            self.assertAlmostEqual(frame["angleDegrees"], index * 120)
            self.assertIs(frame["includesUi"], False)
        self.assertTrue((self.root / "inspect.mkv").exists())

    def test_h264_backend_override_reaches_the_encoder(self):
        job = self.job(video="inspect.mp4")
        job["video"].update(encoding="h264Mp4", encoderBackend="vulkan", encoderDevice=0)
        code, messages = self.run_queue(job)
        self.assertEqual(code, 0, messages)
        ((request, _),) = self.encodes
        self.assertEqual(request["encoderBackend"], "vulkan")
        self.assertEqual(request["encoderDevice"], 0)

    def test_invalid_backend_settings_are_rejected_before_rendering(self):
        for encoding, overrides, diagnostic in (
                ("ffv1Matroska", {"encoderBackend": "software"}, "only for h264Mp4"),
                ("h264Mp4", {"encoderBackend": "bad"}, "video.encoderBackend must be"),
                ("h264Mp4", {"encoderDevice": 0}, "video.encoderDevice requires"),
                ("h264Mp4", {"encoderBackend": "auto", "encoderDevice": 256}, "video.encoderDevice")):
            with self.subTest(encoding=encoding, overrides=overrides):
                job = self.job(video="inspect.mp4" if encoding == "h264Mp4" else "inspect.mkv")
                job["video"].update(encoding=encoding, **overrides)
                code, messages = self.run_queue(job)
                self.assertEqual(code, 2, messages)
                self.assertIn(diagnostic, messages)
                self.assertEqual(self.calls, [])
                self.assertEqual(self.encodes, [])

    def test_failed_or_non_display_capture_cannot_publish_video(self):
        self.fail_capture_at = 2
        code, messages = self.run_queue(self.job())
        self.assertEqual(code, 1, messages)
        self.assertEqual(self.encodes, [])
        self.assertTrue((self.root / "orbit.0001.png").exists())
        self.assertFalse((self.root / "orbit.0002.png").exists())
        self.assertFalse((self.root / "inspect.mkv").exists())
        self.capture_color = "linear-sRGB"
        code, messages = self.run_queue(self.job("wrong-color.png", "wrong-color.mkv"))
        self.assertEqual(code, 1, messages)
        self.assertEqual(self.encodes, [])
        self.assertFalse((self.root / "wrong-color.0001.png").exists())
        self.assertIn("display-referred", messages)

    def test_partial_encoder_receipt_does_not_report_success(self):
        self.video_frames_written = 2
        code, messages = self.run_queue(self.job())
        self.assertEqual(code, 1, messages)
        self.assertIn("did not publish the complete render queue", messages)
        self.assertNotIn("saved video:", messages)

    def test_existing_receipts_and_conflicting_jobs_prevent_capture(self):
        receipt = self.root / "inspect.mkv.video.json"
        receipt.write_bytes(b"unowned receipt")
        code, messages = self.run_queue(self.job(), self.job("second.png"))
        self.assertEqual(code, 1, messages)
        self.assertEqual(self.calls, [])
        self.assertEqual(self.encodes, [])
        self.assertEqual(receipt.read_bytes(), b"unowned receipt")
        self.assertIn("output is shared", messages)

    def test_validation_preserves_absolute_video_path_and_rejects_exr_video(self):
        copy = self.root / "rerun" / "saved.json"
        code, messages = self.invoke([self.job()], "validate", "--save-as", copy)
        self.assertEqual(code, 0, messages)
        self.assertEqual(Path(json.loads(copy.read_bytes())["jobs"][0]["video"]["output"]),
                         self.root / "inspect.mkv")
        code, messages = self.run_queue(self.job("linear.exr"))
        self.assertEqual(code, 2, messages)
        self.assertIn("requires PNG", messages)
        self.assertEqual(self.calls, [])


if __name__ == "__main__":
    unittest.main()
