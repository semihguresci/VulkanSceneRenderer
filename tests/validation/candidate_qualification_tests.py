"""CPU contract checks for mixed project qualification. No renderer or GPU needed."""

from copy import deepcopy
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import qualify_candidate as profile


class CandidateChecks(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name).resolve()
        self.root = self.work / "relocated ZIP runtime"
        self.root.mkdir()
        self.revision = "e" * 40
        self.shader = "spv_shaders/opaque.frag.spv"
        self.info = {"configuration": "Release", "source_commit": self.revision,
                     "selected_dependency_catalog_sha256": "c" * 64,
                     "runtime_sha256": {profile.RENDERER: "a" * 64, self.shader: "b" * 64}}
        self.product = {
            "schema": "container.product-artifacts", "version": 1, "configuration": "Release",
            "revision": self.revision, "renderer": {"path": "Release/" + profile.RENDERER, "sha256": "a" * 64,
                                                     "buildIdentity": {"catalogSha256": "c" * 64}},
            "shaders": [{"path": self.shader, "sha256": "b" * 64}], "shaderCount": 1,
        }
        self.candidate = profile.Candidate(self.work, self.root, self.info, self.work / "ffmpeg.exe")
        self.candidate.renderer.touch()
        self.state = {key: key for key in profile.DEVICE}
        self.state["build"] = {"configuration": "Release", "revision": self.revision}

    def test_reject_mixed_build_artifacts(self):
        profile.verify_product(self.info, self.product)
        for key in ("revision", "configuration", "renderer", "catalog", "shader", "missing", "extra", "repeated"):
            with self.subTest(key=key):
                product, info = deepcopy(self.product), deepcopy(self.info)
                if key in ("revision", "configuration"):
                    product[key] = "wrong"
                elif key == "renderer":
                    product[key]["sha256"] = "0" * 64
                elif key == "catalog":
                    info["selected_dependency_catalog_sha256"] = "0" * 64
                elif key == "shader":
                    product["shaders"][0]["sha256"] = "0" * 64
                elif key == "missing":
                    del info["runtime_sha256"][self.shader]
                elif key == "extra":
                    info["runtime_sha256"]["spv_shaders/stale.comp.spv"] = "9" * 64
                else:
                    product["shaders"] *= 2
                with self.assertRaises(RuntimeError):
                    profile.verify_product(info, product)

    def simulate(self, candidate, work, *, omit="", skip="", second=None):
        for name in profile.JOURNEYS["rendering"][1]:
            if name == omit:
                continue
            with candidate.step(name, "wall.bim", "deferred-raster"):
                if name == "render-plan-fixture":
                    for file in ("wall.bim", "recipe.json"):
                        path = work / file
                        path.write_text(file, encoding="utf-8")
                        candidate.fixture(path)
                elif name.startswith("render-") and name != skip:
                    candidate.observe_launch("subprocess.Popen", (None, f'"{candidate.renderer}" --hidden'))
                    state = second if second and name.endswith("linear") else self.state
                    profile.save(work / (name + ".telemetry.json"), state)
        return {"capabilities": {"raster": "supported"}}

    def test_complete_replay_and_unknown_launch(self):
        row = self.candidate.journey("rendering", self.simulate)
        self.assertEqual(row["telemetryFiles"], 2)
        self.assertEqual(row["sha256"], profile.sha256(self.work / row["receipt"]))
        development = self.work / profile.RENDERER
        development.touch()
        with self.assertRaisesRegex(RuntimeError, "Unexpected executable"):
            with self.candidate.step("wrong", "wall.bim", "forward-raster"):
                self.candidate.observe_launch("subprocess.Popen", (str(development), "ignored"))

    def test_missing_operation(self):
        with self.assertRaisesRegex(RuntimeError, "out-of-order"):
            self.candidate.journey("rendering", lambda c, w: self.simulate(c, w, omit="verify-plan-linear"))

    def test_skip_is_not_success(self):
        with self.assertRaisesRegex(RuntimeError, "did not launch"):
            self.candidate.journey("rendering", lambda c, w: self.simulate(c, w, skip="render-plan-linear"))

    def test_wrong_device(self):
        with self.assertRaisesRegex(RuntimeError, "Mixed renderer"):
            self.candidate.journey("rendering", lambda c, w: self.simulate(c, w, second=self.state | {"gpu": "other"}))

    def test_dirty_revision(self):
        self.state["build"]["revision"] += "-dirty"
        with self.assertRaisesRegex(RuntimeError, "Invalid device or build"):
            self.candidate.journey("rendering", self.simulate)

    def test_failed_step_keeps_diagnostics(self):
        def fail(candidate, work):
            with candidate.step("author", "wall.ifc", "deferred-raster"):
                (work / "native.log").touch()
                raise RuntimeError("pick failed")

        with self.assertRaisesRegex(RuntimeError, "pick failed"):
            self.candidate.journey("review", fail)
        receipt = json.loads((self.work / "review/receipt.json").read_bytes())
        self.assertEqual(receipt["status"], "failed")
        step, = receipt["steps"]
        self.assertEqual((step["operation"], step["source"], step["backend"], step["artifacts"]),
                         ("author", "wall.ifc", "deferred-raster", ["native.log"]))

    def test_empty_profile_fails_and_cannot_reuse_output(self):
        args = SimpleNamespace(output=self.work / "run")
        with patch.object(profile, "qualify"):
            with self.assertRaisesRegex(RuntimeError, "did not complete"):
                profile.execute(args)
            with self.assertRaises(FileExistsError):
                profile.execute(args)
        index = json.loads((args.output / "index.json").read_bytes())
        self.assertEqual(index["status"], "failed")
        self.assertTrue((args.output / index["diagnostics"]).is_file())

    def test_isolate_development_environment(self):
        with patch.dict(os.environ, {"CONTAINER_CAPTURE_RENDERER": "wrong", "VK_DRIVER_FILES": "wrong",
                                     "VK_LAYER_PATH": "validation", "VK_LOADER_DEBUG": "none"}):
            with profile.validation_environment(self.work):
                self.assertNotIn("CONTAINER_CAPTURE_RENDERER", os.environ)
                self.assertNotIn("VK_DRIVER_FILES", os.environ)
                self.assertEqual(os.environ["VK_LAYER_PATH"], "validation")
                self.assertEqual(os.environ["VK_LOADER_DEBUG"], "layer")
            self.assertEqual(os.environ["CONTAINER_CAPTURE_RENDERER"], "wrong")


if __name__ == "__main__":
    unittest.main()
