"""CPU integration checks for the DDGI matrix's native runtime capture receipts."""

import contextlib
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from PIL import Image

import device_matrix_correctness as correctness
import ddgi_descriptor_runtime_regression as descriptor
import run_runtime as runtime


class ProbeAvailabilityTests(unittest.TestCase):
    @staticmethod
    def compact_probe(**overrides):
        raw = {"ddgi": {"enabled": True, "supported": True, "active": True, "paused": False,
                        "status": "DDGI active: asynchronous update in flight", "updateFrame": 7,
                        "updatedProbes": 0, "tracedRays": 0, "asyncActive": True,
                        "queueRoute": "dedicated", "asyncSubmittedUpdates": 8, "asyncPublishedUpdates": 7,
                        **overrides},
               "rayShadows": {"supported": False, "active": False}}
        return runtime.compact_frame(16, raw)

    def test_in_flight_async_frame_preserves_proof_of_completed_work(self):
        frame = self.compact_probe()
        correctness.check_available_probe(None, [frame])
        gi = frame["ddgi"]
        self.assertIs(gi["asyncActive"], True)
        self.assertEqual((gi["asyncSubmittedUpdates"], gi["asyncPublishedUpdates"]), (8, 7))

    def test_zero_batch_requires_prior_publication_and_one_outstanding_update(self):
        for case, overrides in (
            ("unpublished", {"asyncPublishedUpdates": 0, "asyncSubmittedUpdates": 1}),
            ("multiple outstanding", {"asyncSubmittedUpdates": 9}),
            ("finished", {"asyncSubmittedUpdates": 7}),
            ("no completed frame", {"updateFrame": 0}),
            ("paused", {"paused": True}),
            ("inactive", {"active": False}),
            ("serialized", {"asyncActive": False, "queueRoute": "serialized",
                            "asyncSubmittedUpdates": 0, "asyncPublishedUpdates": 0}),
            ("probes without rays", {"updatedProbes": 1}),
            ("rays without probes", {"tracedRays": 1}),
        ):
            with self.subTest(case=case), self.assertRaises(AssertionError):
                correctness.check_available_probe(None, [self.compact_probe(**overrides)])

    def test_active_serialized_frame_with_work_still_qualifies(self):
        frame = self.compact_probe(updatedProbes=8, tracedRays=1024, asyncActive=False, queueRoute="serialized",
                                   asyncSubmittedUpdates=0, asyncPublishedUpdates=0,
                                   status="DDGI active: bounded world-space probe volumes")
        correctness.check_available_probe(None, [frame])

    def test_unavailable_raster_with_no_work_still_qualifies_as_fallback(self):
        frame = self.compact_probe(supported=False, active=False, updateFrame=0, asyncActive=False,
                                   queueRoute="serialized", asyncSubmittedUpdates=0, asyncPublishedUpdates=0,
                                   status=correctness.FORCED_NO_RAY_QUERY_REASON)
        correctness.check_available_probe(None, [frame])


class AdaptiveHeadroomFallbackTests(unittest.TestCase):
    reason = "DDGI fallback: Ray surface buffers exceed current memory heap headroom"

    @classmethod
    def state(cls, **overrides):
        return {"ddgi": {
            "enabled": True, "supported": True, "active": False, "paused": False,
            "status": cls.reason, "updateFrame": 0, "updatedProbes": 0, "tracedRays": 0,
            "firstProbe": 0, "nextProbe": 0, "selectedProbes": [],
            "asyncActive": False, "queueRoute": "serialized", "graphicsQueueFamily": 0,
            "asyncSubmittedUpdates": 0, "asyncPublishedUpdates": 0,
            "settings": {"asyncCompute": True}, **overrides},
            "rayShadows": {"supported": True, "active": False}}

    def test_supported_device_can_report_verified_headroom_fallback(self):
        for route, family in (("serialized", None), ("same-family", 0), ("dedicated", 2)):
            with self.subTest(route=route):
                state = self.state(queueRoute=route, asyncActive=family is not None, asyncQueueFamily=family)
                correctness.check_available_probe(None, [state])
                self.assertEqual(correctness.check_fallback(state, forced_off=False), self.reason)
                self.assertEqual(correctness.check_route(state["ddgi"], "auto")["actual"], route)
                self.assertIs(state["ddgi"]["supported"], True)
                with self.assertRaises(AssertionError):
                    correctness.check_fallback(state, forced_off=True)

    def test_headroom_reason_does_not_hide_work_or_an_inconsistent_state(self):
        mutations = (
            ("unknown reason", {"status": "DDGI fallback: unknown problem"}),
            ("capability reason on supported device", {"status": correctness.FORCED_NO_RAY_QUERY_REASON}),
            ("headroom reason on unsupported device", {"supported": False}),
            ("blank reason", {"status": " "}),
            ("disabled", {"enabled": False}),
            ("active", {"active": True}),
            ("paused", {"paused": True}),
            ("updated probes", {"updatedProbes": 1}),
            ("traced rays", {"tracedRays": 128}),
            ("completed update", {"updateFrame": 1}),
            ("async queue marked active with a serialized route", {"asyncActive": True}),
            ("async submitted", {"asyncSubmittedUpdates": 1}),
            ("async published", {"asyncPublishedUpdates": 1}),
        )
        for label, overrides in mutations:
            state = self.state(**overrides)
            for name, check in (
                ("availability", lambda: correctness.check_available_probe(None, [state])),
                ("fallback", lambda: correctness.check_fallback(state, forced_off=False)),
            ):
                with self.subTest(state=label, validator=name), self.assertRaises(AssertionError):
                    check()

    def test_mixed_active_and_headroom_limited_engines_preserve_partial_coverage(self):
        for limited in correctness.queues.TECHNIQUES:
            with self.subTest(limited=limited), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                renderer = root / "renderer"
                renderer.write_bytes(b"fixture")
                calls = []

                def capture(case, _renderer, _output, environment, _timeout, _revision,
                            report, _check_layers, *, frame_check):
                    calls.append(case.name)
                    forced = "--no-ray-query" in case.extra
                    state = self.state()
                    gi = state["ddgi"]
                    if forced:
                        # The six-frame forced sequence has its own focused regression.
                        gi.update(supported=False, status=correctness.FORCED_NO_RAY_QUERY_REASON)
                        state["rayShadows"]["supported"] = False
                    elif case.technique != limited:
                        gi.update(active=True, updatedProbes=8, tracedRays=1024, updateFrame=1,
                                  status="DDGI active: bounded world-space probe volumes")
                    else:
                        gi.update(asyncActive=True, queueRoute="dedicated", asyncQueueFamily=2)
                    if not forced:
                        frame_check(case, [state])
                    record = {"name": case.name, "technique": case.technique, "passed": True}
                    report["cases"].append(record)
                    return record, state

                with (patch.object(correctness, "validation_layer", return_value=(None, {}, lambda _: None)),
                      patch.object(correctness.run_glass, "runtime_shader_hashes", return_value={}),
                      patch.object(correctness, "runtime_case", side_effect=capture),
                      patch.object(correctness, "run_native_cases") as native_cases):
                    report = correctness.run_correctness(renderer, root / "results", "verified", root)

                self.assertEqual(report["status"], "partial", report.get("failure"))
                self.assertTrue(report["passed"], report.get("failure"))
                self.assertTrue(report["nativeDdgiSupported"])
                native_cases.assert_not_called()
                availability = report["nativeAvailability"]
                self.assertEqual(set(availability), set(correctness.queues.TECHNIQUES))
                for technique, entry in availability.items():
                    self.assertIs(entry["supported"], True)
                    self.assertIs(entry["active"], technique != limited)
                self.assertEqual(availability[limited]["fallbackReason"], self.reason)
                self.assertIn(f"native-fallback-{limited}", calls)
                self.assertTrue(report["unsupported"], "Partial coverage needs an explicit untested-work reason")
                saved = correctness.read_json(root / "results" / "correctness-results.json")
                self.assertEqual(saved, report)


class DescriptorBoundaryTests(unittest.TestCase):
    def setUp(self):
        self.limit = 4143
        device = {
            "index": 0,
            "identity": {"deviceName": "Example Adapter", "vendorId": 0x1002, "deviceId": 0x1234,
                         "apiVersion": 4210693, "driverVersion": 12345},
            "features": {"timelineSemaphore": True, "rayQuery": True},
            "queueFamilies": [
                {"index": 0, "queueCount": 2, "queueFlags": ["QUEUE_GRAPHICS_BIT", "QUEUE_COMPUTE_BIT"],
                 "presentSupport": True},
                {"index": 1, "queueCount": 1, "queueFlags": ["QUEUE_COMPUTE_BIT"], "presentSupport": False},
            ],
        }
        self.profiled = {"devices": [dict(device, limits={"maxPerStageResources": self.limit})]}
        self.physical = {"devices": [dict(device, limits={"maxPerStageResources": 8192})]}
        self.state = {
            "gpu": "Example Adapter", "vendorId": 0x1002, "deviceId": 0x1234,
            "vulkanApiVersion": 4210693, "driverVersion": 12345,
            "rayShadows": {"supported": True},
            "ddgi": {"enabled": True, "supported": True, "active": True, "paused": False,
                     "status": "DDGI active: asynchronous update in flight", "updateFrame": 7,
                     "updatedProbes": 0, "tracedRays": 0, "asyncActive": True,
                     "queueRoute": "dedicated", "graphicsQueueFamily": 0, "asyncQueueFamily": 1,
                     "asyncSubmittedUpdates": 8, "asyncPublishedUpdates": 7,
                     "settings": {"asyncCompute": True}},
        }

    def test_exact_limit_accepts_published_history_with_an_update_in_flight(self):
        result = descriptor.check_case(self.state, self.profiled, self.limit, stock_inventory=self.physical)
        self.assertEqual(result["maxPerStageResources"], 4143)
        self.assertEqual(result["tracedRays"], 0)
        self.assertEqual(result["queue"]["actual"], "dedicated")
        self.assertEqual(result["queue"]["asyncFamily"], 1)
        self.assertEqual(result["queue"]["asyncPublishedUpdates"], 7)

    def test_exact_limit_rejects_an_update_in_flight_without_prior_publication(self):
        self.state["ddgi"].update(updateFrame=0, asyncSubmittedUpdates=1, asyncPublishedUpdates=0,
                                  status="DDGI waiting: asynchronous update in flight")
        with self.assertRaises(AssertionError):
            descriptor.check_case(self.state, self.profiled, self.limit, stock_inventory=self.physical)

    def test_exact_limit_requires_ddgi_support(self):
        gi = self.state["ddgi"]
        gi.update(supported=False, active=False, updateFrame=0, asyncActive=False, queueRoute="serialized",
                  asyncSubmittedUpdates=0, asyncPublishedUpdates=0, status="DDGI unavailable: test capability")
        del gi["asyncQueueFamily"]
        with self.assertRaisesRegex(AssertionError, "exact required resource limit did not permit DDGI updates"):
            descriptor.check_case(self.state, self.profiled, self.limit)

    def test_exact_limit_rejects_a_queue_that_differs_from_inventory(self):
        self.state["ddgi"].update(updatedProbes=8, tracedRays=1024, queueRoute="same-family", asyncQueueFamily=0)
        with self.assertRaisesRegex(AssertionError, "expected dedicated queue family 1"):
            descriptor.check_case(self.state, self.profiled, self.limit, stock_inventory=self.physical)

    def test_exact_limit_requires_current_work_when_serialized(self):
        gi = self.state["ddgi"]
        gi.update(updatedProbes=8, tracedRays=1024, asyncActive=False, queueRoute="serialized",
                  asyncSubmittedUpdates=0, asyncPublishedUpdates=0, status="DDGI active: bounded world-space probe volumes")
        del gi["asyncQueueFamily"]
        result = descriptor.check_case(self.state, self.profiled, self.limit)
        self.assertEqual(result["tracedRays"], 1024)
        gi.update(updatedProbes=0, tracedRays=0)
        with self.assertRaises(AssertionError):
            descriptor.check_case(self.state, self.profiled, self.limit)


class RuntimeCaptureReceiptTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.output = Path(temporary.name)
        self.case = next(case for case in runtime.make_cases(runtime.write_inputs(self.output), False)
                         if case.name == "cornell-dynamic")
        self.paths = list(runtime.capture_paths(self.case, self.output))
        self.report = {"cases": [], "captures": [], "captureSha256": {}}
        self.png = self.png_fixture(contrast=True)
        self.flat_png = self.png_fixture(contrast=False)

    @staticmethod
    def png_fixture(*, contrast):
        image = Image.new("RGB", (8, 8), (8, 24, 80))
        if contrast:
            image.paste((40, 24, 80), (0, 0, 4, 4))
        encoded = io.BytesIO()
        image.save(encoded, format="PNG")
        return encoded.getvalue()

    def capture(self, *, damaged_frame=None, flat_frame=None, mismatched_sidecar_frame=None, before_launch=None):
        expected_frames = []

        def invoke(*_args, **_kwargs):
            if before_launch:
                before_launch()
            for frame, image, telemetry in self.paths:
                png = self.flat_png if frame == flat_frame else self.png
                image.write_bytes(b"\x89PNG\r\n\x1a\n" if frame == damaged_frame else png)
                case = self.case
                state = {
                    "build": {"configuration": "Release", "revision": "fixture-revision"},
                    "validationEnabled": True, "resolution": [8, 8], "technique": case.technique,
                    "ddgi": {
                        "enabled": True, "supported": True, "active": True, "status": "Running",
                        "updatedProbes": case.probes_per_frame, "tracedRays": case.probes_per_frame * 128,
                        "updateFrame": frame, "firstProbe": ((frame - 1) * case.probes_per_frame) % case.probe_count,
                        "nextProbe": (frame * case.probes_per_frame) % case.probe_count,
                        "contentEpoch": 1 if frame <= 20 else 2 if frame <= 41 else 3,
                        "refreshRemainingProbes": 0,
                    },
                    "taa": {"enabled": True, "submittedFrame": frame, "epoch": 1},
                    "rayShadows": {"generation": 1 if frame <= 41 else 2},
                }
                telemetry.write_text(json.dumps(state), encoding="utf-8")
                metadata = {"schemaVersion": 1, "build": state["build"], "width": 8, "height": 8,
                            "source": "window", "includesUi": False, "displayMode": 0, "colorSpace": "sRGB"}
                if frame == mismatched_sidecar_frame:
                    metadata["build"] = dict(state["build"], configuration="Debug")
                Path(f"{image}.capture.json").write_text(json.dumps(metadata), encoding="utf-8")
                expected_frames.append(runtime.compact_frame(frame, state))
            return SimpleNamespace(returncode=0, stdout="", stderr="")

        # Keep the real frame checks, artifact readers and PNG contrast checks.
        # Only process execution and the native loader insertion check are stubbed.
        with patch.object(runtime.subprocess, "run", side_effect=invoke), contextlib.redirect_stdout(io.StringIO()):
            record, state = correctness.runtime_case(
                self.case, self.output / "renderer", self.output, {}, 1, "fixture-revision", self.report,
                lambda _log: None)
        return record, state, expected_frames

    def test_complete_dynamic_sequence_preserves_runtime_receipt(self):
        record, state, expected_frames = self.capture()
        self.assertTrue(record["passed"], record["failures"])
        self.assertEqual(record["returnCode"], 0)
        self.assertEqual(record["name"], "cornell-dynamic")
        self.assertEqual(len(expected_frames), 60)
        self.assertEqual(record["frames"], expected_frames)
        runtime.check_frames(self.case, record["frames"])
        self.assertEqual(state["ddgi"]["updateFrame"], 60)
        self.assertEqual(self.report["cases"], [record])
        self.assertEqual(self.report["captures"], [str(path) for _, _, path in self.paths])
        self.assertEqual(len(self.report["captureSha256"]), 3 * len(self.paths))

    def test_damaged_intermediate_png_fails_with_valid_final_image_and_telemetry(self):
        image = self.paths[11][1]
        with self.assertRaises(RuntimeError) as error:
            self.capture(damaged_frame=12)
        self.assertIn(str(image), str(error.exception))
        self.assertFalse(self.report["cases"][0]["passed"])
        with Image.open(self.paths[-1][1]) as final_image:
            final_image.load()
            self.assertEqual(final_image.size, (8, 8))

    def test_solid_tinted_final_png_fails_with_valid_telemetry(self):
        frame, image, _ = self.paths[-1]
        with self.assertRaisesRegex(RuntimeError, f"frame {frame}, got a flat image") as error:
            self.capture(flat_frame=frame)
        self.assertIn(str(image), str(error.exception))
        self.assertFalse(self.report["cases"][0]["passed"])

    def test_solid_tinted_intermediate_png_fails_with_valid_final_image(self):
        frame, image, _ = self.paths[11]
        with self.assertRaisesRegex(RuntimeError, f"frame {frame}, got a flat image") as error:
            self.capture(flat_frame=frame)
        self.assertIn(str(image), str(error.exception))
        self.assertFalse(self.report["cases"][0]["passed"])
        self.assertEqual(self.paths[-1][1].read_bytes(), self.png)

    def test_runtime_removes_only_its_stale_images_telemetry_and_sidecars(self):
        stale = [path for _, image, telemetry in self.paths
                 for path in (image, telemetry, Path(f"{image}.capture.json"))]
        for path in stale:
            path.write_bytes(b"stale artifact")
        unrelated = self.output / "unrelated.png.capture.json"
        unrelated.write_bytes(b"keep")

        def before_launch():
            self.assertEqual([str(path) for path in stale if path.exists()], [])
            self.assertEqual(unrelated.read_bytes(), b"keep")

        record, _, _ = self.capture(before_launch=before_launch)
        self.assertTrue(record["passed"], record["failures"])
        self.assertEqual(unrelated.read_bytes(), b"keep")

    def test_intermediate_sidecar_build_mismatch_fails_despite_matching_revision(self):
        sidecar = Path(f"{self.paths[11][1]}.capture.json")
        with self.assertRaises(RuntimeError) as error:
            self.capture(mismatched_sidecar_frame=12)
        self.assertIn(str(sidecar), str(error.exception))
        self.assertFalse(self.report["cases"][0]["passed"])


if __name__ == "__main__":
    unittest.main()
