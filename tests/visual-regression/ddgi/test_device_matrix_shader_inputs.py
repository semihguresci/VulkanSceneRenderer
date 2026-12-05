"""CPU evidence checks for runtime shader inputs in the device matrix."""

import hashlib
from pathlib import Path
import tempfile
import unittest

from device_matrix_ctest import registered_shader_inputs, run_registered_tests


class ShaderInputEvidenceTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.build = self.root / "build"
        self.working = self.build / "tests"
        self.working.mkdir(parents=True)
        self.shader = self.build / "test_shaders" / "ddgi_extended_material_contract.comp.spv"
        self.shader.parent.mkdir()
        self.shader.write_bytes(b"the contract shader actually loaded by the GPU executable")
        self.name = "ddgi_extended_material_gpu_tests"
        self.command = [str(self.working / self.name), "--gtest_output=xml:old.xml"]
        self.inventory = {self.name: {
            "command": self.command.copy(),
            "properties": [
                {"name": "WORKING_DIRECTORY", "value": "tests"},
                {"name": "REQUIRED_FILES", "value": ["../test_shaders/" + self.shader.name]},
            ],
        }}
        self.launched = []

    @staticmethod
    def fingerprint(path):
        return {"path": str(path), "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}

    def invoke(self, command, log, *, cwd, environment):
        self.launched.append((command, cwd, environment))
        xml = Path(next(argument.removeprefix("--gtest_output=xml:") for argument in command
                        if argument.startswith("--gtest_output=xml:")))
        xml.write_text('<testsuite><testcase classname="Gpu" name="Run" '
                       'status="run" result="completed" /></testsuite>', encoding="utf-8")
        return {"command": command, "log": str(log), "status": "passed", "exitCode": 0}

    def run_contract(self, invoke=None):
        return run_registered_tests((self.name,), self.inventory, self.build, self.root / "evidence",
                                    invoke or self.invoke, self.fingerprint, {"UNCHANGED": "value"})

    def test_receipt_records_the_baked_extended_material_shader_and_exact_launch(self):
        expected = self.fingerprint(self.shader)
        result = self.run_contract()
        self.assertEqual(result["status"], "passed")
        self.assertEqual(result["tests"][0]["shaderInputs"], [expected])
        self.assertEqual(result["tests"][0]["shader"], expected)
        command, directory, environment = self.launched[0]
        self.assertEqual(command[0], self.command[0])
        self.assertEqual(len(command), len(self.command))
        self.assertEqual(command[1], f"--gtest_output=xml:{self.root / 'evidence' / (self.name + '.xml')}")
        self.assertEqual(directory, self.working)
        self.assertEqual(environment, {"UNCHANGED": "value"})
        self.assertEqual(self.inventory[self.name]["command"], self.command)

    def test_registered_inputs_use_the_build_shader_even_with_a_different_staged_copy(self):
        staged = self.root / "staged" / "spv_shaders" / self.shader.name
        staged.parent.mkdir(parents=True)
        staged.write_bytes(b"different staged renderer shader")
        self.inventory[self.name]["command"].append("../test_shaders/" + self.shader.name)
        self.assertEqual(registered_shader_inputs((self.name,), self.inventory, self.build), [self.shader])
        self.assertNotEqual(self.fingerprint(self.shader)["sha256"], self.fingerprint(staged)["sha256"])

    def test_missing_gpu_declaration_fails_before_launch(self):
        self.inventory[self.name]["properties"].pop()
        with self.assertRaisesRegex(ValueError, "REQUIRED_FILES"):
            registered_shader_inputs((self.name,), self.inventory, self.build)
        result = self.run_contract()
        self.assertEqual(result["status"], "failed")
        self.assertIn("REQUIRED_FILES", result["tests"][0]["reason"])
        self.assertEqual(self.launched, [])

    def test_missing_required_shader_fails_with_its_path_before_launch(self):
        self.shader.unlink()
        result = self.run_contract()
        self.assertEqual(result["status"], "failed")
        self.assertIn(str(self.shader), result["tests"][0]["reason"])
        self.assertEqual(self.launched, [])

    def test_successful_process_cannot_hide_shader_mutation(self):
        expected = self.fingerprint(self.shader)

        def mutate(*args, **kwargs):
            result = self.invoke(*args, **kwargs)
            self.shader.write_bytes(b"replaced while the contract was running")
            return result

        result = self.run_contract(mutate)
        self.assertEqual(result["status"], "failed")
        self.assertIn("Shader inputs changed", result["tests"][0]["reason"])
        self.assertEqual(result["tests"][0]["shaderInputs"], [expected])

    def test_multiple_runtime_shaders_are_all_preserved(self):
        second = self.shader.with_name("second.comp.spv")
        second.write_bytes(b"another runtime shader")
        self.inventory[self.name]["properties"][-1]["value"].append(str(second))
        result = self.run_contract()
        self.assertEqual(result["status"], "passed")
        self.assertEqual(result["tests"][0]["shaderInputs"],
                         [self.fingerprint(self.shader), self.fingerprint(second)])
        self.assertNotIn("shader", result["tests"][0])

    def test_cpu_collection_does_not_require_gpu_only_shader_inputs(self):
        self.inventory["spirv-validation"] = {
            "command": ["spirv-val", "--target-env", "vulkan1.4", str(self.shader)]}
        self.inventory[self.name]["properties"][-1]["value"] = ["missing-gpu-only.comp.spv"]
        self.assertEqual(registered_shader_inputs(("spirv-validation",), self.inventory, self.build),
                         [self.shader])

    def test_missing_registration_remains_the_registered_runner_failure(self):
        self.assertEqual(registered_shader_inputs(("not-registered",), self.inventory, self.build), [])
        result = run_registered_tests(("not-registered",), self.inventory, self.build,
                                      self.root / "evidence", self.invoke, self.fingerprint, {})
        self.assertEqual(result["status"], "failed")
        self.assertIn("registration", result["tests"][0]["reason"])
        self.assertEqual(self.launched, [])


if __name__ == "__main__":
    unittest.main()
