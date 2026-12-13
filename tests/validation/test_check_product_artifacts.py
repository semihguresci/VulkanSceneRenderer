"""CPU-only controls for the final renderer artifact check."""

import contextlib
import hashlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest

from check_product_artifacts import main, verify


REVISION = "ab" * 20
SPIRV = struct.pack("<5I", 0x07230203, 0x00010600, 0, 1, 0)


class ProductArtifactsTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.build = Path(temp.name) / "build with spaces"
        self.runtime = self.build / "Release"
        self.exe = self.runtime / "VulkanSceneRenderer.exe"
        self.inventory = self.build / "product-artifacts/Release/inventory.txt"
        self.identity = self.build / "release_identity/Release/renderer.json"
        self.revision = self.build / "src/RendererBuildRevision.txt"
        for path in (self.exe, self.inventory, self.identity, self.revision):
            path.parent.mkdir(parents=True)
        self.exe.write_bytes(b"test renderer")
        self.revision.write_text(REVISION, encoding="utf-8")
        self.metadata = {"schema": "container.windows-renderer-build-identity", "version": 1,
                         "catalogSha256": hashlib.sha256((Path(__file__).resolve().parents[2] /
                             "cmake/selected-dependency-catalog.json").read_bytes()).hexdigest(),
                         "configuration": "Release", "revision": REVISION,
                         "sha256": hashlib.sha256(self.exe.read_bytes()).hexdigest()}
        self.identity.write_text(json.dumps(self.metadata), encoding="utf-8")
        self.inventory.write_text("Release/VulkanSceneRenderer.exe\nspv_shaders/a.vert.spv\n"
                                  "spv_shaders/b.frag.spv\n", encoding="utf-8")
        for root in (self.build, self.runtime):
            (root / "spv_shaders").mkdir()
            for name in ("a.vert.spv", "b.frag.spv", "old.spv"):
                (root / "spv_shaders" / name).write_bytes(SPIRV)

    def test_receipt_and_failed_rerun(self):
        evidence = self.build / "results/artifacts.json"
        args = ["--build", str(self.build), "--config", "Release", "--expected-revision", REVISION,
                "--evidence", str(evidence)]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(args), 0)
        receipt = json.loads(evidence.read_text(encoding="utf-8"))
        self.assertEqual(receipt["status"], "passed")
        self.assertEqual(receipt["revision"], REVISION)
        self.assertEqual(receipt["renderer"]["sha256"], self.metadata["sha256"])
        self.assertEqual(receipt["shaderCount"], 2)
        self.assertEqual(receipt["shaderBytes"], 2 * len(SPIRV))
        self.assertEqual(receipt["shaders"][0]["sha256"], hashlib.sha256(SPIRV).hexdigest())
        self.assertEqual(receipt["shaders"][0]["stagedPath"], "Release/spv_shaders/a.vert.spv")

        # A stale root executable must not mask a missing final multi-config product.
        self.exe.rename(self.build / self.exe.name)
        with contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(main(args), 1)
        self.assertIn(self.exe.name, errors.getvalue())
        self.assertEqual(json.loads(evidence.read_text(encoding="utf-8"))["status"], "failed")

    def test_missing_empty_and_malformed_outputs(self):
        for path in (self.exe, self.inventory, self.identity, self.build / "spv_shaders/a.vert.spv",
                     self.runtime / "spv_shaders/b.frag.spv"):
            with self.subTest(path=path):
                original = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(RuntimeError, f"Missing artifact: .*{path.name}"):
                    verify(self.build, "Release")
                path.touch()
                with self.assertRaisesRegex(RuntimeError, f"Empty artifact: .*{path.name}"):
                    verify(self.build, "Release")
                path.write_bytes(original)
        shader = self.build / "spv_shaders/a.vert.spv"
        for data in (b"not a module" * 2, SPIRV[:4], SPIRV + b"x"):
            shader.write_bytes(data)
            with self.assertRaisesRegex(RuntimeError, "Invalid SPIR-V.*a.vert.spv"):
                verify(self.build, "Release")

    def test_stale_staged_shader(self):
        (self.runtime / "spv_shaders/a.vert.spv").write_bytes(SPIRV + bytes(4))
        with self.assertRaisesRegex(RuntimeError, "Staged shader .*a.vert.spv differs"):
            verify(self.build, "Release")

    def test_invalid_inventory(self):
        for lines in ("", "spv_shaders/a.vert.spv\n" * 2, "spv_shaders/../other.spv\n", "a.txt\n"):
            with self.subTest(lines=lines):
                self.inventory.write_text("Release/VulkanSceneRenderer.exe\n" + lines, encoding="utf-8")
                with self.assertRaises(RuntimeError):
                    verify(self.build, "Release")

    def test_build_identity_binds_renderer_to_source_and_config(self):
        for field in ("configuration", "revision", "sha256", "catalogSha256"):
            with self.subTest(field=field):
                self.identity.write_text(json.dumps({**self.metadata, field: "stale"}), encoding="utf-8")
                with self.assertRaisesRegex(RuntimeError, f"{field} mismatch"):
                    verify(self.build, "Release")

    def test_local_changes_preserve_revision_check(self):
        dirty = REVISION + "-dirty"
        self.revision.write_text(dirty, encoding="utf-8")
        self.identity.write_text(json.dumps({**self.metadata, "revision": dirty}), encoding="utf-8")
        self.assertEqual(verify(self.build, "Release", REVISION)["revision"], dirty)
        with self.assertRaisesRegex(RuntimeError, "does not match"):
            verify(self.build, "Release", "cd" * 20)
        self.revision.write_text("unknown", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "Invalid source revision"):
            verify(self.build, "Release")

    def test_single_config_non_windows(self):
        self.exe.rename(self.build / "VulkanSceneRenderer")
        self.inventory.write_text("VulkanSceneRenderer\nspv_shaders/a.vert.spv\n", encoding="utf-8")
        result = verify(self.build, "Release")
        self.assertNotIn("buildIdentity", result["renderer"])
        self.assertNotIn("stagedPath", result["shaders"][0])


if __name__ == "__main__":
    unittest.main()
