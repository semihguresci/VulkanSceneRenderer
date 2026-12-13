"""Exercise the offline dependency check in an isolated copy of the overlays."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


CMAKE_DIR = Path(__file__).resolve().parents[2] / "cmake"
CHECK = CMAKE_DIR / "CheckSelectedDependencies.cmake"


class SelectedOverlayTests(unittest.TestCase):
    cmake = "cmake"

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="selected ports ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.catalog = self.root / "selected-dependency-catalog.json"
        shutil.copyfile(CMAKE_DIR / self.catalog.name, self.catalog)
        for directory in ("notices", "vcpkg-overlay-ports"):
            shutil.copytree(CMAKE_DIR / directory, self.root / directory)
        self.ports = self.root / "vcpkg-overlay-ports"
        self.data = json.loads(self.catalog.read_bytes())
        self.rows = {row["name"]: row for row in self.data["libraries"]}

    def check(self, stale=None, *values):
        result = subprocess.run(
            [self.cmake, f"-DCATALOG={self.catalog.as_posix()}", "-P", str(CHECK)],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", errors="replace", timeout=30,
        )
        if stale is None:
            self.assertEqual(result.returncode, 0, result.stdout)
            return
        self.assertNotEqual(result.returncode, 0, result.stdout)
        for detail in (self.catalog.name, stale.relative_to(self.root).as_posix(), "expected", "actual", *values):
            self.assertIn(detail, result.stdout)

    def test_independent_manifest_disagrees(self):
        # A fixed external fixture. Do not construct this manifest from the catalog.
        path = self.ports / "fmt/vcpkg.json"
        path.write_bytes(b'{"name":"fmt","version":"0.0.0"}')
        self.check(path, self.rows["fmt"]["version"], "0.0.0")

    def test_ambiguous_snapshot_version(self):
        path = self.ports / "stb/vcpkg.json"
        manifest = json.loads(path.read_bytes())
        manifest["version"] = "0.0.0"
        path.write_text(json.dumps(manifest), encoding="utf-8")
        self.check(path, "version-date", "0.0.0")

    def test_source_pins_and_metadata(self):
        cases = [
            ("fmt/portfile.cmake", "sourceCommit", "f" * 40),
            ("entt/portfile.cmake", "archiveSha512", "e" * 128),
            ("tinyexr/portfile.cmake", "sourceRepository", "other/repository"),
            ("materialx/portfile.cmake", "pugiNoticeSourceSha256", "d" * 64),
            ("tinyexr/tinyexrConfig.cmake", "interfaceStatus", "legacy-cpp-stale"),
            ("tinygltf/tinygltfConfig.cmake", "headerApiFamily", "0.1.*"),
            ("tinygltf/tinygltfConfigVersion.cmake", "version", "0.1.0"),
            ("imgui/CMakeLists.txt", "version", "0.0.1"),
        ]
        for relative, field, wrong in cases:
            with self.subTest(relative=relative, field=field):
                path = self.ports / relative
                original = path.read_bytes()
                right = self.rows[path.parent.name][field]
                self.assertIn(right.encode(), original)
                path.write_bytes(original.replace(right.encode(), wrong.encode(), 1))
                self.check(path, right, wrong)
                path.write_bytes(original)

    def test_exported_glfw_version(self):
        path = self.ports / "imgui/CMakeLists.txt"
        right = self.rows["glfw3"]["version"]
        call = f"find_dependency(glfw3 {right}".encode()
        path.write_bytes(path.read_bytes().replace(call, b"find_dependency(glfw3 0.1.0"))
        self.check(path, right, "0.1.0")

    def test_shared_archive_receipt(self):
        path = self.ports / "active-libraries-common.cmake"
        path.write_bytes(path.read_bytes().replace(b"/zip/", b"/tar.gz/"))
        self.check(path, "/zip/", "/tar.gz/")

    def test_checked_in_payloads(self):
        for relative in ("tinygltf/json.hpp", "tinygltf/copyright", "tinyexr/copyright"):
            with self.subTest(relative=relative):
                path = self.ports / relative
                original = path.read_bytes()
                altered = original + b"altered\n"
                path.write_bytes(altered)
                self.check(path, hashlib.sha256(original).hexdigest(), hashlib.sha256(altered).hexdigest())
                path.write_bytes(original)

    def test_raw_header_rejects_line_ending_change(self):
        path = self.ports / "tinygltf/json.hpp"
        original = path.read_bytes()
        altered = original.replace(b"\r\n", b"\n")
        self.assertNotEqual(altered, original)
        path.write_bytes(altered)
        self.check(path, "raw", hashlib.sha256(original).hexdigest(), hashlib.sha256(altered).hexdigest())

    def test_no_hook_execution_or_ambiguous_source(self):
        path = self.ports / "fmt/portfile.cmake"
        original = path.read_bytes()
        call = next(line for line in original.splitlines() if line.startswith(b"container_active_source("))
        path.write_bytes(original + b'\nmessage(FATAL_ERROR "hook ran")\n# ' + call)
        self.check()
        repository = self.rows["fmt"]["sourceRepository"]
        path.write_bytes(original + b"\n" + call.replace(repository.encode(), b"other/fmt"))
        self.check(path, repository, "other/fmt")

    def test_controlled_update_and_restore(self):
        manifest = self.ports / "fmt/vcpkg.json"
        port = self.ports / "fmt/portfile.cmake"
        originals = {path: path.read_bytes() for path in (self.catalog, manifest, port)}
        self.check()
        row = self.rows["fmt"]
        previous = row.copy()
        prefix, patch = previous["version"].rsplit(".", 1)
        row["version"] = f"{prefix}.{int(patch) + 1}"
        row["notice"] = previous["notice"].replace(previous["version"], row["version"])
        row["sourceCommit"] = "a" * 40
        row["archiveSha512"] = hashlib.sha512(b"offline update fixture").hexdigest()
        self.catalog.write_text(json.dumps(self.data), encoding="utf-8")
        self.check(manifest, row["version"], previous["version"])
        manifest.write_bytes(originals[manifest].replace(previous["version"].encode(), row["version"].encode()))
        self.check(port, row["sourceCommit"], previous["sourceCommit"])
        updated = originals[port]
        for field in ("sourceCommit", "archiveSha512"):
            updated = updated.replace(previous[field].encode(), row[field].encode())
        port.write_bytes(updated)
        self.check()
        for path, contents in originals.items():
            path.write_bytes(contents)
        self.check()
        self.assertEqual({path: path.read_bytes() for path in originals}, originals)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", default="cmake")
    SelectedOverlayTests.cmake = parser.parse_args().cmake
    unittest.main(argv=[__file__])
