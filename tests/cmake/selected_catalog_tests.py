"""Offline contract tests for catalog loading, selected headers and merged receipts."""

import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


CMAKE_DIR = Path(__file__).resolve().parents[2] / "cmake"


def digest(data):
    return hashlib.sha256(data).hexdigest()


class SelectedCatalogTests(unittest.TestCase):
    cmake = "cmake"

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="selected catalog ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.catalog = self.root / "selected-dependency-catalog.json"
        self.data = json.loads((CMAKE_DIR / self.catalog.name).read_bytes())
        self.rows = {row["name"]: row for row in self.data["libraries"]}
        shutil.copytree(CMAKE_DIR / "notices", self.root / "notices")
        self.licenses = self.root / "third_party_licenses"
        self.licenses.mkdir()
        self.output = self.licenses / "index.json"

    def check(self, command="", error=None):
        self.catalog.write_bytes(json.dumps(self.data).encode())
        script = self.root / "check.cmake"
        script.write_text(
            'cmake_minimum_required(VERSION 3.23)\n'
            f'include("{CMAKE_DIR.as_posix()}/MergeSelectedDependencyIndices.cmake")\n'
            f'{command}\n', encoding="utf-8",
        )
        result = subprocess.run(
            [self.cmake, f"-DCATALOG={self.catalog.as_posix()}", "-P", str(script)],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", errors="replace", timeout=30,
        )
        if error is None:
            self.assertEqual(result.returncode, 0, result.stdout)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(error, " ".join(result.stdout.split()))

    def test_schema_and_selection(self):
        for obj, key, invalid, error in (
            (self.data, "version", 2, "unsupported catalog"),
            (self.data, "version", "1", "unsupported catalog"),
            (self.data["libraries"], 1, self.data["libraries"][0], "duplicate library"),
            (self.rows["fmt"], "role", "development", "runtime role"),
            (self.rows["fmt"], "archiveSha512", "e" * 127, "invalid archiveSha512"),
            (self.rows["fmt"], "noticeSha256", "z" * 64, "invalid noticeSha256"),
            (self.rows["fmt"], "noticePolicy", "text", "hash policies"),
            (self.rows["fmt"], "notice", "../fmt.txt", "versioned basename"),
            (self.rows["fmt"], "headerApiFamily", "0.*", "header API family"),
            (self.rows["stb"], "sourceCommit", "e" * 40, "inconsistent snapshot"),
            (self.rows["stb"], "target", "stb::typo", "header-only adapter"),
            (self.rows["tinyexr"], "interfaceStatus", "release", "interface and header"),
            (self.rows["entt"]["headers"][0], "path", "include/../abc", "invalid header path"),
            (self.rows["entt"]["headers"][0], "sha256", "abc", "invalid sha256"),
            (self.rows["entt"], "headers", [], "missing header pins"),
        ):
            with self.subTest(key=key, error=error):
                old = obj[key]
                obj[key] = invalid
                self.check(error=error)
                obj[key] = old
        del self.rows["fmt"]["target"]
        self.check(error="expected exactly these fields")

    def test_installed_header_family(self):
        row = self.rows["tinygltf"]
        stale = f'{row["interfaceStatus"]} (header family 0.1.*)'
        self.check(f'container_check_selected_compatibility(tinygltf "{row["version"]}" "{stale}")',
                   "Wrong selected tinygltf release/interface metadata")

    def test_embedded_fonts(self):
        (self.root / self.rows["imgui"]["supplement"]).write_bytes(b"edited")
        self.check(error="embedded-font supplement SHA256 mismatch")

    def test_selected_prefix(self):
        path = self.root / "test.hpp"
        path.write_bytes(b"line\r\n")
        pin = {"path": path.name, "sha256": digest(b"line\n")}
        for name in ("entt", "stb"):
            self.rows[name]["headers"] = [pin]
        self.check('container_check_selected_headers(entt ".")')
        self.check('container_check_selected_headers(stb ".")', "raw SHA256")
        path.unlink()
        self.check('container_check_selected_headers(entt ".")', "Missing selected entt payload")

    def fixture(self):
        # Use local notice bytes independent of a vcpkg installation. Preserve
        # CRLF in the staged files for both normalized upstream pins.
        entries = []
        for name, row in self.rows.items():
            source = f"{name}\n".encode()
            row["noticeSha256"] = digest(source)
            staged = source.replace(b"\n", b"\r\n") if name in ("entt", "nlohmann-json") else source
            if name == "imgui":
                staged += b"\n" + (self.root / row["supplement"]).read_bytes().replace(b"\r\n", b"\n")
                row["stagedSha256"] = digest(staged)
            (self.licenses / row["notice"]).write_bytes(staged)
            entry = {k: v for k, v in row.items() if k != "headers"}
            if name != "stb":
                entry["releaseVersion"] = row["version"]
            entries.append(dict(entry, sha256=digest(staged)))
        return entries

    def merge(self, entries, error=None, *, runtime_only=False):
        (self.root / "part.json").write_bytes(json.dumps({"libraries": entries}).encode())
        profile = 'set(CONTAINER_RUNTIME_ONLY ON)\n' if runtime_only else ''
        self.check(profile + 'container_merge_selected_dependency_indices("third_party_licenses/index.json" "part.json")',
                   error)

    def test_complete_reproducible_receipt(self):
        entries = self.fixture()
        self.merge(entries)
        first = self.output.read_bytes()
        self.assertEqual(json.loads(first), {
            "schema": "container.selected-dependencies", "version": 1,
            "catalogSha256": digest(self.catalog.read_bytes()), "libraries": entries,
        })
        self.merge(entries)
        self.assertEqual(self.output.read_bytes(), first)

    def test_runtime_profile_excludes_only_desktop_packages(self):
        manifest = json.loads((CMAKE_DIR.parent / "vcpkg.json").read_bytes())
        self.assertTrue({"desktop", "renderer", "vulkan-context"}.issubset(manifest["default-features"]))
        desktop = {item if isinstance(item, str) else item["name"]
                   for item in manifest["features"]["desktop"]["dependencies"]}
        self.assertEqual(desktop, {"glfw3", "imgui"})
        for dependencies in (manifest["dependencies"], manifest["features"]["renderer"]["dependencies"],
                             manifest["features"]["vulkan-context"]["dependencies"]):
            self.assertTrue(desktop.isdisjoint(item if isinstance(item, str) else item["name"]
                                               for item in dependencies))

        entries = self.fixture()
        runtime = [row for row in entries if row["name"] not in desktop]
        self.merge(runtime, runtime_only=True)
        receipt = json.loads(self.output.read_bytes())
        self.assertEqual(receipt["libraries"], runtime)
        self.assertEqual(receipt["catalogSha256"], digest(self.catalog.read_bytes()))
        self.merge(runtime, "incomplete")
        self.merge(runtime[:-1], "incomplete", runtime_only=True)
        for row in entries:
            if row["name"] in desktop:
                self.merge(runtime + [row], "Unexpected selected", runtime_only=True)

    def test_invalid_fragments(self):
        entries = self.fixture()
        self.merge(entries[:-1], "incomplete")
        self.merge(entries + entries[:1], "Duplicate selected")
        for field, value, error in (
            ("name", "unknown", "Unexpected selected"),
            ("version", "0.0.0", "provenance differs"),
            ("sourceCommit", "a" * 40, "provenance differs"),
            ("notice", "../outside.txt", "relative basename"),
            ("sha256", "b" * 64, "notice hash mismatch"),
        ):
            with self.subTest(field=field):
                altered = deepcopy(entries)
                altered[0][field] = value
                self.merge(altered, error)

    def test_changed_notice_with_matching_fragment_hash(self):
        for name in ("fmt", "entt", "imgui"):
            with self.subTest(name=name):
                entries = self.fixture()
                row = next(item for item in entries if item["name"] == name)
                (self.licenses / row["notice"]).write_bytes(b"replacement")
                row["sha256"] = digest(b"replacement")
                self.merge(entries, "notice differs from the catalog")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", default="cmake")
    SelectedCatalogTests.cmake = parser.parse_args().cmake
    unittest.main(argv=[__file__])
