"""Validate native fixture generation, portable bundle integrity and OpenUSD composition."""

import argparse
from contextlib import redirect_stderr, redirect_stdout
import copy
import hashlib
import importlib.util
import io
import json
import math
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from robotics_isaac_compare import entity_id, load_bundle, verify_dependencies, verify_robot, verify_stage
from robotics_isaac_sdk import (ISAAC_SIM_GA_RUNTIME_STAMP, RESOLUTION, _check_isaac_sim_version,
                                _configure_render_witness, _physics_witnesses, _write_rgb_png)
from robotics_isaac_smoke import check_sdk_process, main as isaac_smoke_main
from robotics_usd_roundtrip import PRODUCTS


NATIVE_TOOLS = None
OBLIQUE_DIRECTION = (12 / 13, 4 / 13, 3 / 13)
OBLIQUE_POSITION = (4., 4 / 3, 2.)

SYNTHETIC_SCENE = '''#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1
    upAxis = "Z"
)
def Xform "World"
{
    custom string robotics:sourceNamespace = "usd-corner-check"
    custom string[] robotics:diagnostics = ["unsupported-semantic-class [#3]"]
    def PhysicsScene "PhysicsScene" {}
}
'''


def write_json(path, data):
    path.write_text(json.dumps(data, allow_nan=False), encoding="utf-8")


def fingerprint(path):
    payload = path.read_bytes()
    return {"bytes": len(payload), "sha256": hashlib.sha256(payload).hexdigest()}


def manufacture_bundle(directory, version=1):
    """Produce small synthetic receipts for protocol tests only."""
    directory.mkdir()
    source = directory / "lidar-corner.ifc"
    source.write_bytes(b"synthetic fixture source")
    scenario = {"version": 1, "robotId": "isaac-corner-smoke", "ticksPerSecond": 60, "ticks": 90,
                "seed": 221, "initialFeet": [0., 0., 0.], "initialYaw": 0., "commands": [
                    {"tick": 0, "linear": .2, "angular": 0.},
                    {"tick": 30, "linear": 0., "angular": .7},
                    {"tick": 75, "linear": 0., "angular": 0.},
                ]}
    write_json(directory / "scenario.json", scenario)
    history = []
    for tick in range(91):
        position = [.1 * min(30, tick) / 30, 0., 0.]
        yaw = .525 * min(45, max(0, tick - 30)) / 45
        history.append({"tick": tick, "seconds": tick / 60, "base": {"position": position, "yaw": yaw},
                        "obstruction": "none", "blockingEntityId": ""})
    simulation = {"schema": "container.bim-robotics-simulation", "version": 1, "sourceNamespace": "usd-corner-check",
                  "coordinateConvention": "ROS REP-103", "ticksPerSecond": 60, "robotId": "isaac-corner-smoke",
                  "seed": 221, "state": history[-1], "history": history,
                  "sceneSource": {"metersPerUnscaledRendererUnit": 1., "layers": [
                      {"byteSize": source.stat().st_size, "sha256": fingerprint(source)["sha256"]},
                  ]}}
    write_json(directory / "simulation.json", simulation)
    results = []
    ray_receipts = [
            ([8, 0, 1], 27, [4, 0, 1], [-1, 0, 0], .5),
            ([0, 8, 1], 37, [0, 3, 1], [0, -1, 0], .375),
            ([0, 0, -7], 17, [0, 0, 0], [0, 0, 1], .125),
            ([-8, 0, 1], None, None, None, None),
    ]
    if version == 2:
        ray_receipts.append(([96 / 13, 32 / 13, 37 / 13], 27, list(OBLIQUE_POSITION), [-1, 0, 0], 13 / 24))
    for endpoint, hit_id, hit_point, normal, fraction in ray_receipts:
        hit = None if hit_id is None else {"entityId": f"bim/16:usd-corner-check/guid/22:{hit_id:022d}",
                                           "position": hit_point, "normal": normal, "fraction": fraction,
                                           "walkableSupport": hit_id == 17}
        results.append({"from": [0, 0, 1], "to": endpoint, "hit": hit})
    write_json(directory / "collision.json", {"schema": "container.bim-collision-report", "version": 1,
              "coordinates": "ROS REP-103, metres", "sourceNamespace": "usd-corner-check", "raycasts": results})
    write_json(directory / "queries.json", {"raycasts": [{"from": row["from"], "to": row["to"]} for row in results]})
    (directory / "scene.usda").write_text(SYNTHETIC_SCENE, encoding="utf-8")
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
    try:
        from bim_robotics_replay_usd import write_replay_stage
    finally:
        sys.path.pop(0)
    write_replay_stage(directory / "replay.usda", "scene.usda", simulation)
    for name in ("simulator.log", "collision.log"):
        (directory / name).write_text("Synthetic receipts for unit testing only.\n", encoding="utf-8")
    manifest = {"schema": "container.bim-robotics-isaac-smoke", "version": version, "sourceNamespace": "usd-corner-check",
                "ticksPerSecond": 60, "witnessTicks": [0, 30, 60, 90],
                "provenance": {"rendererImportScale": 2.5,
                    "authoredFixture": {"name": source.name, **fingerprint(source)}, "authoredScenario": {
                    "name": "lidar-corner-isaac-smoke.json", **fingerprint(directory / "scenario.json")}},
                "motion": {"translatedMetres": .1, "turnedRadians": .35}, "files": {
                    path.name: fingerprint(path) for path in directory.iterdir()}}
    write_json(directory / "bundle.json", manifest)
    return manifest, simulation


class BundleWorkspace(unittest.TestCase):
    bundle_version = 1

    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name).resolve() / "original"
        self.manifest, self.simulation = manufacture_bundle(self.directory, self.bundle_version)

    def refresh(self, name):
        self.manifest["files"][name] = fingerprint(self.directory / name)
        write_json(self.directory / "bundle.json", self.manifest)


class BundleIntegrityTests(BundleWorkspace):
    def test_verify_relocated_native_receipts_without_pxr(self):
        relocated = self.directory.with_name("relocated replay with spaces")
        shutil.move(self.directory, relocated)
        bundle = load_bundle(relocated)
        self.assertEqual(bundle["stage"], relocated / "replay.usda")
        self.assertEqual(len(bundle["samples"]), 91)
        self.assertEqual(bundle["witnessTicks"], [0, 30, 60, 90])
        self.assertAlmostEqual(bundle["samples"][60]["yawRadians"], .35)
        self.assertEqual([row["name"] for row in bundle["rays"]], ["wall-x", "wall-y", "floor", "clear"])
        self.assertEqual([row["distanceMeters"] for row in bundle["rays"]], [4., 3., 1., None])
        self.assertEqual([row["normalWorld"] for row in bundle["rays"]],
                         [[-1., 0., 0.], [0., -1., 0.], [0., 0., 1.], None])

    def test_unsafe_manifest_path_rejected(self):
        self.manifest["files"]["../scene.usda"] = self.manifest["files"].pop("scene.usda")
        write_json(self.directory / "bundle.json", self.manifest)
        with self.assertRaisesRegex(RuntimeError, "unexpected payload paths"):
            load_bundle(self.directory)

    def test_bundle_requires_original_ifc_fingerprint(self):
        del self.manifest["provenance"]["authoredFixture"]
        write_json(self.directory / "bundle.json", self.manifest)
        with self.assertRaisesRegex(RuntimeError, "missing the original IFC fingerprint"):
            load_bundle(self.directory)

    def test_bad_hash_and_missing_layer_rejected(self):
        layer = self.directory / "scene.usda"
        layer.write_bytes(b"!" + layer.read_bytes()[1:])
        with self.assertRaisesRegex(RuntimeError, "scene.usda SHA-256"):
            load_bundle(self.directory)
        layer.unlink()
        with self.assertRaisesRegex(RuntimeError, "Missing bundle file scene.usda"):
            load_bundle(self.directory)

    def test_rehashed_native_pose_still_requires_numeric_analytic_witness(self):
        for replacement, message in ((False, "must be a finite number"), (.9, "expected")):
            with self.subTest(replacement=replacement):
                simulation = copy.deepcopy(self.simulation)
                simulation["history"][59]["base"]["yaw"] = replacement
                write_json(self.directory / "simulation.json", simulation)
                self.refresh("simulation.json")
                with self.assertRaisesRegex(RuntimeError, f"Native yaw at tick 59.*{message}"):
                    load_bundle(self.directory)

    def test_rehashed_collision_hit_must_name_actual_fixture_wall(self):
        collision_path = self.directory / "collision.json"
        collision = json.loads(collision_path.read_bytes())
        collision["raycasts"][0]["hit"]["entityId"] = collision["raycasts"][1]["hit"]["entityId"]
        write_json(collision_path, collision)
        self.refresh("collision.json")
        with self.assertRaisesRegex(RuntimeError, "wall-x native ray did not hit the fixture entity #27"):
            load_bundle(self.directory)

    def test_load_preserves_the_measured_native_hit_normal(self):
        collision_path = self.directory / "collision.json"
        collision = json.loads(collision_path.read_bytes())
        normal = [-.9999999999995, .000001, 0.]
        collision["raycasts"][0]["hit"]["normal"] = normal
        write_json(collision_path, collision)
        self.refresh("collision.json")
        self.assertEqual(load_bundle(self.directory)["rays"][0]["normalWorld"], normal)


class VersionTwoBundleTests(BundleWorkspace):
    bundle_version = 2

    def test_load_preserves_ordered_oblique_witness_and_surface_normal(self):
        rays = load_bundle(self.directory)["rays"]
        self.assertEqual([ray["name"] for ray in rays], ["wall-x", "wall-y", "floor", "clear", "wall-x-oblique"])
        self.assertEqual([ray["sourceId"] for ray in rays], [27, 37, 17, None, 27])
        oblique = rays[-1]
        self.assertEqual(oblique["normalWorld"], [-1., 0., 0.])
        self.assertAlmostEqual(oblique["distanceMeters"], 13 / 3, places=10)
        for actual, expected in zip(oblique["direction"], OBLIQUE_DIRECTION):
            self.assertAlmostEqual(actual, expected, places=12)
        position = [origin + direction * oblique["distanceMeters"]
                    for origin, direction in zip(oblique["originMeters"], oblique["direction"])]
        for actual, expected in zip(position, OBLIQUE_POSITION):
            self.assertAlmostEqual(actual, expected, places=10)

    def test_rehashed_version_two_missing_oblique_witness_is_rejected(self):
        for name in ("queries.json", "collision.json"):
            document = json.loads((self.directory / name).read_bytes())
            document["raycasts"].pop()
            write_json(self.directory / name, document)
            self.refresh(name)
        with self.assertRaisesRegex(RuntimeError, "ordered native collision rays"):
            load_bundle(self.directory)

    def test_rehashed_axis_aligned_substitution_cannot_replace_oblique_witness(self):
        for name in ("queries.json", "collision.json"):
            document = json.loads((self.directory / name).read_bytes())
            document["raycasts"][-1] = copy.deepcopy(document["raycasts"][0])
            write_json(self.directory / name, document)
            self.refresh(name)
        with self.assertRaisesRegex(RuntimeError, "wall-x-oblique"):
            load_bundle(self.directory)

    def test_version_one_rejects_the_extra_oblique_row(self):
        self.manifest["version"] = 1
        write_json(self.directory / "bundle.json", self.manifest)
        with self.assertRaisesRegex(RuntimeError, "ordered native collision rays"):
            load_bundle(self.directory)

    def test_rehashed_native_oblique_normal_cannot_be_negated_ray_direction(self):
        collision = json.loads((self.directory / "collision.json").read_bytes())
        collision["raycasts"][-1]["hit"]["normal"] = [-component for component in OBLIQUE_DIRECTION]
        write_json(self.directory / "collision.json", collision)
        self.refresh("collision.json")
        with self.assertRaisesRegex(RuntimeError, "wall-x-oblique.*normal"):
            load_bundle(self.directory)


@unittest.skipUnless(importlib.util.find_spec("pxr"), "OpenUSD required for stage composition controls")
class StageCompositionTests(BundleWorkspace):
    def test_expected_layers_and_all_authored_robot_samples(self):
        from pxr import Usd

        bundle = load_bundle(self.directory)
        verify_dependencies(bundle)
        verify_robot(Usd.Stage.Open(str(bundle["stage"])), bundle)

    def test_rehashed_replay_rejects_external_layer(self):
        layer = self.directory / "replay.usda"
        replay = layer.read_text(encoding="utf-8")
        layer.write_text(replay.replace("@scene.usda@", "@../scene.usda@"), encoding="utf-8")
        self.refresh("replay.usda")
        with self.assertRaisesRegex(RuntimeError, "replay.usda.*sublayers must be exactly"):
            verify_dependencies(load_bundle(self.directory))

    def test_rehashed_scene_rejects_external_asset(self):
        layer = self.directory / "scene.usda"
        scene = layer.read_text(encoding="utf-8")
        layer.write_text(scene.replace('def PhysicsScene', 'asset texture = @external.png@\n    def PhysicsScene'),
                         encoding="utf-8")
        self.refresh("scene.usda")
        with self.assertRaisesRegex(RuntimeError, "scene.usda.*unexpected external dependencies"):
            verify_dependencies(load_bundle(self.directory))

    def test_rehashed_replay_rejects_corrupt_authored_pose(self):
        from pxr import Usd

        layer = self.directory / "replay.usda"
        replay = layer.read_text(encoding="utf-8")
        before = next(line for line in replay.splitlines() if line.lstrip().startswith("29: ("))
        layer.write_text(replay.replace(before, "            29: (5.0, 0.0, 0.0),"), encoding="utf-8")
        self.refresh("replay.usda")
        bundle = load_bundle(self.directory)
        with self.assertRaisesRegex(RuntimeError, "robot translation at tick 29"):
            verify_robot(Usd.Stage.Open(str(bundle["stage"])), bundle)

    def test_composed_stage_rejects_corrupt_guid(self):
        from pxr import Usd

        layer = self.directory / "scene.usda"
        scene = layer.read_text(encoding="utf-8")
        layer.write_text(scene.replace('def PhysicsScene', '''def Xform "Wall"
    {
        custom string ifc:guid = "incorrect-guid"
        custom string ifc:sourceId = "#27"
    }
    def PhysicsScene'''), encoding="utf-8")
        self.refresh("scene.usda")
        bundle = load_bundle(self.directory)
        with self.assertRaisesRegex(RuntimeError, "incorrect identity #27 / incorrect-guid"):
            verify_stage(Usd.Stage.Open(str(bundle["stage"])), bundle)


class NativeFixtureTests(unittest.TestCase):
    def test_prepare_and_relocate_bundle(self):
        if NATIVE_TOOLS is None:
            self.skipTest("native tools were not supplied")
        from robotics_isaac_fixture import prepare_bundle

        with TemporaryDirectory() as directory:
            prepared = Path(directory) / "prepared"
            prepared.mkdir()
            manifest = prepare_bundle(*NATIVE_TOOLS, prepared)
            moved = prepared.with_name("relocated bundle")
            prepared.rename(moved)
            bundle = load_bundle(moved)
            self.assertEqual(len(bundle["samples"]), 91)
            self.assertEqual(bundle["witnessTicks"], [0, 30, 60, 90])
            self.assertEqual(manifest["version"], 2)
            self.assertEqual([ray["name"] for ray in bundle["rays"]],
                             ["wall-x", "wall-y", "floor", "clear", "wall-x-oblique"])
            self.assertEqual([ray["sourceId"] for ray in bundle["rays"]], [27, 37, 17, None, 27])
            collision = json.loads((moved / "collision.json").read_bytes())
            expected_normals = [row["hit"]["normal"] if row["hit"] else None for row in collision["raycasts"]]
            self.assertEqual([ray["normalWorld"] for ray in bundle["rays"]], expected_normals)
            self.assertEqual(bundle["stage"], (moved / "replay.usda").resolve(strict=True))
            self.assertEqual(manifest["provenance"]["rendererImportScale"], 2.5)
            if importlib.util.find_spec("pxr") is not None:
                from pxr import Usd, UsdGeom, Vt
                from robotics_isaac_usd_rays import verify_collider_rays

                verify_dependencies(bundle)
                stage = Usd.Stage.Open(str(bundle["stage"]))
                verified = verify_stage(stage, bundle)
                witnesses = verified["usdRayWitnesses"]
                self.assertEqual([row["name"] for row in witnesses],
                                 ["wall-x", "wall-y", "floor", "clear", "wall-x-oblique"])
                # Consistent but wrong semantic fields must fail even when
                # the source identity, transforms and collision geometry match.
                slab = stage.GetPrimAtPath(verified["products"][17]["path"])
                with Usd.EditContext(stage, stage.GetSessionLayer()):
                    kind = slab.GetAttribute("robotics:kind")
                    labels = slab.GetAttribute("semantics:labels:class")
                    kind.Set("wall")
                    labels.Set(Vt.TokenArray(["wall"]))
                    with self.assertRaisesRegex(RuntimeError, r"#17 IFCSLAB.*expected slab"):
                        verify_stage(stage, bundle)
                    kind.Clear()
                    labels.Clear()
                # Puncture the actual exported collider only in the anonymous
                # session layer. Its bounds and the four original rays survive.
                preserved = {path: path.read_bytes() for path in (bundle["scene"], bundle["stage"])}
                wall = UsdGeom.Mesh(stage.GetPrimAtPath(verified["colliders"][27]))
                self.assertTrue(wall)
                counts = list(wall.GetFaceVertexCountsAttr().Get())
                indices = list(wall.GetFaceVertexIndicesAttr().Get())
                face = witnesses[-1]["faceIndex"]
                first = sum(counts[:face])
                del indices[first:first + counts[face]]
                del counts[face]
                stage.SetEditTarget(stage.GetSessionLayer())
                wall.GetFaceVertexCountsAttr().Set(counts)
                wall.GetFaceVertexIndicesAttr().Set(indices)
                old_witnesses = verify_collider_rays(stage, verified["colliders"], bundle["rays"][:4])
                self.assertEqual([row["name"] for row in old_witnesses], ["wall-x", "wall-y", "floor", "clear"])
                with self.assertRaisesRegex(RuntimeError, "OpenUSD collider ray wall-x-oblique"):
                    verify_stage(stage, bundle)
                self.assertEqual({path: path.read_bytes() for path in preserved}, preserved)


class SdkPhysicsWitnessTests(BundleWorkspace):
    def setUp(self):
        super().setUp()
        self.bundle = load_bundle(self.directory)
        self.verified = {"colliders": {27: "/World/Colliders/XWall", 37: "/World/Colliders/YWall",
                                       17: "/World/Colliders/Floor"}}
        self.hits = {
            (1, 0, 0): {"hit": True, "collision": "/World/Colliders/XWall", "distance": 4.,
                        "position": (4., 0., 1.), "normal": (-1., 0., 0.)},
            (0, 1, 0): {"hit": True, "collision": "/World/Colliders/YWall", "distance": 3.,
                        "position": (0., 3., 1.), "normal": (0., -1., 0.)},
            (0, 0, -1): {"hit": True, "collision": "/World/Colliders/Floor", "distance": 1.,
                         "position": (0., 0., 0.), "normal": (0., 0., 1.)},
            (-1, 0, 0): {"hit": False},
        }

    def run_witnesses(self):
        def cast(origin, direction, distance):
            self.assertEqual(origin, (0, 0, 1))
            self.assertEqual(distance, 8.)
            return self.hits[direction]

        carb = ModuleType("carb")
        carb.Float3 = lambda *values: tuple(values)
        omni = ModuleType("omni")
        omni.__path__ = []
        omni.physx = ModuleType("omni.physx")
        omni.physx.get_physx_scene_query_interface = lambda: SimpleNamespace(raycast_closest=cast)
        omni.timeline = ModuleType("omni.timeline")
        omni.timeline.get_timeline_interface = Mock()
        modules = {module.__name__: module for module in (carb, omni, omni.physx, omni.timeline)}
        report = {}
        with patch.dict(sys.modules, modules):
            _physics_witnesses(Mock(), self.bundle, self.verified, report)
        return report["rayWitnesses"]

    def add_oblique_witness(self):
        directory = self.directory.with_name("version-two")
        manufacture_bundle(directory, version=2)
        self.bundle = load_bundle(directory)
        direction = tuple(self.bundle["rays"][-1]["direction"])
        self.hits[direction] = {"hit": True, "collision": "/World/Colliders/XWall", "distance": 13 / 3,
                                "position": OBLIQUE_POSITION, "normal": (-1., 0., 0.)}
        return direction

    def test_physx_witness_accepts_normals_and_keeps_clear_ray(self):
        rows = self.run_witnesses()
        self.assertEqual([row["name"] for row in rows], ["wall-x", "wall-y", "floor", "clear"])
        self.assertEqual([row["actual"].get("normal") for row in rows],
                         [[-1., 0., 0.], [0., -1., 0.], [0., 0., 1.], None])
        self.assertEqual([row["expected"]["normalWorld"] for row in rows],
                         [ray["normalWorld"] for ray in self.bundle["rays"]])
        self.assertEqual([row["actual"]["hit"] for row in rows], [True, True, True, False])

    def test_physx_witness_requires_floor_normal(self):
        del self.hits[(0, 0, -1)]["normal"]
        with self.assertRaisesRegex(RuntimeError, r"floor.*normal"):
            self.run_witnesses()

    def test_physx_witness_rejects_reversed_or_malformed_wall_normal(self):
        for normal in ((1., 0., 0.), (-1., 0.), ("bogus", 0., 0.), (float("nan"), 0., 0.), None):
            with self.subTest(normal=normal):
                self.hits[(1, 0, 0)]["normal"] = normal
                with self.assertRaisesRegex(RuntimeError, r"wall-x.*normal"):
                    self.run_witnesses()

    def test_physx_oblique_witness_accepts_true_surface_normal(self):
        self.add_oblique_witness()
        rows = self.run_witnesses()
        self.assertEqual([row["name"] for row in rows], ["wall-x", "wall-y", "floor", "clear", "wall-x-oblique"])
        self.assertEqual(rows[-1]["actual"]["normal"], [-1., 0., 0.])
        self.assertEqual(rows[-1]["expected"]["normalWorld"], [-1., 0., 0.])
        self.assertEqual(rows[-1]["actual"]["position"], list(OBLIQUE_POSITION))

    def test_physx_oblique_witness_rejects_negated_ray_direction(self):
        direction = self.add_oblique_witness()
        self.hits[direction]["normal"] = tuple(-component for component in direction)
        with self.assertRaisesRegex(RuntimeError, "wall-x-oblique.*normal"):
            self.run_witnesses()


class SdkVersionTests(unittest.TestCase):
    def test_accepts_released_isaac_sim_versions(self):
        ga = ("6.2.0", "", "6", "2", "0", "", "", "")
        published_build = ("6.2.0", "rc.14", "6", "2", "0", "rc", "14", "release.52805.02189a84.gl")
        for version in (ga, published_build):
            with self.subTest(version=version):
                self.assertEqual(_check_isaac_sim_version(version), "6.2.0")

    def test_rejects_other_isaac_sim_prereleases(self):
        versions = (
            ("6.2.0", "rc.14", "6", "2", "0", "rc", "14", ""),
            ("6.2.0", "rc.14", "6", "2", "0", "rc", "14", "release.52806.02189a84.gl"),
            ("6.2.0", "rc.13", "6", "2", "0", "rc", "13", "release.52805.02189a84.gl"),
            ("6.2.1", "", "6", "2", "1", "", "", ""),
        )
        for version in versions:
            with self.subTest(version=version), self.assertRaises(RuntimeError):
                _check_isaac_sim_version(version)


class SdkProcessTests(unittest.TestCase):
    def test_kit_shutdown_exit_status_reaches_worker(self):
        stub = """\
from robotics_isaac_sdk import _close_app

class KitApp:
    def close(self, *, exit_code):
        assert exit_code == 0
        raise SystemExit(19)

_close_app(KitApp(), {"passed": True})
"""
        worker = subprocess.run([sys.executable, "-B", "-c", stub],
                                cwd=Path(__file__).resolve().parent,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(worker.returncode, 19, worker.stderr)


def sdk_fingerprint(path):
    result = fingerprint(path)
    return {"byteSize": result["bytes"], "sha256": result["sha256"]}


def write_fixture_npy(path, shape, dtype, pixels):
    header = repr({"descr": dtype, "fortran_order": False, "shape": shape}).encode("ascii")
    header += b" " * (-(10 + len(header) + 1) % 64) + b"\n"
    path.write_bytes(b"\x93NUMPY\x01\x00" + len(header).to_bytes(2, "little") + header + pixels)


def sdk_camera_rows(background, wall):
    width, height = RESOLUTION
    background_row = background * width
    wall_row = background * (width // 4) + wall * (width // 2) + background * (width // 4)
    return [wall_row if height // 4 <= y < 3 * height // 4 else background_row for y in range(height)]


def sdk_rgb_rows(*, alpha=False):
    background = bytes((20, 20, 20, 101) if alpha else (20, 20, 20))
    wall = bytes((200, 28, 12, 223) if alpha else (200, 28, 12))
    rows = sdk_camera_rows(background, wall)
    width, height = RESOLUTION
    center = height // 2
    start = (width // 2) * len(wall)
    # One labelled neutral pixel distinguishes the label count from the red count.
    rows[center] = rows[center][:start] + background + rows[center][start + len(wall):]
    return rows


def write_fixture_rgb_png(path, rows):
    class RgbRows(list):
        shape = (RESOLUTION[1], RESOLUTION[0], 3)

    _write_rgb_png(path, RgbRows(map(memoryview, rows)))


def sdk_render_artifacts(evidence):
    # Create aligned synthetic RGB and semantic pixels without importing NumPy or Kit.
    width, height = RESOLUTION
    rgb = sdk_rgb_rows()
    write_fixture_rgb_png(evidence / "rgb.png", rgb)
    write_fixture_npy(evidence / "rgba.npy", (height, width, 3), "|u1", b"".join(rgb))
    ids = b"".join(sdk_camera_rows(bytes(4), (2).to_bytes(4, "little")))
    write_fixture_npy(evidence / "semantic-ids.npy", (height, width), "<u4", ids)
    write_json(evidence / "semantic-info.json", {"idToLabels": {"0": {"class": "BACKGROUND"}, "2": {"class": "wall"}}})
    return {name: sdk_fingerprint(evidence / name)
            for name in ("rgba.npy", "semantic-ids.npy", "semantic-info.json", "rgb.png")}


def sdk_completion_receipt(directory, bundle, backend, artifacts):
    colliders = {"17": "/World/Colliders/Collider_0", "27": "/World/Colliders/Collider_1",
                 "37": "/World/Colliders/Collider_2"}
    labels = {3: "other", 17: "slab", 27: "wall", 37: "wall", 40: "storey", 41: "building", 42: "site"}
    products = {str(source): {"guid": f"{source:022d}", "entityId": entity_id(source), "ifcClass": ifc_class,
                              "path": f"/World/Fixture_{source}", "labels": [labels[source]]}
                for source, (ifc_class, _) in PRODUCTS.items()}
    usd_rays, physx_rays = [], []
    for ray in bundle["rays"]:
        source, distance = ray["sourceId"], ray["distanceMeters"]
        hit = source is not None
        path = colliders.get(str(source))
        normal = ray["normalWorld"]
        position = [origin + distance * component
                    for origin, component in zip(ray["originMeters"], ray["direction"])] if hit else None
        usd_rays.append({"name": ray["name"], "sourceId": source, "colliderPath": path,
                         "faceIndex": int(ray["name"] == "wall-x-oblique") if hit else None,
                         "distanceMeters": distance, "positionMeters": position, "normalWorld": normal})
        actual = {"hit": True, "collision": path, "distance": distance,
                  "position": position, "normal": normal} if hit else {"hit": False}
        physx_rays.append({"name": ray["name"], "expected": ray, "actual": actual})
    poses = []
    for tick in bundle["witnessTicks"]:
        sample = bundle["samples"][tick]
        yaw = sample["yawRadians"]
        forward, left, up = [math.cos(yaw), math.sin(yaw), 0.], [-math.sin(yaw), math.cos(yaw), 0.], [0., 0., 1.]
        poses.append({**sample, "kitSeconds": tick / bundle["ticksPerSecond"], "yawErrorRadians": 0.,
                      "forward": forward, "left": left, "up": up,
                      "worldMatrixRows": [[*forward, 0.], [*left, 0.], [*up, 0.], [*sample["positionMeters"], 1.]]})
    center_pixels = (RESOLUTION[0] // 2) * (RESOLUTION[1] // 2)
    report = {
        "schema": "container.robotics-isaac-sdk", "version": 1, "backend": backend, "status": "passed", "passed": True,
        "bundleManifestSha256": fingerprint(directory / "bundle.json")["sha256"], "stage": str(bundle["stage"]),
        "inputFingerprints": {key: sdk_fingerprint(bundle[key]) for key in ("stage", "scene")},
        "isaacSimVersionRaw": list(ISAAC_SIM_GA_RUNTIME_STAMP), "isaacSimRelease": "6.2.0", "openUsdVersion": [0, 26, 11],
        "stageVerification": {**{key: bundle[key] for key in ("bundleVersion", "ticksPerSecond", "witnessTicks",
                                                               "samples", "rays")},
                              "products": products, "colliders": colliders, "usdRayWitnesses": usd_rays},
        "poseWitnesses": poses, "rayWitnesses": physx_rays,
        "renderSettings": {"resolution": list(RESOLUTION), "dlssExecMode": 2},
        "renderWitness": {"resolution": list(RESOLUTION), "renderUpdates": 1, "kitSeconds": 0.,
                          "cameraPath": "/__ContainerIsaacValidation/Camera", "expectedRedWallClasses": ["wall"],
                          "matchingSemanticIds": [2], "centerRegionLabelPixels": center_pixels,
                          "centerRegionRedLabelPixels": center_pixels - 1, "minimumLabelPixels": 64, "minimumRedLabelPixels": 64,
                          "labelRegionMedianRgb": [200., 28., 12.]},
        "renderArtifacts": artifacts,
    }
    if backend == "isaac-lab":
        report["isaacLabVersion"] = "3.0.0"
    return copy.deepcopy(report)


class SdkCompletionReceiptTests(BundleWorkspace):
    bundle_version = 2

    def setUp(self):
        super().setUp()
        self.bundle = load_bundle(self.directory)
        self.output = self.directory.with_name("SDK evidence")
        self.evidence = self.output / "sdk"
        self.evidence.mkdir(parents=True)
        self.artifacts = sdk_render_artifacts(self.evidence)
        self.report = sdk_completion_receipt(self.directory, self.bundle, "isaac-sim", self.artifacts)

    def check_worker(self, receipt, *, backend="isaac-sim", exit_code=0):
        receipt_path = self.evidence / "sdk-report.json"
        receipt_path.unlink(missing_ok=True)

        def finish(*_args, **_kwargs):
            if isinstance(receipt, bytes):
                receipt_path.write_bytes(receipt)
            elif receipt is not None:
                write_json(receipt_path, receipt)
            return SimpleNamespace(returncode=exit_code)

        with patch("robotics_isaac_smoke.subprocess.run", side_effect=finish):
            return check_sdk_process(self.directory, self.output, backend, 900, bundle=self.bundle)

    def rehash_artifacts(self, *names):
        artifacts = {**self.artifacts, **{name: sdk_fingerprint(self.evidence / name) for name in names}}
        return {**self.report, "renderArtifacts": artifacts}

    def test_sdk_process_accepts_complete_receipts_for_both_backends(self):
        for backend in ("isaac-sim", "isaac-lab"):
            with self.subTest(backend=backend):
                receipt = sdk_completion_receipt(self.directory, self.bundle, backend, self.artifacts)
                self.assertEqual(self.check_worker(receipt, backend=backend), receipt)

    def test_sdk_process_accepts_rgba_and_inherited_labels(self):
        width, height = RESOLUTION
        write_fixture_npy(self.evidence / "rgba.npy", (height, width, 4), "|u1", b"".join(sdk_rgb_rows(alpha=True)))
        write_json(self.evidence / "semantic-info.json",
                   {"idToLabels": {"0": {"class": "BACKGROUND"}, "2": {"class": " WALL, floor "}}})
        receipt = self.rehash_artifacts("rgba.npy", "semantic-info.json")
        self.assertEqual(self.check_worker(receipt), receipt)

    def test_sdk_process_accepts_archived_four_ray_bundle(self):
        self.directory = self.directory.with_name("archived bundle")
        manufacture_bundle(self.directory, version=1)
        self.bundle = load_bundle(self.directory)
        receipt = sdk_completion_receipt(self.directory, self.bundle, "isaac-sim", self.artifacts)
        self.assertEqual(len(receipt["rayWitnesses"]), 4)
        self.assertEqual(self.check_worker(receipt), receipt)

    def test_sdk_process_rejects_missing_malformed_or_short_success(self):
        minimal = {"backend": "isaac-sim", "status": "passed", "passed": True}
        for receipt in (None, [], minimal, dict(minimal, schema="container.robotics-isaac-sdk", version=1)):
            with self.subTest(receipt=receipt), self.assertRaises(RuntimeError):
                self.check_worker(receipt)

    def test_sdk_process_rejects_incorrect_run_identity(self):
        changed_input = copy.deepcopy(self.report["inputFingerprints"])
        changed_input["scene"]["sha256"] = "1" * 64
        for field, value in (("backend", "isaac-lab"), ("version", True), ("isaacSimRelease", "6.1.0"),
                             ("bundleManifestSha256", "0" * 64), ("stage", str(self.bundle["scene"])),
                             ("inputFingerprints", changed_input)):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                self.check_worker(dict(self.report, **{field: value}))
        with self.assertRaises(RuntimeError):
            self.check_worker(dict(self.report, backend="isaac-lab", isaacLabVersion="3.0.0rc1"), backend="isaac-lab")

    def test_sdk_process_requires_complete_ordered_pose_and_ray_witnesses(self):
        for key in ("poseWitnesses", "rayWitnesses"):
            for label, rows in (("missing", self.report[key][:-1]), ("reversed", list(reversed(self.report[key])))):
                with self.subTest(field=key, variant=label), self.assertRaises(RuntimeError):
                    self.check_worker(dict(self.report, **{key: rows}))

    def test_sdk_process_rejects_incorrect_pose_and_hit_values(self):
        bad_pose = copy.deepcopy(self.report["poseWitnesses"])
        bad_pose[1]["positionMeters"][0] += 1.
        bad_hit = copy.deepcopy(self.report["rayWitnesses"])
        bad_hit[-1]["actual"]["normal"] = [1., 0., 0.]
        for field, value in (("poseWitnesses", bad_pose), ("rayWitnesses", bad_hit)):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                self.check_worker(dict(self.report, **{field: value}))

    def test_sdk_process_rejects_missing_or_incorrect_applied_pose_axes(self):
        poses = self.report["poseWitnesses"]
        for field in ("forward", "left", "up"):
            missing = copy.deepcopy(poses)
            del missing[1][field]
            mirrored = copy.deepcopy(poses)
            mirrored[1][field] = [-component for component in mirrored[1][field]]
            for label, rows in (("missing", missing), ("mirrored", mirrored)):
                with self.subTest(field=field, variant=label), self.assertRaisesRegex(RuntimeError, r"Kit robot tick"):
                    self.check_worker(dict(self.report, poseWitnesses=rows))

    def test_sdk_process_rejects_inconsistent_or_invalid_applied_pose_matrix(self):
        poses = self.report["poseWitnesses"]
        matrix = poses[1]["worldMatrixRows"]
        missing = copy.deepcopy(poses)
        del missing[1]["worldMatrixRows"]
        with self.subTest(variant="missing"), self.assertRaisesRegex(RuntimeError, "worldMatrixRows"):
            self.check_worker(dict(self.report, poseWitnesses=missing))
        for label, rows in (
            ("short", matrix[:3]),
            ("transposed", [list(column) for column in zip(*matrix)]),
            ("mirrored", [*matrix[:2], [0., 0., -1., 0.], matrix[3]]),
            ("translation", [*matrix[:3], [matrix[3][0] + 1., *matrix[3][1:]]]),
            ("non-affine", [[*matrix[0][:3], .25], *matrix[1:]]),
            ("boolean", [*matrix[:3], [*matrix[3][:3], True]]),
        ):
            changed = copy.deepcopy(poses)
            changed[1]["worldMatrixRows"] = rows
            with self.subTest(variant=label), self.assertRaisesRegex(RuntimeError, "worldMatrixRows"):
                self.check_worker(dict(self.report, poseWitnesses=changed))

    def test_sdk_process_rejects_missing_or_incorrect_camera_settings(self):
        settings = self.report["renderSettings"]
        missing = dict(self.report)
        del missing["renderSettings"]
        with self.subTest(field="renderSettings", variant="missing"), self.assertRaisesRegex(RuntimeError, "DLSS Quality"):
            self.check_worker(missing)
        for field, value in (("resolution", [128, 256]), ("resolution", [256., 256]),
                             ("dlssExecMode", 0), ("dlssExecMode", 2.0)):
            with self.subTest(field=field, value=value), self.assertRaisesRegex(RuntimeError, "DLSS Quality"):
                self.check_worker(dict(self.report, renderSettings={**settings, field: value}))

    def test_sdk_process_rejects_incorrect_or_malformed_usd_hit_values(self):
        for field, value in (("distanceMeters", 4.), ("distanceMeters", math.nan),
                             ("positionMeters", [4., 1., 2.]), ("positionMeters", [4., 2.]),
                             ("normalWorld", [1., 0., 0.]),
                             ("faceIndex", -1), ("faceIndex", True), ("faceIndex", 1.0)):
            report = copy.deepcopy(self.report)
            report["stageVerification"]["usdRayWitnesses"][-1][field] = value
            # A tampered receipt may contain a NaN token the worker would never write.
            with self.subTest(field=field, value=value), self.assertRaisesRegex(RuntimeError, "wall-x-oblique"):
                self.check_worker(json.dumps(report).encode("utf-8"))

    def test_sdk_process_requires_complete_usd_hit_evidence(self):
        for field in ("distanceMeters", "positionMeters", "normalWorld", "faceIndex"):
            report = copy.deepcopy(self.report)
            del report["stageVerification"]["usdRayWitnesses"][-1][field]
            with self.subTest(missing=field), self.assertRaisesRegex(RuntimeError, "wall-x-oblique"):
                self.check_worker(report)

    def test_sdk_process_requires_explicit_null_usd_miss_evidence(self):
        rays = self.report["stageVerification"]["usdRayWitnesses"]
        clear_index = next(index for index, ray in enumerate(rays) if ray["name"] == "clear")
        for field, value in (("sourceId", 27), ("colliderPath", rays[0]["colliderPath"]), ("faceIndex", 0),
                             ("distanceMeters", 1.), ("positionMeters", [-1., 0., 1.]),
                             ("normalWorld", [1., 0., 0.])):
            report = copy.deepcopy(self.report)
            miss = report["stageVerification"]["usdRayWitnesses"][clear_index]
            del miss[field]
            with self.subTest(missing=field), self.assertRaisesRegex(RuntimeError, "clear"):
                self.check_worker(report)
            miss[field] = value
            with self.subTest(unexpected=field), self.assertRaisesRegex(RuntimeError, "clear"):
                self.check_worker(report)

    def test_sdk_process_rejects_partial_stage_and_render_witnesses(self):
        for key in ("products", "colliders", "usdRayWitnesses"):
            stage = dict(self.report["stageVerification"], **{key: [] if key == "usdRayWitnesses" else {}})
            with self.subTest(stage=key), self.assertRaises(RuntimeError):
                self.check_worker(dict(self.report, stageVerification=stage))
        for key, value in (("resolution", [128, 128]), ("centerRegionRedLabelPixels", 63)):
            witness = dict(self.report["renderWitness"], **{key: value})
            with self.subTest(render=key), self.assertRaises(RuntimeError):
                self.check_worker(dict(self.report, renderWitness=witness))

    def test_sdk_process_rejects_missing_or_replaced_artifact(self):
        artifact = self.evidence / "semantic-ids.npy"
        original = artifact.read_bytes()
        artifact.unlink()
        with self.assertRaises(RuntimeError):
            self.check_worker(self.report)
        artifact.write_bytes(bytes([original[0] ^ 1]) + original[1:])
        with self.assertRaises(RuntimeError):
            self.check_worker(self.report)

    def test_sdk_process_rejects_rehashed_png_that_disagrees_with_rgb_array(self):
        artifact = self.evidence / "rgb.png"
        artifact.unlink()
        write_fixture_rgb_png(artifact, sdk_camera_rows(bytes((20, 20, 20)), bytes((180, 28, 12))))
        with self.assertRaises(RuntimeError):
            self.check_worker(self.rehash_artifacts("rgb.png"))

    def test_sdk_process_rejects_rehashed_arrays_with_wrong_shape_or_dtype(self):
        width, height = RESOLUTION
        for name, shape, dtype, pixels in (
            ("rgba.npy", (height, width, 2), "|u1", bytes((200, 28)) * width * height),
            ("rgba.npy", (height, width, 3), "|i1", b"".join(sdk_rgb_rows())),
            ("semantic-ids.npy", (height, width), "<i4", b"".join(
                sdk_camera_rows(bytes(4), (2).to_bytes(4, "little")))),
        ):
            with self.subTest(name=name, shape=shape, dtype=dtype):
                artifact = self.evidence / name
                original = artifact.read_bytes()
                try:
                    write_fixture_npy(artifact, shape, dtype, pixels)
                    with self.assertRaises(RuntimeError):
                        self.check_worker(self.rehash_artifacts(name))
                finally:
                    artifact.write_bytes(original)

    def test_sdk_process_rejects_rehashed_invalid_semantic_map(self):
        write_json(self.evidence / "semantic-info.json", {"idToLabels": [{"class": "wall"}]})
        with self.assertRaises(RuntimeError):
            self.check_worker(self.rehash_artifacts("semantic-info.json"))

    def test_sdk_process_rejects_rehashed_semantic_class_unrelated_to_authored_wall(self):
        write_json(self.evidence / "semantic-info.json",
                   {"idToLabels": {"0": {"class": "BACKGROUND"}, "2": {"class": "slab"}}})
        receipt = self.rehash_artifacts("semantic-info.json")
        # A declaration from the worker cannot change the class authored on product #27.
        receipt["renderWitness"] = {**self.report["renderWitness"], "expectedRedWallClasses": ["slab"]}
        with self.assertRaises(RuntimeError):
            self.check_worker(receipt)

    def test_sdk_process_recomputes_worker_image_witnesses(self):
        witness = self.report["renderWitness"]
        for field, value in (
            ("matchingSemanticIds", [3]),
            ("centerRegionLabelPixels", witness["centerRegionLabelPixels"] - 1),
            ("centerRegionRedLabelPixels", witness["centerRegionRedLabelPixels"] - 1),
            ("labelRegionMedianRgb", [199., 28., 12.]),
        ):
            with self.subTest(field=field):
                receipt = {**self.report, "renderWitness": {**witness, field: value}}
                with self.assertRaises(RuntimeError):
                    self.check_worker(receipt)

    def test_sdk_process_rejects_matching_png_and_array_without_red_wall_pixels(self):
        width, height = RESOLUTION
        gray = bytes((20, 20, 20))
        rows = sdk_camera_rows(gray, gray)
        png = self.evidence / "rgb.png"
        png.unlink()
        write_fixture_rgb_png(png, rows)
        write_fixture_npy(self.evidence / "rgba.npy", (height, width, 3), "|u1", b"".join(rows))
        with self.assertRaises(RuntimeError):
            self.check_worker(self.rehash_artifacts("rgb.png", "rgba.npy"))

    def test_sdk_process_rejects_failed_exit_despite_complete_success_receipt(self):
        with self.assertRaisesRegex(RuntimeError, "exited with code 19"):
            self.check_worker(self.report, exit_code=19)

    def test_sdk_process_preserves_diagnostic_from_failed_worker_receipt(self):
        diagnostic = "PhysX fixture did not cook"
        failed = {key: self.report[key] for key in ("schema", "version", "backend", "bundleManifestSha256",
                                                    "stage", "inputFingerprints")}
        failed.update(status="failed", passed=False, error=f"RuntimeError: {diagnostic}")
        with self.assertRaisesRegex(RuntimeError, diagnostic):
            self.check_worker(failed, exit_code=1)


class CopiedSdkEvidenceTests(BundleWorkspace):
    bundle_version = 2

    def setUp(self):
        super().setUp()
        self.bundle = load_bundle(self.directory)
        self.relocated = self.directory.with_name("relocated synthetic bundle")
        shutil.copytree(self.directory, self.relocated)
        self.output = self.directory.with_name("copied synthetic SDK evidence")
        self.worker_path = self.output / "sdk" / "sdk-report.json"
        self.worker_path.parent.mkdir(parents=True)
        self.artifacts = sdk_render_artifacts(self.worker_path.parent)
        self.log = self.output / "sdk-process.log"
        self.log.write_text("Synthetic SDK process log for unit testing only.\n", encoding="utf-8")
        self.parent_path = self.output / "result.json"

    def write_synthetic_evidence(self, backend="isaac-sim", origin="/sdk source/bundle/replay.usda"):
        report = sdk_completion_receipt(self.directory, self.bundle, backend, self.artifacts)
        report["stage"] = origin
        write_json(self.worker_path, report)
        write_json(self.parent_path, {"schema": "container.bim-robotics-isaac-smoke-result", "version": 1,
                                      "backend": backend, "status": "passed", "comparison": report,
                                      "bundleManifestSha256": report["bundleManifestSha256"],
                                      "sdkProcessLog": "sdk-process.log"})
        return report

    def verify_copy(self, backend="isaac-sim", bundle=None):
        def snapshot():
            return {path: fingerprint(path) for path in self.directory.parent.rglob("*") if path.is_file()}

        arguments = ["robotics_isaac_smoke.py", "verify-sdk-evidence", "--bundle", str(bundle or self.relocated),
                     "--backend", backend, "--evidence-dir", str(self.output)]
        before = snapshot()
        with (patch.object(sys, "argv", arguments), redirect_stdout(io.StringIO()),
              redirect_stderr(io.StringIO()) as stderr,
              patch("robotics_isaac_smoke.subprocess.Popen") as launch,
              patch("robotics_isaac_smoke.importlib.util.find_spec") as find_sdk):
            try:
                result = isaac_smoke_main()
            except SystemExit as error:
                result = error.code
        launch.assert_not_called()
        find_sdk.assert_not_called()
        self.assertEqual(snapshot(), before)
        return result, stderr.getvalue()

    def test_verifies_copied_receipts_from_windows_and_linux(self):
        for backend in ("isaac-sim", "isaac-lab"):
            for origin in (r"D:\SDK fixtures\corner bundle\replay.usda", "/sdk source/bundle/replay.usda"):
                with self.subTest(backend=backend, origin=origin):
                    self.write_synthetic_evidence(backend, origin)
                    status, stderr = self.verify_copy(backend)
                    self.assertEqual(status, 0, stderr)

    def test_rejects_mismatched_worker_and_parent_receipts(self):
        report = self.write_synthetic_evidence()
        write_json(self.worker_path, {**report, "stage": "/different sdk run/bundle/replay.usda"})
        self.assertEqual(self.verify_copy()[0], 1)

    def test_rejects_wrong_non_camera_product_class_label(self):
        for backend in ("isaac-sim", "isaac-lab"):
            with self.subTest(backend=backend):
                report = self.write_synthetic_evidence(backend)
                report["stageVerification"]["products"]["17"]["labels"] = ["wall"]
                write_json(self.worker_path, report)
                parent = json.loads(self.parent_path.read_bytes())
                write_json(self.parent_path, {**parent, "comparison": report})
                status, stderr = self.verify_copy(backend)
                self.assertEqual(status, 1, stderr)
                self.assertIn("#17 IFCSLAB", stderr)

    def test_rejects_changed_camera_artifact(self):
        self.write_synthetic_evidence()
        (self.worker_path.parent / "rgb.png").write_bytes(b"not the witnessed camera image")
        status, stderr = self.verify_copy()
        self.assertEqual(status, 1, stderr)
        self.assertIn("rgb.png", stderr)

    def test_rejects_unrelated_bundle_or_backend(self):
        self.write_synthetic_evidence()
        unrelated = self.relocated.with_name("different valid bundle")
        manufacture_bundle(unrelated, version=1)
        self.assertEqual(self.verify_copy(bundle=unrelated)[0], 1)
        self.assertEqual(self.verify_copy(backend="isaac-lab")[0], 1)

    def test_rejects_copied_evidence_without_process_log(self):
        self.write_synthetic_evidence()
        self.log.unlink()
        self.assertEqual(self.verify_copy()[0], 1)


class SdkRenderSettingsTests(unittest.TestCase):
    def test_small_camera_selects_and_records_dlss_quality(self):
        settings = Mock()
        settings.get_as_int.return_value = 2
        report = {}
        _configure_render_witness(settings, report)
        settings.set_int.assert_called_once_with("/rtx/post/dlss/execMode", 2)
        settings.get_as_int.assert_called_once_with("/rtx/post/dlss/execMode")
        self.assertEqual(report["renderSettings"], {"resolution": [256, 256], "dlssExecMode": 2})

    def test_records_unapplied_camera_setting_before_failing(self):
        settings = Mock()
        settings.get_as_int.return_value = 0
        report = {}
        with self.assertRaisesRegex(RuntimeError, "Kit did not set DLSS Quality"):
            _configure_render_witness(settings, report)
        self.assertEqual(report["renderSettings"]["dlssExecMode"], 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--native-tools", nargs=3, type=Path, metavar=("EXPORTER", "SIMULATOR", "COLLISION"))
    options, remaining = parser.parse_known_args()
    NATIVE_TOOLS = options.native_tools
    unittest.main(argv=[sys.argv[0], *remaining])
