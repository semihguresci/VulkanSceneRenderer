from base64 import b64encode
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from textwrap import dedent
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from PIL import Image

import device_matrix_correctness as correctness_lane
import run_device_matrix as matrix
from device_matrix_capabilities import match_capture_device, parse_vulkaninfo, select_device
from device_matrix_ctest import DEVICE_UUID_ENV, run_registered_tests
from device_matrix_timing import _verify_capture
from run_device_matrix import fingerprint, match_renderer_device, matrix_status, receipt


FIRST_UUID = "01234567-89ab-cdef-0123-456789abcdef"
SECOND_UUID = "01234567-89ab-cdef-0123-456789abcdee"
GPU = """GPU0:
VkPhysicalDeviceProperties:
    apiVersion = 1.4.5 (4210693)
    driverVersion = 7.8.9 (12345)
    vendorID = 0x1002
    deviceID = 0x1234
    deviceName = Example Adapter
VkPhysicalDeviceLimits:
    maxPerStageDescriptorSamplers = 32
VkPhysicalDeviceIDProperties:
    deviceUUID = 01234567-89ab-cdef-0123-456789abcdef
VkPhysicalDeviceVulkan12Features:
    timelineSemaphore = true
VkPhysicalDeviceRayQueryFeaturesKHR:
    rayQuery = false
VkQueueFamilyProperties:
    queueProperties[0]:
        queueCount = 2
        queueFlags = QUEUE_GRAPHICS_BIT | QUEUE_COMPUTE_BIT
        timestampValidBits = 64
Format Properties:
    FORMAT_R16G16B16A16_SFLOAT:
        linearTilingFeatures:
            FORMAT_FEATURE_SAMPLED_IMAGE_BIT
        optimalTilingFeatures:
            FORMAT_FEATURE_STORAGE_IMAGE_BIT
        bufferFeatures: count = 0
"""

TELEMETRY = {"gpu": "Example Adapter", "vendorId": 0x1002, "deviceId": 0x1234,
             "driverVersion": 12345, "vulkanApiVersion": 4210693,
             "validationEnabled": True, "build": {"configuration": "Release", "revision": "verified"}}
LAYER_LOG = ('Insert instance layer "VK_LAYER_KHRONOS_validation"\n'
             'Inserted device layer "VK_LAYER_KHRONOS_validation"\n')
VALIDATION_STATUS = ('Validation Information: [ CURRENT-VALIDATION-ENABLED ] | MessageID = 0xfd7b2292\n'
                     'vkCreateInstance(): Current Validation Enabled:\n  - Core Checks\n')
SYNC_STATUS = VALIDATION_STATUS + '  - Synchronization\n'


def write_external_scene(root, suffix, *, image_uri="assets/albedo%20tile.png"):
    assets = root / "assets"
    assets.mkdir()
    coordinates = assets / "texture coordinates.bin"
    albedo = assets / "albedo tile.png"
    positions = struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 1, 0)
    coordinates.write_bytes(struct.pack("<6f", 0, 0, 1, 0, 0, 1))
    Image.new("RGB", (2, 2), (40, 80, 120)).save(albedo)
    document = {
        "asset": {"version": "2.0"},
        "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1}, "material": 0}]}],
        "buffers": [{"byteLength": len(positions)},
                    {"uri": "assets/texture%20coordinates.bin", "byteLength": 24}],
        "bufferViews": [{"buffer": 0, "byteLength": len(positions)}, {"buffer": 1, "byteLength": 24}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                       "min": [0, 0, 0], "max": [1, 1, 0]},
                      {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2"}],
        "images": [{"uri": image_uri}],
        "textures": [{"source": 0}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}],
    }
    scene = root / f"scene{suffix}"
    if suffix == ".gltf":
        document["buffers"][0]["uri"] = "data:application/octet-stream;base64," + b64encode(positions).decode("ascii")
        scene.write_text(json.dumps(document), encoding="utf-8")
    else:
        contents = json.dumps(document).encode("utf-8")
        contents += b" " * (-len(contents) % 4)
        json_chunk = struct.pack("<I4s", len(contents), b"JSON") + contents
        bin_chunk = struct.pack("<I4s", len(positions), b"BIN\0") + positions
        header = struct.pack("<4sII", b"glTF", 2, 12 + len(json_chunk) + len(bin_chunk))
        scene.write_bytes(header + json_chunk + bin_chunk)
    return scene, coordinates, albedo


class DeviceMatrixTests(unittest.TestCase):
    def test_scene_dependencies_include_external_resources_in_gltf_and_glb(self):
        for suffix in (".gltf", ".glb"):
            with self.subTest(suffix=suffix), tempfile.TemporaryDirectory() as directory:
                scene, coordinates, albedo = write_external_scene(Path(directory), suffix)
                self.assertEqual(matrix.dependencies(scene), [scene, coordinates.resolve(), albedo.resolve()])

    def test_scene_dependencies_reject_missing_external_resources_in_gltf_and_glb(self):
        for suffix in (".gltf", ".glb"):
            with self.subTest(suffix=suffix), tempfile.TemporaryDirectory() as directory:
                scene, _, albedo = write_external_scene(Path(directory), suffix)
                albedo.unlink()
                with self.assertRaises(FileNotFoundError):
                    matrix.dependencies(scene)

    def test_scene_dependencies_reject_remote_resources_in_gltf_and_glb(self):
        for suffix in (".gltf", ".glb"):
            with self.subTest(suffix=suffix), tempfile.TemporaryDirectory() as directory:
                scene, _, _ = write_external_scene(Path(directory), suffix,
                                                    image_uri="https://example.invalid/albedo.png")
                with self.assertRaisesRegex(ValueError, "local glTF dependencies"):
                    matrix.dependencies(scene)

    def test_cpu_matrix_rechecks_input_files_after_the_last_phase(self):
        for mutation in ("unchanged", "rewrite coordinates", "remove albedo"):
            with self.subTest(mutation=mutation), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                exe = root / "renderer"
                exe.write_bytes(b"fixture")
                scene, coordinates, albedo = write_external_scene(root, ".gltf")
                initial_assets = {str(path.resolve()): fingerprint(path.resolve()) for path in (coordinates, albedo)}

                def invoke(command, log, **_):
                    self.assertEqual(command[0], "ctest")
                    log.write_text(json.dumps({"tests": []}), encoding="utf-8")
                    return {"status": "passed", "log": str(log)}

                def production_spirv(*_):
                    if mutation == "rewrite coordinates":
                        contents = coordinates.read_bytes()
                        coordinates.write_bytes(bytes([contents[0] ^ 1]) + contents[1:])
                    elif mutation == "remove albedo":
                        albedo.unlink()
                    return {"status": "passed"}

                args = SimpleNamespace(output=root / "output", mode="cpu", build_dir=root, exe=exe,
                                       configuration="Release", scene=scene, timeout=1, ctest="ctest",
                                       spirv_val="spirv-val")
                with patch.multiple(matrix, invoke=invoke, production_spirv=production_spirv,
                                    run_registered_tests=lambda *args: {"status": "passed"},
                                    environment_for_run=lambda: {}, CPU_TESTS=(), SPIRV_TESTS=()):
                    exit_code = matrix.run_matrix(args)
                report = json.loads((args.output / "matrix.json").read_bytes())
                recorded = {entry["path"]: entry for entry in report["inputFiles"]}
                self.assertEqual({name: recorded[name] for name in initial_assets}, initial_assets)
                self.assertEqual(report["phaseCounts"], {"passed": 3})
                self.assertEqual(exit_code, 0 if mutation == "unchanged" else 1)
                self.assertEqual(report["status"], "passed" if mutation == "unchanged" else "failed")
                if mutation != "unchanged":
                    self.assertTrue(report["failure"])

    def test_correctness_matrix_tracks_cornell_scene_even_with_custom_scene(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            exe = root / "renderer"
            exe.write_bytes(b"fixture")
            scene, coordinates, albedo = write_external_scene(root, ".gltf")

            def invoke(command, log, **_):
                tool = command[0]
                self.assertIn(tool, {"ctest", "vulkaninfo"})
                log.write_text('{"tests": []}' if tool == "ctest" else GPU, encoding="utf-8")
                return {"status": "passed", "log": str(log)}

            def correctness(_exe, output, *_args, **_kwargs):
                output.mkdir()
                capture = output / "capture.json"
                capture.write_text(json.dumps(TELEMETRY), encoding="utf-8")
                return {"passed": True, "captures": [str(capture)]}

            args = SimpleNamespace(output=root / "output", mode="correctness", build_dir=root, exe=exe,
                                   configuration="Release", scene=scene, timeout=1, ctest="ctest",
                                   spirv_val="spirv-val", vulkaninfo="vulkaninfo", validation_layer=root,
                                   select_device=None, device=None)
            with patch.multiple(matrix, invoke=invoke, production_spirv=lambda *_: {"status": "passed"},
                                run_registered_tests=lambda *_, **_kwargs: {"status": "passed", "tests": []},
                                probe_renderer=lambda *_: ({"status": "passed"}, TELEMETRY),
                                run_correctness=correctness, read_validation_manifest=lambda _: (root, {}),
                                environment_for_run=lambda: {}, CPU_TESTS=(), SPIRV_TESTS=(), GPU_TESTS=()):
                self.assertEqual(matrix.run_matrix(args), 0)
            report = json.loads((args.output / "matrix.json").read_bytes())
            self.assertEqual(report["phases"]["native-correctness"]["matchedCaptures"], 1)
            inputs = {record["path"]: record for record in report["inputFiles"]}
            for path in (scene, coordinates, albedo, correctness_lane.CORNELL):
                path = path.resolve()
                self.assertEqual(inputs.get(str(path)), fingerprint(path))

    def test_timing_matrix_rejects_malformed_startup_ddgi_receipt(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            exe = root / "renderer"
            exe.write_bytes(b"fixture")
            scene, _, _ = write_external_scene(root, ".gltf")

            def invoke(command, log, **_):
                self.assertEqual(command, ["vulkaninfo", "--text", "--show-formats"])
                log.write_text(GPU, encoding="utf-8")
                return {"status": "passed", "log": str(log)}

            args = SimpleNamespace(output=root / "output", mode="timing", build_dir=root, exe=exe,
                                   configuration="Release", scene=scene, timeout=1,
                                   vulkaninfo="vulkaninfo", select_device=None, device=None,
                                   warmup=1, samples=1, repeats=1, width=160, height=120)
            malformed = dict(TELEMETRY, validationEnabled=False, ddgi=None)
            escaped, exit_code = None, None
            with patch.multiple(matrix, invoke=invoke,
                                probe_renderer=lambda *_: ({"status": "passed"}, malformed),
                                environment_for_run=lambda: {}), patch.object(matrix, "run_timing") as timing:
                try:
                    exit_code = matrix.run_matrix(args)
                except (TypeError, AttributeError) as error:
                    # Preserve the legacy exception only long enough to inspect
                    # its durable receipt, which must never claim a pass.
                    escaped = error
            report = json.loads((args.output / "matrix.json").read_bytes())
            self.assertEqual(report["status"], "failed", "Malformed startup telemetry produced a passing matrix receipt")
            self.assertIn("DDGI support or activity", report["failure"])
            self.assertIsNone(escaped, f"The matrix did not handle malformed startup telemetry: {escaped}")
            self.assertEqual(exit_code, 1)
            timing.assert_not_called()

            reason = "DDGI fallback: Ray surface buffers exceed current memory heap headroom"
            limited = dict(malformed, ddgi={"enabled": True, "supported": True, "active": False, "status": reason,
                                            "updatedProbes": 0, "tracedRays": 0, "updateFrame": 0,
                                            "asyncSubmittedUpdates": 0, "asyncPublishedUpdates": 0})
            args.output = root / "limited"
            with patch.multiple(matrix, invoke=invoke,
                                probe_renderer=lambda *_: ({"status": "passed"}, limited),
                                environment_for_run=lambda: {}), patch.object(matrix, "run_timing") as timing:
                self.assertEqual(matrix.run_matrix(args), 2)
            report = json.loads((args.output / "matrix.json").read_bytes())
            self.assertEqual(report["status"], "unsupported")
            self.assertEqual(report["phases"]["release-timing"]["reason"], reason)
            timing.assert_not_called()

    def test_matrix_rejects_registered_shader_different_from_initial_snapshot(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            exe = root / "renderer"
            exe.write_bytes(b"fixture")
            scene, _, _ = write_external_scene(root, ".gltf")
            shader = root / "spv_shaders" / "ddgi_update.comp.spv"
            shader.parent.mkdir()
            original, replacement = b"initial shader", b"shader used by the registered contract"
            shader.write_bytes(original)
            expected = fingerprint(shader)
            cpu_contract = "ddgi_python_regressions"
            contract = "ddgi_lookup_spirv_validation"

            def invoke(command, log, **_):
                if command[0] == "ctest":
                    shader.write_bytes(replacement)
                    log.write_text(json.dumps({"tests": [
                        {"name": cpu_contract, "command": ["cpu-tests"]},
                        {"name": contract, "command": ["spirv-val", str(shader)]},
                    ]}), encoding="utf-8")
                elif command[0] != "cpu-tests":
                    self.assertEqual(command, ["spirv-val", str(shader)])
                    self.assertEqual(shader.read_bytes(), replacement)
                return {"status": "passed", "log": str(log)}

            def production_spirv(*_):
                shader.write_bytes(original)
                return {"status": "passed"}

            args = SimpleNamespace(output=root / "output", mode="cpu", build_dir=root, exe=exe,
                                   configuration="Release", scene=scene, timeout=1, ctest="ctest",
                                   spirv_val="spirv-val")
            with patch.multiple(matrix, invoke=invoke, production_spirv=production_spirv,
                                environment_for_run=lambda: {}, CPU_TESTS=(cpu_contract,), SPIRV_TESTS=(contract,)):
                exit_code = matrix.run_matrix(args)
            report = json.loads((args.output / "matrix.json").read_bytes())
            self.assertEqual(fingerprint(shader), expected)
            self.assertIn(expected, report["inputFiles"])
            self.assertEqual(report["phases"]["contract-spirv"]["status"], "failed")
            self.assertEqual((exit_code, report["status"]), (1, "failed"))

    def startup_capture(self, root, mutate=None, log_text=LAYER_LOG + SYNC_STATUS):
        state = dict(TELEMETRY, resolution=[160, 120], ddgi={"active": True, "supported": True})

        def execute(command, log, **_):
            image = root / "startup.png"
            sidecar = Path(f"{image}.capture.json")
            Image.new("RGB", (160, 120), (40, 80, 120)).save(image)
            metadata = {"schemaVersion": 1, "build": state["build"], "width": 160, "height": 120,
                        "source": "viewport", "includesUi": False, "displayMode": 0, "colorSpace": "sRGB"}
            if mutate:
                mutate(image, metadata)
            if metadata:
                sidecar.write_text(json.dumps(metadata), encoding="utf-8")
            image.with_suffix(".telemetry.json").write_text(json.dumps(state), encoding="utf-8")
            log.write_text(log_text, encoding="utf-8")
            return {"command": command, "log": str(log), "status": "passed", "exitCode": 0}

        return matrix.probe_renderer(root / "renderer", root / "scene.bim", root, {}, True, execute)

    def test_startup_requires_decoded_png_and_matching_sidecar(self):
        mutations = {
            "missing PNG": lambda image, _: image.unlink(),
            "empty PNG": lambda image, _: image.write_bytes(b""),
            "signature only": lambda image, _: image.write_bytes(b"\x89PNG\r\n\x1a\n"),
            "missing sidecar": lambda _, metadata: metadata.clear(),
            "another build": lambda _, metadata: metadata.update(build={"revision": "another"}),
            "different dimensions": lambda _, metadata: metadata.update(width=159),
            "wrong capture source": lambda _, metadata: metadata.update(source="window"),
            "UI included": lambda _, metadata: metadata.update(includesUi=True),
        }
        for name, mutate in mutations.items():
            with self.subTest(artifact=name), tempfile.TemporaryDirectory() as directory:
                with self.assertRaises(ValueError):
                    self.startup_capture(Path(directory), mutate)

    def test_startup_preserves_receipt_and_records_valid_artifact_hashes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            result, state = self.startup_capture(root)
            self.assertEqual(result["status"], "passed")
            self.assertEqual(result["synchronizationValidationInstances"], 1)
            self.assertEqual(result["build"], TELEMETRY["build"])
            self.assertEqual(result["ddgi"], state["ddgi"])
            self.assertEqual(result["telemetry"], str(root / "startup.telemetry.json"))
            artifact = result["capture"]
            self.assertEqual(artifact["image"], str(root / "startup.png"))
            self.assertEqual(artifact["sidecar"], str(root / "startup.png.capture.json"))
            for path_key, digest_key in (("image", "imageSha256"), ("sidecar", "sidecarSha256")):
                self.assertEqual(artifact[digest_key], hashlib.sha256(Path(artifact[path_key]).read_bytes()).hexdigest())

    def test_startup_rejects_loaded_layer_with_synchronization_disabled(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(RuntimeError, "without synchronization validation"):
                self.startup_capture(Path(directory), log_text=LAYER_LOG + VALIDATION_STATUS)

    def test_only_exr_validation_requires_opencv(self):
        program = dedent("""\
            import contextlib
            import io
            from pathlib import Path
            import sys
            from unittest.mock import patch

            sys.modules["cv2"] = None
            import run_device_matrix as matrix
            import ddgi_queue_runtime_regression as queues

            help_output = io.StringIO()
            with patch.object(sys, "argv", ["matrix", "--help"]), contextlib.redirect_stdout(help_output):
                try:
                    matrix.main()
                except SystemExit as error:
                    assert error.code == 0
            assert "--mode" in help_output.getvalue()

            for mode in ("cpu", "timing"):
                args = ["matrix", "--mode", mode, "--build-dir", ".", "--output", "unused"]
                with patch.object(sys, "argv", args), patch.object(matrix, "run_matrix", return_value=0) as run:
                    assert matrix.main() == 0
                    assert run.call_args.args[0].mode == mode

            try:
                queues.read_sample(Path("unused.exr"), (640, 480), "deferred-raster", "test")
            except ValueError as error:
                assert "requires OpenCV with OpenEXR support" in str(error)
            else:
                raise AssertionError("Reading an EXR did not require OpenCV")
            """)
        check = subprocess.run([sys.executable, "-B", "-c", program], cwd=Path(__file__).resolve().parent,
                               capture_output=True, text=True, timeout=30)
        self.assertEqual(check.returncode, 0, check.stderr)

    def test_full_inventory_retains_limits_formats_and_queue_caps(self):
        device = select_device(parse_vulkaninfo(GPU), "01234567-89ab-cdef-0123-456789abcdef")
        self.assertEqual(device["identity"]["raw"]["driverVersion"], "7.8.9 (12345)")
        self.assertEqual(device["limits"]["maxPerStageDescriptorSamplers"], 32)
        self.assertEqual(device["queueFamilies"][0]["queueCount"], 2)
        self.assertTrue(device["features"]["timelineSemaphore"])
        self.assertFalse(device["features"]["rayQuery"])
        self.assertEqual(device["formats"]["VK_FORMAT_R16G16B16A16_SFLOAT"]["optimalTilingFeatures"],
                         ["FORMAT_FEATURE_STORAGE_IMAGE_BIT"])

    def test_explicit_index_does_not_hide_an_indistinguishable_device(self):
        second = GPU.replace("GPU0:", "GPU1:").replace("01234567-89ab-cdef-0123-456789abcdef",
                                                     "01234567-89ab-cdef-0123-456789abcdee")
        inventory = parse_vulkaninfo(GPU + second)
        with self.assertRaises(ValueError):
            match_capture_device(inventory, TELEMETRY, intended_device=0)
        unique = dict(TELEMETRY, deviceUUID="01234567-89ab-cdef-0123-456789abcdef")
        self.assertEqual(match_capture_device(inventory, unique, intended_device=0)["deviceIndex"], 0)

    def test_explicit_index_rejects_another_devices_capture(self):
        other = GPU.replace("GPU0:", "GPU1:").replace("0x1234", "0x1235").replace("Example Adapter", "Other Adapter")
        with self.assertRaises(ValueError):
            match_capture_device(parse_vulkaninfo(GPU + other), TELEMETRY, intended_device=1)

    def test_pin_needs_a_renderer_uuid_even_with_one_inventory_device(self):
        inventory = parse_vulkaninfo(GPU)
        self.assertEqual(match_renderer_device(inventory, TELEMETRY, 0)["deviceIndex"], 0)
        with self.assertRaisesRegex(ValueError, "must be confirmed by a capture UUID"):
            match_renderer_device(inventory, TELEMETRY, 0, require_uuid=True)
        with self.assertRaisesRegex(ValueError, "matched 0 inventory adapters"):
            match_renderer_device(inventory, dict(TELEMETRY, deviceUuid=SECOND_UUID), 0, require_uuid=True)
        matched = match_renderer_device(inventory, dict(TELEMETRY, deviceUuid=FIRST_UUID), 0, require_uuid=True)
        self.assertEqual(matched["captureIdentity"]["deviceUuid"], FIRST_UUID)

    def test_lane_must_keep_its_validation_mode_and_build(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "frame.json"
            path.write_text(json.dumps(TELEMETRY), encoding="utf-8")
            result = {"passed": True, "captures": [str(path)]}
            inventory = parse_vulkaninfo(GPU)
            self.assertEqual(receipt(result, inventory, 0, True, TELEMETRY["build"])["matchedCaptures"], 1)
            self.assertEqual(receipt(result, inventory, 0, False, TELEMETRY["build"])["status"], "failed")
            self.assertEqual(receipt(result, inventory, 0, True, {"revision": "another"})["status"], "failed")
            other = Path(directory) / "other-frame.json"
            path.write_text(json.dumps(dict(TELEMETRY, deviceUuid=FIRST_UUID)), encoding="utf-8")
            result = {"passed": True, "captures": [str(path), str(other)]}
            for state in (TELEMETRY, dict(TELEMETRY, deviceUuid=SECOND_UUID)):
                other.write_text(json.dumps(state), encoding="utf-8")
                failure = receipt(result, inventory, 0, True, TELEMETRY["build"], require_uuid=True)
                self.assertEqual(failure["status"], "failed")
                self.assertIn(str(other), failure["captureVerificationFailure"])
                self.assertFalse(failure["passed"])

    def test_verified_fallback_preserves_partial_coverage(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "fallback.json"
            capture.write_text(json.dumps(dict(TELEMETRY, deviceUUID=FIRST_UUID)), encoding="utf-8")
            fallback = {"passed": True, "status": "partial", "captures": [str(capture)],
                        "nativeDdgiSupported": False}
            inventory = parse_vulkaninfo(GPU)
            verified = receipt(fallback.copy(), inventory, 0, True, TELEMETRY["build"], require_uuid=True)
            self.assertTrue(verified["passed"])
            self.assertEqual(verified["matchedCaptures"], 1)
            self.assertEqual(matrix_status("correctness", Counter(["passed", verified["status"]]), None), "partial")

            capture.write_text(json.dumps(dict(TELEMETRY, deviceUUID=SECOND_UUID)), encoding="utf-8")
            rejected = receipt(fallback.copy(), inventory, 0, True, TELEMETRY["build"], require_uuid=True)
            self.assertEqual(rejected["status"], "failed")
            self.assertFalse(rejected["passed"])
            self.assertIn(str(capture), rejected["captureVerificationFailure"])

    def test_native_fallback_requires_both_raster_techniques(self):
        for forward_supported, forward_reason, expected_status in (
                (False, "Forward capability unavailable", "partial"),
                (True, "Running", "failed"),
                (False, "", "failed")):
            with self.subTest(forward_supported=forward_supported, forward_reason=forward_reason):
                with tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    renderer = root / "renderer"
                    renderer.write_bytes(b"fixture")
                    calls = []

                    def capture(case, _renderer, _output, environment, _timeout, _revision, report,
                                _check_layers, *, frame_check):
                        forced = "--no-ray-query" in case.extra
                        calls.append((case.technique, forced, environment["CONTAINER_DDGI_ASYNC_QUEUE"],
                                      case.extra[case.extra.index("--sky"):] if "--sky" in case.extra else ()))
                        if forced:
                            self.assertIs(frame_check, correctness_lane.check_forced_fallback_frames)
                            self.assertEqual(case.frame_count, 6)
                            self.assertEqual(correctness_lane.read_json(case.sequence), {
                                "schemaVersion": 1, "frames": 6, "sampleFrames": list(range(1, 7)),
                                "events": [{"frame": 2, "ddgiEnabled": False}, {"frame": 4, "ddgiEnabled": True},
                                           {"frame": 5, "environmentYaw": 37}],
                            })
                        supported, reason = False, correctness_lane.FORCED_NO_RAY_QUERY_REASON
                        if not forced:
                            if case.technique == "forward-raster":
                                supported, reason = forward_supported, forward_reason
                            else:
                                reason = "Deferred capability unavailable"
                        state = {"ddgi": {"enabled": True, "supported": supported, "active": supported,
                                         "status": reason, "updatedProbes": int(supported),
                                         "tracedRays": int(supported), "updateFrame": int(supported),
                                         "queueRoute": "serialized", "settings": {"asyncCompute": True},
                                         "graphicsQueueFamily": 0, "asyncActive": False,
                                         "asyncSubmittedUpdates": 0, "asyncPublishedUpdates": 0},
                                 "rayShadows": {"supported": False, "active": False}}
                        if not forced:
                            frame_check(case, [state])
                        result = {"name": case.name, "passed": True}
                        report["cases"].append(result)
                        return result, state

                    with (patch.object(correctness_lane, "validation_layer", return_value=(None, {}, lambda _: None)),
                          patch.object(correctness_lane.run_glass, "runtime_shader_hashes", return_value={}),
                          patch.object(correctness_lane, "runtime_case", side_effect=capture),
                          patch.object(correctness_lane, "run_native_cases") as native_cases):
                        result = correctness_lane.run_correctness(renderer, root / "results", "verified", root)
                    native_cases.assert_not_called()
                    flat_sky = ("--sky", "plain", "--sky-horizon", "0", "0", "0")
                    expected_calls = [("deferred-raster", True, "serialized", flat_sky),
                                      ("forward-raster", True, "serialized", flat_sky),
                                      ("deferred-raster", False, "auto", ()), ("forward-raster", False, "auto", ())]
                    if expected_status == "partial":
                        expected_calls.extend((technique, False, "auto", flat_sky)
                                              for technique in ("deferred-raster", "forward-raster"))
                    self.assertEqual(calls, expected_calls)
                    self.assertEqual(result["status"], expected_status)
                    self.assertEqual(result["passed"], expected_status == "partial")
                    if expected_status == "partial":
                        self.assertFalse(result["nativeDdgiSupported"])
                        self.assertEqual({technique: probe["fallbackReason"]
                                          for technique, probe in result["nativeAvailability"].items()},
                                         {"deferred-raster": "Deferred capability unavailable",
                                          "forward-raster": forward_reason})
                        self.assertEqual({technique: probe["fallbackCase"]
                                          for technique, probe in result["nativeAvailability"].items()},
                                         {technique: f"native-fallback-{technique}"
                                          for technique in ("deferred-raster", "forward-raster")})
                    else:
                        message = "disagree" if forward_supported else "Capability fallback must report a reason"
                        self.assertIn(message, result["failure"])

    def test_fallback_requires_specific_reason_for_the_actual_cause(self):
        disabled = "DDGI unavailable: ray queries (disabled by configuration)"
        limit = "DDGI unavailable: maxBoundDescriptorSets is 4 (requires 5)"
        extension = "DDGI unavailable: ray queries (missing VK_KHR_ray_query)"
        generic = "DDGI unavailable: ray queries, descriptor limits or atlas formats unsupported"
        state = {"ddgi": {"enabled": True, "supported": False, "active": False, "updatedProbes": 0,
                          "tracedRays": 0, "updateFrame": 0, "asyncSubmittedUpdates": 0, "asyncPublishedUpdates": 0},
                 "rayShadows": {"supported": False, "active": False}}
        for reason, forced_off, accepted in ((disabled, True, True), (limit, False, True), (extension, False, True),
                                             (extension, True, False), (generic, True, False),
                                             (generic, False, False), (" ", False, False)):
            state["ddgi"]["status"] = reason
            with self.subTest(reason=reason, forced_off=forced_off):
                if accepted:
                    self.assertEqual(correctness_lane.check_fallback(state, forced_off=forced_off), reason)
                else:
                    with self.assertRaises(AssertionError):
                        correctness_lane.check_fallback(state, forced_off=forced_off)

    def test_forced_fallback_preserves_reason_across_toggle_and_scene_reset(self):
        case = correctness_lane.runtime.Case("forced-test", frame_count=6, kind="unsupported")

        def good_frames():
            return [{"frame": frame, "ddgi": {"enabled": enabled, "supported": False, "active": False,
                        "status": correctness_lane.FORCED_NO_RAY_QUERY_REASON if enabled else "DDGI disabled",
                        "historyResets": int(frame >= 5), "selectedProbes": [],
                        **dict.fromkeys(("updatedProbes", "tracedRays", "updateFrame", "firstProbe", "nextProbe"), 0)},
                     "rayShadows": {"supported": False, "active": False},
                     "taa": {"resetReason": "environment rotation changed" if frame >= 5 else ""}}
                    for frame, enabled in enumerate((True, False, False, True, True, True), 1)]

        correctness_lane.check_forced_fallback_frames(case, good_frames())
        for frame, key, value, diagnostic in (
                (2, "enabled", True, "enabled=False"),
                (4, "status", "DDGI disabled", "enabled=True"),
                (5, "status", "DDGI waiting: scene history reset", "enabled=True"),
                (5, "historyResets", 0, "did not reset"),
                (3, "tracedRays", 1, "tracedRays must remain zero")):
            frames = good_frames()
            frames[frame - 1]["ddgi"][key] = value
            with self.subTest(frame=frame, key=key), self.assertRaisesRegex(AssertionError, diagnostic):
                correctness_lane.check_forced_fallback_frames(case, frames)

    def test_timing_reports_and_verifies_optional_adapter_uuid(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "timing.json"
            state = dict(TELEMETRY, validationEnabled=False)
            capture.write_text(json.dumps(dict(state, deviceUUID=FIRST_UUID.upper())), encoding="utf-8")
            observed = _verify_capture(capture, {"deviceUuid": FIRST_UUID}, None)
            self.assertEqual(observed["adapter"]["deviceUuid"], FIRST_UUID)
            for next_state in (state, dict(state, deviceUuid=SECOND_UUID)):
                capture.write_text(json.dumps(next_state), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "adapter deviceUuid"):
                    _verify_capture(capture, {"deviceUuid": FIRST_UUID}, observed)
            capture.write_text(json.dumps(state), encoding="utf-8")
            self.assertNotIn("deviceUuid", _verify_capture(capture, {"deviceId": state["deviceId"]}, None)["adapter"])

    def test_default_gtest_success_does_not_count_all_skips_as_executed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            old_xml = root / "build.xml"
            old_xml.write_text("existing result", encoding="utf-8")
            inventory = {"gpu-contract": {"command": ["contract", f"--gtest_output=xml:{old_xml}"]}}

            def invoke(command, log, **_):
                report = Path(command[-1].removeprefix("--gtest_output=xml:"))
                report.write_text('<testsuites><testsuite><testcase name="Query" classname="Gpu">'
                                  '<skipped>ray queries unavailable</skipped></testcase></testsuite></testsuites>',
                                  encoding="utf-8")
                return {"command": command, "log": str(log), "status": "passed", "exitCode": 0}

            gpu = run_registered_tests(inventory, inventory, root, root / "gpu", invoke, fingerprint, {},
                                       allow_skips=True)
            cpu = run_registered_tests(inventory, inventory, root, root / "cpu", invoke, fingerprint, {})
            self.assertEqual(gpu["status"], "untested")
            self.assertEqual(gpu["tests"][0]["cases"][0]["reason"], "ray queries unavailable")
            self.assertEqual(cpu["status"], "failed")
            self.assertEqual(old_xml.read_text(encoding="utf-8"), "existing result")

    def test_gpu_receipt_requires_layer_insertion_and_a_clean_log(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            inventory = {"gpu-contract": {"command": ["contract", "--gtest_output=xml:original.xml"]}}
            for label, log_contents, expected in (("clean", LAYER_LOG + SYNC_STATUS, "passed"),
                                                  ("missing-layer", "", "failed"),
                                                  ("missing-status", LAYER_LOG, "failed"),
                                                  ("sync-disabled", LAYER_LOG + VALIDATION_STATUS, "failed"),
                                                  ("hazard", LAYER_LOG + SYNC_STATUS + "SYNC-HAZARD-WRITE-AFTER-READ", "failed")):
                with self.subTest(label=label):
                    def invoke(command, log, **_):
                        report = Path(command[-1].removeprefix("--gtest_output=xml:"))
                        report.write_text('<testsuites><testsuite><testcase name="Trace" classname="Gpu" '
                                          'status="run" result="completed" /></testsuite></testsuites>',
                                          encoding="utf-8")
                        log.write_text(log_contents, encoding="utf-8")
                        return {"command": command, "log": str(log), "status": "passed", "exitCode": 0}

                    result = run_registered_tests(inventory, inventory, root, root / label, invoke,
                                                  fingerprint, {}, verify_validation=True)
                    self.assertEqual(result["status"], expected)

    def test_pinned_contract_rejects_missing_or_mixed_devices(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            inventory = {"gpu-contract": {"command": ["contract", "--gtest_output=xml:original.xml"],
                                          "properties": [{"name": "ENVIRONMENT",
                                                          "value": [f"{DEVICE_UUID_ENV}={FIRST_UUID}"]}]}}
            for number, (markers, expected) in enumerate((
                    ((SECOND_UUID, SECOND_UUID), "partial"), ((), "failed"), ((FIRST_UUID,), "failed"),
                    ((FIRST_UUID, SECOND_UUID), "failed"))):
                with self.subTest(markers=markers):
                    def invoke(command, log, *, environment, **_):
                        self.assertEqual(environment[DEVICE_UUID_ENV], SECOND_UUID)
                        xml = Path(command[-1].removeprefix("--gtest_output=xml:"))
                        xml.write_text('<testsuite><testcase name="Run" classname="Gpu" status="run" result="completed" />'
                                       '<testcase name="Skipped" classname="Gpu"><skipped/></testcase></testsuite>',
                                       encoding="utf-8")
                        log.write_text("".join(f"[Vulkan] Vulkan device UUID selected: {uid}\n" for uid in markers),
                                       encoding="utf-8")
                        return {"log": str(log), "status": "passed"}

                    result = run_registered_tests(inventory, inventory, root, root / str(number), invoke,
                                                  fingerprint, {}, allow_skips=True, expected_device_uuid=SECOND_UUID)
                    self.assertEqual(result["status"], expected)
                    self.assertEqual(result["tests"][0]["deviceSelection"]["observedUuids"], sorted(set(markers)))

    def test_matrix_pins_the_second_adapter_for_every_gpu_lane(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            exe = root / "staged" / "renderer"
            exe.parent.mkdir()
            scene, manifest = root / "scene.bim", root / "validation.json"
            for path in (exe, scene, manifest):
                path.write_bytes(b"fixture")
            build_shader = root / "spv_shaders" / "ddgi_update.comp.spv"
            staged_shader = exe.parent / "spv_shaders" / build_shader.name
            for path, content in ((build_shader, b"GPU contract shader"), (staged_shader, b"staged shader")):
                path.parent.mkdir()
                path.write_bytes(content)
            observed = []
            gpu_test = "ddgi_gpu_tests"
            ctest = [{"name": gpu_test, "command": [gpu_test],
                      "properties": [{"name": "REQUIRED_FILES", "value": [str(build_shader)]}]}]
            second = GPU.replace("GPU0:", "GPU1:").replace(FIRST_UUID, SECOND_UUID)

            def invoke(command, log, *, environment, **_):
                if command[0] == "ctest":
                    log.write_text(json.dumps({"tests": ctest}), encoding="utf-8")
                elif command[0] == "vulkaninfo":
                    self.assertNotIn(DEVICE_UUID_ENV, environment)
                    log.write_text(GPU + second, encoding="utf-8")
                else:
                    self.assertEqual(command, [gpu_test])
                    observed.append(("gpu-contract", environment[DEVICE_UUID_ENV]))
                    log.write_text(LAYER_LOG + SYNC_STATUS +
                                   f'Vulkan device UUID selected: {SECOND_UUID}\n', encoding="utf-8")
                return {"log": str(log), "status": "passed"}

            def probe(_exe, _scene, _output, environment, validated, _execute):
                observed.append(("startup", environment[DEVICE_UUID_ENV]))
                state = dict(TELEMETRY, deviceUuid=SECOND_UUID, validationEnabled=validated,
                             ddgi={"active": True, "supported": True})
                return {"status": "passed"}, state

            def lane(name, output, environment, validated):
                observed.append((name, environment[DEVICE_UUID_ENV]))
                output.mkdir()
                capture = output / "frame.json"
                capture.write_text(json.dumps(dict(TELEMETRY, validationEnabled=validated, deviceUuid=SECOND_UUID)),
                                   encoding="utf-8")
                return {"passed": True, "captures": [str(capture)]}

            def correctness(_exe, output, _revision, _manifest, *, timeout, environment):
                return lane("correctness", output, environment, True)

            def timing(_exe, _scene, output, environment, adapter, *, timeout, config):
                self.assertEqual(adapter["deviceUuid"], SECOND_UUID)
                return lane("timing", output, environment, False)

            args = SimpleNamespace(output=root / "output", mode="all", build_dir=root, exe=exe,
                                   configuration="Release", scene=scene, timeout=1, ctest="ctest",
                                   spirv_val="spirv-val", vulkaninfo="vulkaninfo", device=None, select_device=1,
                                   validation_layer=manifest, warmup=48, samples=4, repeats=1, width=240, height=180)
            with patch.multiple(matrix, invoke=invoke, probe_renderer=probe, run_correctness=correctness,
                                run_timing=timing, environment_for_run=lambda: {},
                                read_validation_manifest=lambda _: (manifest, {}),
                                production_spirv=lambda *args: {"status": "passed"},
                                CPU_TESTS=(), SPIRV_TESTS=(), GPU_TESTS=(gpu_test,)):
                self.assertEqual(matrix.run_matrix(args), 0)
            report = json.loads((args.output / "matrix.json").read_bytes())
            self.assertEqual(report["deviceSelection"]["uuid"], SECOND_UUID)
            self.assertEqual(report["device"]["deviceIndex"], 1)
            self.assertEqual(report["otherEnumeratedAdapters"][0]["status"], "untested")
            self.assertEqual(report["phases"]["gpu-contracts"]["status"], "passed")
            contract = report["phases"]["gpu-contracts"]["tests"][0]
            self.assertEqual(contract["shaderInputs"], [fingerprint(build_shader)])
            for shader in (build_shader, staged_shader):
                self.assertIn(fingerprint(shader), report["inputFiles"])
            self.assertEqual(observed, [(name, SECOND_UUID) for name in ("startup", "gpu-contract", "correctness", "timing")])

    def test_unsupported_timing_and_mixed_coverage_are_explicit(self):
        phases = Counter(unsupported=1)
        self.assertEqual(matrix_status("timing", phases, None), "unsupported")
        self.assertEqual(matrix_status("all", Counter(passed=3, unsupported=1), None), "partial")
        self.assertEqual(matrix_status("all", Counter(passed=3, failed=1), None), "failed")


if __name__ == "__main__":
    unittest.main()
