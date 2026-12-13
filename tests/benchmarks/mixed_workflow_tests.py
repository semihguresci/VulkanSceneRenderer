"""CPU controls for benchmark reports. Synthetic samples never qualify hardware."""

from contextlib import redirect_stdout
from copy import deepcopy
import io
import json
from pathlib import Path
import tempfile
import unittest

import mixed_workflow_benchmark as runner
import mixed_media
from mixed_workflow_stats import calibrate, compare, summarize


def observations(time_ms=10, fps=50, counts=None):
    return {
        "workload": {"cycles": 6, "warmupCycles": 1, "fixtureSha256": {"plan": "a" * 64}},
        "raw": {"source": "synthetic"},
        "metrics": {"frameMs": [time_ms] * 24, "framesPerSecond": [fps] * 6,
                    "idleAllocationCount": counts or [100] * 6},
        "quiescence": [{"cycle": n} for n in range(1, 7)], "unavailable": ["No physical residency"],
    }


def write_run(root, number, **kwargs):
    path = root / str(number) / "run.json"
    path.parent.mkdir()
    report = {
        "schema": "container.mixed-workflow-run", "version": 1, "status": "measured", "id": str(number),
        "qualification": {"index": "qualification/index.json", "sha256": "a" * 64},
        "configuration": {"cycles": 6, "mode": "Release", "validation": False,
                          "device": {"driverVersion": 123}, "options": {"video_decoder_enabled": False}},
        "subject": {"revision": "a" * 40, "shaderSha256": {"test.spv": "b" * 64}},
        "slices": {}, "unmeasured": {"media": "disabled"},
    }
    for name in ("rendering", "capture"):
        data = observations(**kwargs) if name == "rendering" else observations()
        samples = path.parent / f"{name}.json"
        runner.save(samples, data)
        report["slices"][name] = {"path": samples.name, "sha256": runner.sha256(samples),
                                  "summary": summarize(data, 6)}
    runner.save(path, report)
    return path


class WorkflowTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.inputs = [write_run(self.root, i) for i in range(3)]
        self.runs = [runner.read_run(path) for path in self.inputs]
        self.base = calibrate(self.runs, "first qualification", None)

    def cli(self, *args):
        with redirect_stdout(io.StringIO()):
            return runner.main(list(map(str, args)))

    def test_requires_independent_evidence_and_reason(self):
        for runs in (self.runs[:2], self.runs[:2] + [self.runs[1]]):
            with self.assertRaisesRegex(ValueError, "independent"):
                calibrate(runs, "candidate", None)
        with self.assertRaisesRegex(ValueError, "Explain"):
            calibrate(self.runs, "  ", None)
        with self.assertRaisesRegex(ValueError, "independent"):
            compare(self.base, self.runs[0])

    def test_prior_baseline_preserved(self):
        original, revised = self.root / "base.json", self.root / "new.json"
        runner.write_new(original, self.base)
        before = runner.sha256(original)
        arguments = ["calibrate", "--previous", original, "--reason", "changed compiler"]
        for path in self.inputs:
            arguments.extend(["--run", path])
        with self.assertRaises(FileExistsError):
            self.cli(*arguments, "--output", original)
        self.assertEqual(self.cli(*arguments, "--output", revised), 0)
        data = json.loads(revised.read_bytes())
        self.assertEqual((data["previous"]["sha256"], runner.sha256(original)), (before, before))
        self.assertEqual(data["reason"], "changed compiler")
        self.assertEqual(data["evidence"][0]["qualification"], self.runs[0]["qualification"])

    def test_perturbation_and_trends(self):
        for n, value, status in ((3, 10, "passed"), (4, 11.5, "warning"), (5, 15, "failed")):
            run = runner.read_run(write_run(self.root, n, time_ms=value))
            result = compare(self.base, run)
            self.assertEqual(result["status"], status)
            self.assertEqual(result["deltas"]["rendering.frameMs.p95"]["delta"], value - 10)
            self.assertNotIn("rendering.framesPerSecond.p95", result["deltas"])
        drift = runner.read_run(write_run(self.root, 6, fps=35, counts=list(range(100, 106))))
        result = compare(self.base, drift)
        self.assertEqual(set(result["failures"]), {"rendering.framesPerSecond.median",
                                                   "rendering.idleAllocationCount.max"})
        self.assertTrue(result["trends"]["rendering"]["idleAllocationCount"]["monotoneGrowth"])
        self.assertEqual(result["deltas"]["rendering.framesPerSecond.median"]["percent"], -30)

    def test_variance_changes_limit(self):
        noisy = runner.read_run(write_run(self.root, 3, time_ms=12))
        base = calibrate(self.runs[:2] + [noisy], "new measurements", None)
        key = "rendering.frameMs.median"
        self.assertEqual((base["budgets"][key]["warn"], base["budgets"][key]["fail"]), (14, 18))
        base["budgets"][key]["fail"] = 200
        with self.assertRaisesRegex(ValueError, "Recalibrate"):
            compare(base, self.runs[2])

    def test_explicit_build_change_never_bypasses_profile(self):
        run = runner.read_run(write_run(self.root, 3))
        run["subject"]["shaderSha256"]["test.spv"] = "c" * 64
        self.assertEqual(compare(self.base, run, " ")["status"], "incompatible")
        self.assertEqual(compare(self.base, run, "measure a shader optimization")["status"], "passed")
        with self.assertRaisesRegex(ValueError, "Incompatible"):
            calibrate(self.runs[:2] + [run], "mixed", None)
        for key in ("driver", "fixture", "availability"):
            changed = deepcopy(run)
            if key == "driver":
                changed["configuration"]["device"]["driverVersion"] += 1
            elif key == "fixture":
                changed["summary"]["rendering"]["workload"]["fixtureSha256"]["plan"] = "d" * 64
            else:
                changed["summary"]["capture"]["unavailable"].append("GPU unavailable")
            result = compare(self.base, changed, "new package")
            self.assertEqual(result["status"], "incompatible")
            self.assertTrue(result["differences"])

    def test_invalid_inputs_and_unsupported_metrics(self):
        for values in ([], [None], [float("nan")], [True], [-1], [float("inf")]):
            data = observations()
            data["metrics"]["frameMs"] = values
            with self.assertRaises(ValueError):
                summarize(data, 6)
        data = observations()
        data["quiescence"].pop()
        with self.assertRaisesRegex(ValueError, "checkpoints"):
            summarize(data, 6)

    def test_media_rejects_skipped_cases_and_replaced_dll(self):
        xml = self.root / "cases.xml"
        result = ('<testsuites failures="0" errors="0"><testsuite>'
                  '<testcase status="run" result="completed" classname="Decoder" name="Seek" time="0.015"/>'
                  '</testsuite></testsuites>')
        xml.write_text(result)
        self.assertEqual(mixed_media.case_times(xml, ["Decoder.Seek"]), {"Decoder.Seek": 15})
        xml.write_text(result.replace("completed", "skipped"))
        with self.assertRaises(RuntimeError):
            mixed_media.case_times(xml, ["Decoder.Seek"])
        dll = self.root / "avcodec-62.dll"
        dll.write_bytes(b"fixture")
        original = {dll.name: runner.sha256(dll)}
        mixed_media.check_runtime(self.root, original)
        dll.write_bytes(b"replacement")
        with self.assertRaises(RuntimeError):
            mixed_media.check_runtime(self.root, original)

    def test_compare_reports_missing_tampered_and_nonpassing_inputs(self):
        base, run = self.root / "baseline.json", write_run(self.root, 3, fps=30)

        def evaluate(name, status):
            dest = self.root / f"{name}.json"
            self.assertEqual(self.cli("compare", "--run", run, "--baseline", base, "--output", dest), 1)
            self.assertEqual(json.loads(dest.read_bytes())["status"], status)

        evaluate("missing", "missing")
        runner.write_new(base, self.base)
        evaluate("regression", "failed")
        report = json.loads(run.read_bytes())
        report["configuration"]["device"]["driverVersion"] += 1
        runner.save(run, report)
        evaluate("changed", "incompatible")
        report["configuration"]["options"]["video_decoder_enabled"] = True
        runner.save(run, report)
        evaluate("absent-media", "invalid")
        report["configuration"]["options"]["video_decoder_enabled"] = False
        runner.save(run, report)
        samples = run.parent / "rendering.json"
        runner.save(samples, observations())
        evaluate("tampered", "invalid")
        report["slices"]["rendering"]["sha256"] = runner.sha256(samples)
        runner.save(run, report)
        evaluate("stale-summary", "invalid")


if __name__ == "__main__":
    unittest.main()
