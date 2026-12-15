"""Exercise the native read-only validator with portable CPU-only projects."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


FIXTURES = Path(__file__).resolve().parents[1] / "fixtures/measurement"
GUID = "2AAAAAAAAAAAAAAAAAAAAA"
IDENTITY = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]


def fingerprint(path):
    data = path.read_bytes()
    return {"sha256": hashlib.sha256(data).hexdigest(), "byteSize": len(data)}


def mixed_project(folder):
    assets = folder / "assets"
    assets.mkdir(parents=True)
    gltf = json.loads((FIXTURES / "ruler-metres.gltf").read_bytes())
    buffer = gltf["buffers"][0]
    (assets / "ruler.bin").write_bytes(base64.b64decode(buffer["uri"].split(",")[1]))
    buffer["uri"] = "ruler.bin"
    (assets / "ruler.gltf").write_text(json.dumps(gltf), encoding="utf-8")
    ifc = (FIXTURES / "ruler-millimetres.ifc").read_bytes()
    (assets / "east.ifc").write_bytes(ifc)
    (assets / "west.ifc").write_bytes(ifc.replace(b"Anchor B", b"West B"))
    (folder / "notes.bcfzip").write_bytes(b"annotation fixture")

    def source(key, name, kind, scale):
        return {"key": key, "kind": kind, "path": f"assets/{name}", "fingerprint": fingerprint(assets / name),
                "importScale": 1.0, "metresPerSourceUnit": scale, "placementTranslation": [0, 0, 0],
                "placementMatrix": None, "gltfScene": None, "dependencies": []}

    primary = source("primary", "ruler.gltf", "primaryGltf", 1.0)
    primary["dependencies"] = [{"path": "ruler.bin", "fingerprint": fingerprint(assets / "ruler.bin")}]
    east = source("east", "east.ifc", "bimModel", .001)
    west = source("west", "west.ifc", "bimModel", .001)
    west["placementTranslation"] = [5.0, 0, 0]
    return {"format": "VulkanSceneRendererReviewProject", "version": 3, "sources": [primary, east, west],
            "viewpointXml": "", "viewpointStateXml": "", "annotationPaths": ["notes.bcfzip"], "measurements": [],
            "selection": {"sourceKey": "east", "fingerprint": east["fingerprint"], "ifcGuid": GUID,
                          "ifcSourceId": "", "gltfSourceNode": None, "gltfPrimitive": None,
                          "gltfInstance": None, "gltfScene": None}}


def add_camera_and_attachment(project, folder):
    session = folder / "recordings/session.json"
    session.parent.mkdir()
    session.write_bytes(b"{}")
    asset = {"id": "run", "kind": "cameraSession", "path": "recordings/session.json",
             "fingerprint": fingerprint(session), "dependencies": [], "metresPerSourceUnit": None,
             "gltfScene": None, "width": 0, "height": 0}
    # The selection and the attachment share a GUID, but refer to different IFC sources.
    attachment = {"instance": None, "sourceKey": "west", "revision": project["sources"][2]["fingerprint"],
                  "occurrence": GUID, "fallbackWorld": IDENTITY}
    note = {"id": 1, "name": "West note", "kind": "note", "visible": True, "parent": None, "asset": None,
            "localTransform": IDENTITY, "vertices": [], "text": "Check clearance", "dimensions": [1, 1],
            "attachment": attachment}
    tile = {"id": 1, "source": "archive", "asset": "run", "robotId": "robot", "cameraId": "north",
            "positionNs": 9_007_199_254_740_993, "followSession": False, "speed": 1, "holdLastFrameAtEnd": True}
    project.update(version=14, inspectionChecks=[], explosionViews=[], assemblyParts=[],
                   sceneObjects={"assets": [asset], "nodes": [note]},
                   cameraLayout={"tiles": [tile], "sessionAsset": "run", "pinnedTile": 1, "columns": 1,
                                 "visible": True, "sessionPositionNs": 0, "sessionSpeed": 1, "capturePolicy": "operatorUi"})
    return attachment


class ValidatorTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.file = self.root / "original/coordination.vsrproject"
        self.project = mixed_project(self.file.parent)
        self.env = os.environ.copy()
        self.env.pop("CONTAINER_TRUSTED_METADATA", None)

    def save(self):
        self.file.write_text(json.dumps(self.project), encoding="utf-8")

    def snapshot(self):
        # Also catch an atomic replacement or rewrite with byte-identical content.
        entries = {}
        for path in self.root.rglob("*"):
            info = path.stat()
            entries[path.relative_to(self.root)] = (info.st_ino, info.st_mtime_ns,
                                                    fingerprint(path) if path.is_file() else None)
        return entries

    def check(self, code, *, inspect=False, phase=None, pointer=None, trusted_env=False, flags=()):
        before = self.snapshot()
        cmd = [self.validator, *flags, *(["--inspect-local"] if inspect else []), self.file]
        env = dict(self.env, CONTAINER_TRUSTED_METADATA="1") if trusted_env else self.env
        result = subprocess.run(cmd, cwd=self.root, capture_output=True, timeout=30, env=env)
        self.assertEqual(self.snapshot(), before, "validator modified the project tree")
        self.assertEqual(result.returncode, code, (result.stdout, result.stderr))
        report = json.loads(result.stdout)
        self.assertEqual(report["schema"], "container.review-project-validation")
        self.assertEqual(report["version"], 1)
        self.assertIs(report["manifestValid"], code in (0, 1))
        self.assertIs(report["inspected"], inspect and code in (0, 1))
        self.assertTrue(report["projectVersion"] is None or type(report["projectVersion"]) is int)
        if report["manifestValid"]:
            self.assertEqual(report["projectVersion"], self.project["version"])
        if not report["inspected"]:
            self.assertEqual(report["checks"], [])
        if code == 0:
            self.assertEqual(report["diagnostics"], [])
        else:
            self.assertTrue(report["diagnostics"], report)
            for diagnostic in report["diagnostics"]:
                self.assertEqual(diagnostic["phase"], phase or "dependency", diagnostic)
                self.assertTrue(diagnostic["message"].strip())
                location = diagnostic["pointer"]
                self.assertTrue(location == "" or location.startswith("/"), diagnostic)
                if pointer is not None:
                    self.assertTrue(location == pointer or location.startswith(pointer + "/"), diagnostic)
        for row in report["checks"]:
            if not row["pointer"].endswith("/attachment") and not row["pointer"].startswith(
                    ("/takeoff/revisions/", "/coordinationChecks/")):
                self.assertTrue(row["path"], row)
        checks = {row["pointer"]: row["status"] for row in report["checks"]}
        self.assertEqual(len(checks), len(report["checks"]))
        return checks

    def test_usage_and_missing_input(self):
        result = subprocess.run([self.validator], cwd=self.root, capture_output=True, timeout=30, env=self.env)
        self.assertEqual(result.returncode, 64)
        self.check(3, phase="input")

    def test_legacy_and_relocated_mixed_units(self):
        self.project["version"] = 1
        del self.project["measurements"]
        self.save()
        self.check(0)
        self.project.update(version=3, measurements=[])
        self.save()
        moved = self.file.parent.rename(self.root / "moved project")
        self.file = moved / self.file.name
        self.assertEqual(self.check(0, inspect=True), {
            "/sources/0": "identical", "/sources/1": "identical", "/sources/2": "identical",
            "/annotationPaths/0": "available"})

    def test_structure_failures(self):
        self.file.write_bytes(b'{"version":')
        self.check(2, phase="structure")
        self.file.write_bytes(json.dumps(self.project).encode() + b'\0trailing bytes')
        self.check(2, phase="structure")
        self.check(2, phase="structure", trusted_env=True)
        # Duplicate a nested name in the wire bytes so a last-key-wins parser would accept the file.
        duplicate = json.dumps(self.project).replace('"sha256":', '"sha256": "shadow", "sha256":', 1)
        self.file.write_text(duplicate, encoding="utf-8")
        self.check(2, phase="structure")
        self.check(2, phase="structure", trusted_env=True)
        self.project["version"] = 17
        self.save()
        self.check(2, phase="structure", pointer="/version")

    def test_takeoff_retains_removed_and_revised_inputs(self):
        add_camera_and_attachment(self.project, self.file.parent)
        product = {"sourceKey": "east", "sourceId": "#40", "guid": GUID}
        record = {"definition": {"set": "Qto_WallBaseQuantities", "name": "NetVolume", "kind": "volume",
                                 "grouping": "storey", "filter": "wall", "selected": [product]},
                  "revisions": [{"sourceKey": "east", "fingerprint": self.project["sources"][1]["fingerprint"]}],
                  "occurrences": [product], "unresolved": []}
        self.project["takeoff"] = record
        self.save()
        self.check(2, phase="structure")  # v14 cannot contain a takeoff
        self.project["version"] = 15
        self.save()
        self.assertEqual(self.check(0, inspect=True)["/takeoff/revisions/0"], "identical")
        # A recorded revision can differ from the current input without corrupting the manifest.
        self.project["sources"][1]["fingerprint"] = self.project["sources"][2]["fingerprint"]
        self.project["sources"][1]["path"] = self.project["sources"][2]["path"]
        self.save()
        self.assertEqual(self.check(1, inspect=True)["/takeoff/revisions/0"], "changed")
        self.project["selection"] = None
        del self.project["sources"][1]
        self.save()
        self.check(0)
        self.assertEqual(self.check(1, inspect=True)["/takeoff/revisions/0"], "unresolved")
        record["occurrences"].append(product)
        self.save()
        self.check(2, phase="semantic", pointer="/takeoff")
        record["occurrences"] = None
        self.save()
        self.check(2, phase="structure", pointer="/takeoff")
        del self.project["takeoff"]
        self.save()
        self.check(2, phase="structure")

    def test_coordination_retains_recorded_inputs_across_relinks(self):
        add_camera_and_attachment(self.project, self.file.parent)
        east, west = self.project["sources"][1:]
        first = {"sourceKey": "east", "sourceId": "#40", "guid": GUID}
        second = dict(first, sourceKey="west")
        definition = {"algorithm": "hardClash", "minimumClearanceMeters": None, "toleranceMeters": 0,
                      "first": {"category": "", "members": [first], "sourceKeys": []},
                      "second": {"category": "Wall", "members": [], "sourceKeys": ["west"]}}
        inputs = [{"sourceKey": s["key"], "fingerprint": s["fingerprint"], "placementRevision": "b" * 64}
                  for s in (east, west)]
        run = {"revision": 1, "definition": definition, "sources": inputs, "first": [first], "second": [second],
               "hits": [], "skipped": [], "failedPairs": [{"first": first, "second": second}],
               "diagnostics": ["Unsupported geometry"], "checkedPairs": 1, "cancelled": False,
               "limited": False, "failed": False}
        check = {"id": "test", "name": "East and west walls", "definition": definition,
                 "latest": run, "lastComplete": None, "findings": []}
        self.project.update(version=16, coordinationChecks=[check])
        self.save()
        pointer = "/coordinationChecks/0/latest/sources/0"
        self.assertEqual(self.check(0, inspect=True)[pointer], "identical")
        east["fingerprint"], east["path"] = west["fingerprint"], west["path"]
        self.save()
        self.assertEqual(self.check(1, inspect=True)[pointer], "changed")
        self.project["selection"] = None
        del self.project["sources"][1]
        self.save()
        self.assertEqual(self.check(1, inspect=True)[pointer], "unresolved")
        inputs[0]["placementRevision"] = "invalid"
        self.save()
        self.check(2, phase="semantic", pointer="/coordinationChecks")
        self.project["coordinationChecks"] = []
        self.save()
        self.check(2, phase="structure", pointer="/coordinationChecks")

    def test_oversized_manifest_requires_explicit_trust(self):
        manifest = json.dumps(self.project).encode("utf-8")
        self.file.write_bytes(manifest.ljust(32 * 1024 * 1024 + 1))
        self.check(2, phase="structure")
        self.check(0, trusted_env=True)
        self.check(0, inspect=True, flags=("--trusted-metadata",))
        # A trusted reader must consume the whole document, including bytes beyond the default cap.
        with self.file.open("ab") as stream:
            stream.write(b"{}")
        self.check(2, phase="structure", trusted_env=True)

    def test_redirected_file_is_never_followed(self):
        link = self.file.parent / "redirect.gltf"
        try:
            link.symlink_to(self.file.parent / "assets/ruler.gltf")
        except (NotImplementedError, OSError):
            # Windows often restricts symlink creation. A URI spelling is also
            # outside local inspection and must never be treated as a URL.
            self.project["sources"][0]["path"] = "https://example.invalid/ruler.gltf"
        else:
            self.project["sources"][0]["path"] = link.name
        self.save()
        self.check(0)
        self.assertEqual(self.check(1, inspect=True)["/sources/0"], "unreadable")

    def test_unit_type_and_value_are_different_validation_stages(self):
        for value, phase in (("mm", "structure"), (0, "semantic")):
            with self.subTest(value=value):
                self.project["sources"][1]["metresPerSourceUnit"] = value
                self.save()
                self.check(2, phase=phase, pointer="/sources/1")

    def test_semantic_failures_prevent_inspection(self):
        self.project["sources"][2]["key"] = "east"
        self.save()
        self.check(2, inspect=True, phase="semantic", pointer="/sources/2")
        self.project["sources"][2]["key"] = "west"
        self.project["selection"]["sourceKey"] = "unknown"
        self.save()
        self.check(2, inspect=True, phase="semantic", pointer="/selection")

    def test_inspection_is_explicit_and_checks_relative_dependencies(self):
        self.save()
        assets = self.file.parent / "assets"
        (assets / "ruler.bin").write_bytes(bytes(42))
        (assets / "east.ifc").unlink()
        (assets / "west.ifc").unlink()
        (assets / "west.ifc").mkdir()  # A non-regular file is unreadable even under elevated permissions.
        (self.file.parent / "notes.bcfzip").unlink()
        self.check(0)
        self.assertEqual(self.check(1, inspect=True), {
            "/sources/0": "changed", "/sources/1": "missing", "/sources/2": "unreadable",
            "/annotationPaths/0": "missing"})

    def test_recorded_camera_and_source_qualified_attachment(self):
        attachment = add_camera_and_attachment(self.project, self.file.parent)
        pointer = "/sceneObjects/nodes/0/attachment"
        self.save()
        checks = self.check(0, inspect=True)
        self.assertEqual(checks["/sceneObjects/assets/0"], "identical")
        self.assertEqual(checks[pointer], "identical")
        attachment["revision"] = self.project["selection"]["fingerprint"]
        self.save()
        self.check(0)
        self.assertEqual(self.check(1, inspect=True)[pointer], "changed")
        attachment["sourceKey"] = "removed-source"
        self.save()
        self.assertEqual(self.check(1, inspect=True)[pointer], "unresolved")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--validator", type=Path, required=True)
    ValidatorTests.validator = parser.parse_args().validator.resolve()
    unittest.main(argv=[__file__])
