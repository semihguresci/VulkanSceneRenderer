"""CPU-only expectations for the Vulkan diagnostics shared by captures and regressions."""

import io
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tests" / "validation"))
import display_capture_test_support as display
import render_queue
import run_sensor_capture_recipe as recipe
from vulkan_diagnostics import scan, validation_environment
from vulkan_validation_cases import BENIGN, DEVICE, INSTANCE, INVALID, LAYERS


class VulkanDiagnosticTests(unittest.TestCase):
    def test_text_and_file_verdicts(self):
        with tempfile.TemporaryDirectory() as work:
            log = Path(work) / "renderer.log"
            for message in (*INVALID, *BENIGN):
                with self.subTest(message=message):
                    contents = LAYERS + message
                    log.write_bytes(contents.encode())
                    category = INVALID.get(message)
                    self.assertEqual(display.validation_log_error(contents), bool(category))
                    for tool in (render_queue, recipe):
                        failure = tool.validation_failure(log, require_layers=True)
                        if category:
                            self.assertIn(category + " at line 3, byte ", failure)
                        else:
                            self.assertIsNone(failure)

    def test_chunk_boundaries_and_original_byte_positions(self):
        for message in (*INVALID, *BENIGN):
            payload = (LAYERS.encode() + b"\xff\xfe " + message.encode() + b"\r\n" + b"." * 320)
            for size in (1, 2, 7, 31, 256, 257, 389, 65536):
                with self.subTest(message=message, size=size):
                    report = scan(io.BytesIO(payload), chunk_size=size)
                    self.assertTrue(report.instance_layer and report.device_layer)
                    if message in INVALID:
                        self.assertEqual(report.first.category, INVALID[message])
                        self.assertEqual(report.first.line, 3)
                        self.assertGreaterEqual(report.first.column, 4)
                    else:
                        self.assertIsNone(report.first)

    def test_long_lines_and_late_layer_evidence(self):
        class LimitedReader(io.BytesIO):
            def read(self, size=-1):
                if not 0 < size <= 65536:
                    raise AssertionError(f"unbounded read of {size} bytes")
                return super().read(size)

        prefix = b"x" * (65536 - 3) + b" "
        reader = LimitedReader(prefix + b"READ_AFTER_WRITE " + b"-" * 500000 + b" hazard\r" + LAYERS.encode())
        report = scan(reader)
        self.assertTrue(report.instance_layer and report.device_layer)
        self.assertEqual((report.first.category, report.first.line, report.first.column),
                         ("synchronization", 1, len(prefix) + 1))
        self.assertIn("READ_AFTER_WRITE", report.first.message)
        self.assertIn("hazard", report.first.message)
        benign = prefix + b"WRITE_AFTER_WRITE " + b"-" * 500000 + b"\rhazard"
        self.assertIsNone(scan(LimitedReader(benign)).first)

    def test_first_error_is_actionable(self):
        report = scan(io.BytesIO(b"ok\r\n\xff\xfe Validation Error: invalid image\nVUID-elsewhere"))
        self.assertEqual((report.first.line, report.first.column), (2, 4))
        self.assertEqual(report.first.message, "Validation Error: invalid image")
        self.assertIn("validation-error", report.failure(require_layers=True))
        self.assertIn("validation unavailable", report.failure(require_layers=True))

    def test_validation_must_actually_run(self):
        for evidence, missing in (("", "instance and device"), (DEVICE, "instance"), (INSTANCE, "device")):
            report = scan(io.BytesIO(evidence.encode()))
            self.assertIsNone(report.failure())
            self.assertIn(missing, report.failure(require_layers=True))
        self.assertIsNone(scan(io.BytesIO(LAYERS.encode())).failure(require_layers=True))
        with patch.dict(os.environ, VK_LOADER_DEBUG="warn,error"):
            self.assertEqual(validation_environment()["VK_LOADER_DEBUG"], "warn,error,layer")
            self.assertEqual(os.environ["VK_LOADER_DEBUG"], "warn,error")


if __name__ == "__main__":
    unittest.main()
