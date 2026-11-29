"""CPU checks for validation settings at DDGI subprocess launch boundaries."""

import contextlib
import io
import json
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import device_matrix_correctness as correctness
import device_matrix_timing as timing
import device_matrix_validation as validation
from device_matrix_ctest import DEVICE_UUID_ENV
import run_device_matrix as matrix


SETTINGS_OVERRIDES = {
    "VK_KHRONOS_VALIDATION_VALIDATE_SYNC": "0",
    "VK_VALIDATION_VALIDATE_SYNC": "FALSE",
    "VK_VALIDATE_SYNC": "false",
    "VK_LAYER_VALIDATE_SYNC": "0",
    "VK_LAYER_ENABLES": "VK_VALIDATION_FEATURE_ENABLE_DEBUG_PRINTF_EXT",
    "VK_LAYER_DISABLES": "VK_VALIDATION_FEATURE_DISABLE_ALL_EXT",
    "VK_VALIDATION_ENABLES": "VK_VALIDATION_FEATURE_ENABLE_DEBUG_PRINTF_EXT",
    "VK_VALIDATION_DISABLES": "VK_VALIDATION_FEATURE_DISABLE_CORE_CHECKS_EXT",
    "VK_KHRONOS_VALIDATION_REPORT_FLAGS": "error",
    "VK_LAYER_LOG_FILENAME": "inherited.log",
}
FORCING_OVERRIDES = {
    "VK_INSTANCE_LAYERS": "VK_LAYER_fixture_forced",
    "VK_LOADER_LAYERS_ENABLE": "*",
    "VK_LOADER_LAYERS_ALLOW": "*",
    "VK_LAYER_SETTINGS_PATH": "inherited-settings",
    "VK_LAYER_PATH": "inherited-layer-directory",
    "VK_ADD_LAYER_PATH": "competing-layer-directory",
    "VK_LOADER_DEBUG": "error",
    "VK_LOADER_LAYERS_DISABLE": "*Overlay*,VK_LAYER_fixture_disabled",
}
DRIVER_SELECTORS = {
    "VK_DRIVER_FILES": "selected-driver.json",
    "VK_ICD_FILENAMES": "legacy-driver.json",
    "VK_ADD_DRIVER_FILES": "extra-driver.json",
    "VK_LOADER_DRIVERS_SELECT": "*selected*",
    "VK_LOADER_DRIVERS_DISABLE": "*unrelated-driver*",
    "MESA_VK_DEVICE_SELECT": "1002:1234",
    "DRI_PRIME": "1",
    DEVICE_UUID_ENV: "01234567-89ab-cdef-0123-456789abcdef",
    "DDGI_TEST_UNRELATED": "preserved",
}
INHERITED = SETTINGS_OVERRIDES | FORCING_OVERRIDES | DRIVER_SELECTORS
STOP = "CPU test stopped before native renderer launch"
# Status formats observed in native SDK 1.4.363 and 1.4.328.1 control logs.
MODERN_SYNC_STATUS = (
    "Validation Information: [ CURRENT-VALIDATION-ENABLED ] | MessageID = 0xfd7b2292\n"
    "vkCreateInstance(): Current Validation Enabled:\n"
    "  - Core Checks\n"
    "  - Synchronization\n\n"
)
LEGACY_SYNC_STATUS = (
    "Validation Information: [ WARNING-CreateInstance-status-message ] | MessageID = 0x23dfd876\n"
    "vkCreateInstance(): Khronos Validation Layer Active:\n"
    "    Current Enables: VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT.\n"
    "    Current Disables: None.\n\n"
)


class SyncValidationStatusTests(unittest.TestCase):
    def test_native_status_formats_count_each_enabled_instance(self):
        for log, expected in ((MODERN_SYNC_STATUS, 1), (LEGACY_SYNC_STATUS, 1),
                              (MODERN_SYNC_STATUS + LEGACY_SYNC_STATUS, 2),
                              (MODERN_SYNC_STATUS.replace("\n", "\r\n"), 1)):
            with self.subTest(log=log):
                self.assertEqual(validation.require_sync_validation(log), expected)

    def test_missing_or_any_disabled_instance_cannot_attest_sync_validation(self):
        modern_off = MODERN_SYNC_STATUS.replace("  - Synchronization\n", "")
        legacy_off = LEGACY_SYNC_STATUS.replace("VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT", "None")
        for log in ("", 'Inserted device layer "VK_LAYER_KHRONOS_validation"\nSynchronization\n',
                    modern_off, legacy_off, MODERN_SYNC_STATUS + legacy_off, LEGACY_SYNC_STATUS + modern_off):
            with self.subTest(log=log):
                with self.assertRaises(ValueError):
                    validation.require_sync_validation(log)


class ValidationEnvironmentTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.exe = self.root / "renderer"
        self.scene = self.root / "scene.bim"
        self.manifest = self.root / correctness.LAYER_MANIFEST
        self.exe.write_bytes(b"renderer identity fixture")
        self.scene.write_bytes(b"scene identity fixture")
        (self.root / "layer-library").write_bytes(b"not a Vulkan library")
        self.manifest.write_text(json.dumps({"layer": {"name": correctness.VALIDATION,
            "library_path": "layer-library", "api_version": "1.4.363"}}), encoding="utf-8")

    def assert_driver_selectors(self, environment):
        self.assertEqual({key: environment.get(key) for key in DRIVER_SELECTORS}, DRIVER_SELECTORS)

    def assert_validation_launch(self, environment, output):
        self.assertEqual(sorted(set(SETTINGS_OVERRIDES) & environment.keys()), [])
        self.assert_driver_selectors(environment)
        self.assertEqual(Path(environment["VK_LAYER_PATH"]).resolve(), self.manifest.parent.resolve())
        self.assertNotIn("VK_ADD_LAYER_PATH", environment)
        self.assertEqual(Path(environment["VK_LAYER_SETTINGS_PATH"]).resolve(), output.resolve())
        self.assertEqual(environment["VK_LOADER_DEBUG"], "layer")
        self.assertNotIn("VK_LOADER_LAYERS_ENABLE", environment)
        self.assertEqual(environment["VK_LOADER_LAYERS_ALLOW"], correctness.VALIDATION)
        self.assertIn(environment.get("VK_INSTANCE_LAYERS"), (None, correctness.VALIDATION))
        self.assertEqual(environment["VK_LOADER_LAYERS_DISABLE"], FORCING_OVERRIDES["VK_LOADER_LAYERS_DISABLE"])
        settings = (output / "vk_layer_settings.txt").read_text().replace(" ", "")
        self.assertIn("khronos_validation.validate_core=true", settings)
        self.assertIn("khronos_validation.validate_sync=true", settings)
        self.assertIn("khronos_validation.report_flags=info,warn,error", settings)
        self.assertIn("khronos_validation.log_filename=stdout", settings)

    def test_cleaning_is_idempotent_and_preserves_the_caller_and_driver_selection(self):
        original = dict(INHERITED)
        cleaned = validation.clean_validation_environment(original)
        self.assertIsNot(cleaned, original)
        self.assertEqual(original, INHERITED)
        self.assertFalse(set(SETTINGS_OVERRIDES) & cleaned.keys())
        for key in ("VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_ALLOW",
                    "VK_LAYER_SETTINGS_PATH", "VK_LOADER_DEBUG"):
            self.assertNotIn(key, cleaned)
        self.assert_driver_selectors(cleaned)
        self.assertEqual(validation.clean_validation_environment(cleaned), cleaned)

    def test_matrix_startup_pins_private_sync_settings_despite_inherited_overrides(self):
        output = self.root / "matrix"
        observed = []

        def invoke(command, log, **_):
            log.write_text(json.dumps({"tests": []}) if command[0] == "ctest" else "inventory fixture",
                           encoding="utf-8")
            return {"status": "passed", "log": str(log)}

        def probe(_exe, _scene, _output, environment, validated, _execute):
            observed.append(environment.copy())
            self.assertTrue(validated)
            self.assert_validation_launch(environment, output)
            raise RuntimeError(STOP)

        args = SimpleNamespace(output=output, mode="correctness", build_dir=self.root, exe=self.exe,
                               configuration="Release", scene=self.scene, timeout=1, ctest="ctest",
                               spirv_val="spirv-val", vulkaninfo="vulkaninfo", device=None, select_device=None,
                               validation_layer=self.manifest, warmup=48, samples=4, repeats=1, width=240, height=180)
        with (patch.dict(os.environ, INHERITED),
              patch.multiple(matrix, invoke=invoke, probe_renderer=probe,
                             parse_vulkaninfo=lambda _: {"devices": []}, CPU_TESTS=(), SPIRV_TESTS=(),
                             production_spirv=lambda *args: {"status": "passed"}),
              contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO())):
            parent = dict(os.environ)
            self.assertEqual(matrix.run_matrix(args), 1)
            self.assertEqual(dict(os.environ), parent)
        self.assertEqual(len(observed), 1)
        self.assertEqual(json.loads((output / "matrix.json").read_bytes())["failure"], STOP)

    def test_standalone_correctness_cleans_inherited_and_explicit_settings_at_launch(self):
        for index, overrides in enumerate((None, {}, dict(SETTINGS_OVERRIDES))):
            with self.subTest(overrides=overrides):
                output = self.root / f"correctness-{index}"
                observed = []

                def capture(_case, _renderer, _output, environment, *_args, **_kwargs):
                    observed.append(environment.copy())
                    self.assert_validation_launch(environment, output)
                    self.assertEqual(environment["VK_INSTANCE_LAYERS"], correctness.VALIDATION)
                    raise RuntimeError(STOP)

                with (patch.dict(os.environ, INHERITED), patch.object(correctness, "runtime_case", capture),
                      patch.object(correctness.run_glass, "runtime_shader_hashes", return_value={})):
                    parent = dict(os.environ)
                    report = correctness.run_correctness(self.exe, output, "fixture-revision", self.manifest,
                                                         environment=overrides)
                    self.assertEqual(dict(os.environ), parent)
                self.assertEqual(len(observed), 1)
                self.assertEqual(report["failure"], STOP)

    def test_timing_disables_only_validation_and_keeps_driver_and_other_disable_filters(self):
        shaders = self.root / "spv_shaders"
        shaders.mkdir()
        (shaders / "fixture.spv").write_bytes(b"shader identity fixture")
        case = timing.perf.Case("deferred-raster", "paused", 0)
        observed = []

        def capture(_case, config, _exe, _scene, _output, environment, _timeout):
            observed.append(environment.copy())
            self.assertFalse(config.validation)
            self.assertEqual(sorted(set(SETTINGS_OVERRIDES) & environment.keys()), [])
            for key in ("VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_ALLOW",
                        "VK_LAYER_SETTINGS_PATH"):
                self.assertNotIn(key, environment)
            self.assertEqual(environment["VK_LOADER_DEBUG"], "layer")
            self.assert_driver_selectors(environment)
            self.assertEqual(set(environment["VK_LOADER_LAYERS_DISABLE"].split(",")),
                             {"*Overlay*", "VK_LAYER_fixture_disabled", correctness.VALIDATION})
            return {"name": case.name, "technique": case.technique, "mode": case.mode, "repeat": 1,
                    "passed": False, "failures": [STOP], "frames": []}

        environment = dict(INHERITED)
        with patch.object(timing.perf, "make_cases", return_value=[case]), patch.object(timing.perf, "capture", capture):
            report = timing.run_timing(self.exe, self.scene, self.root / "timing", environment,
                                       {"vendorId": 0x1002, "deviceId": 0x1234})
        self.assertEqual(environment, INHERITED)
        self.assertEqual(len(observed), 1)
        self.assertFalse(report["passed"])
        self.assertIn(STOP, report["failures"][0])


if __name__ == "__main__":
    unittest.main()
