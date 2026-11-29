"""Validate native fixture generation, portable bundle integrity and OpenUSD composition."""

import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from robotics_isaac_compare import load_bundle, verify_dependencies, verify_robot, verify_stage
from robotics_isaac_sdk import _check_isaac_sim_version, _configure_render_witness, _physics_witnesses
from robotics_isaac_smoke import check_sdk_process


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
                from pxr import Usd, UsdGeom
                from robotics_isaac_usd_rays import verify_collider_rays

                verify_dependencies(bundle)
                stage = Usd.Stage.Open(str(bundle["stage"]))
                verified = verify_stage(stage, bundle)
                witnesses = verified["usdRayWitnesses"]
                self.assertEqual([row["name"] for row in witnesses],
                                 ["wall-x", "wall-y", "floor", "clear", "wall-x-oblique"])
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

    def test_sdk_process_requires_exit_success_and_matching_receipt(self):
        with TemporaryDirectory() as directory:
            output = Path(directory)
            with patch("robotics_isaac_smoke.subprocess.run") as run:
                run.return_value = SimpleNamespace(returncode=0)
                with self.assertRaisesRegex(RuntimeError, "did not write its completion receipt"):
                    check_sdk_process(output, output, "isaac-sim", 900)
                receipt = output / "sdk" / "sdk-report.json"
                receipt.parent.mkdir()
                receipt.write_text("[]", encoding="utf-8")
                with self.assertRaisesRegex(RuntimeError, "did not record a passed comparison"):
                    check_sdk_process(output, output, "isaac-sim", 900)
                passed = {"backend": "isaac-sim", "status": "passed", "passed": True}
                receipt.write_text(json.dumps(passed), encoding="utf-8")
                with self.assertRaisesRegex(RuntimeError, "did not record a passed comparison"):
                    check_sdk_process(output, output, "isaac-lab", 900)
                self.assertEqual(check_sdk_process(output, output, "isaac-sim", 900), passed)
                run.return_value = SimpleNamespace(returncode=1)
                with self.assertRaisesRegex(RuntimeError, "exited with code 1"):
                    check_sdk_process(output, output, "isaac-sim", 900)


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
