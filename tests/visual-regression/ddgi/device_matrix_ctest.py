"""Execute the registered DDGI CTest commands and preserve their receipts."""

from pathlib import Path
import re
import xml.etree.ElementTree as ET
from device_matrix_validation import VALIDATION_INSERTION, require_sync_validation


CPU_TESTS = (
    "ddgi_python_regressions",
    "ddgi_probe_volume_tests", "ddgi_settings_tests", "ddgi_device_support_tests", "ddgi_volume_fit_tests",
    "ddgi_scene_bounds_tests", "ddgi_volume_set_tests", "ddgi_priority_scheduler_tests",
    "ddgi_preset_tests", "ddgi_async_history_tests", "ddgi_volume_placement_tests",
    "ddgi_bim_room_plan_tests", "bim_ddgi_rooms_tests", "ddgi_volume_scroll_tests",
    "ddgi_scene_changes_tests", "ray_scene_tests", "render_graph_tests",
    "technique_debug_model_tests", "temporal_capture_tests",
    "deferred_directional_lighting_recorder_tests", "forward_raster_lighting_pass_recorder_tests",
)
SPIRV_TESTS = (
    "ddgi_lookup_spirv_validation", "ddgi_transport_spirv_validation",
    "ddgi_extended_material_spirv_validation",
    "ray_surface_spirv_validation", "ray_query_contract_spirv_validation",
)
GPU_TESTS = (
    "ddgi_gpu_tests", "ddgi_lookup_gpu_tests", "ddgi_transport_gpu_tests",
    "ddgi_extended_material_gpu_tests", "ddgi_manager_gpu_tests",
    "ray_scene_gpu_tests", "ray_shadow_surface_gpu_tests",
)
DEVICE_UUID_ENV = "CONTAINER_VULKAN_DEVICE_UUID"
DEVICE_UUID_SELECTION = re.compile(r"Vulkan device UUID selected:[ \t]*([^\r\n]*)")
VALIDATION_ERROR = re.compile(r"VUID-|SYNC-HAZARD|\bValidation Error\b", re.IGNORECASE)


def _working_directory(properties, build):
    build = Path(build).resolve()
    value = properties.get("WORKING_DIRECTORY", str(build))
    if not isinstance(value, (str, Path)):
        raise ValueError("CTest WORKING_DIRECTORY must be a path")
    directory = Path(value)
    return (directory if directory.is_absolute() else build / directory).resolve()


def _required_files(properties, directory):
    values = properties.get("REQUIRED_FILES", [])
    if not isinstance(values, list) or any(not isinstance(value, str) or not value for value in values):
        raise ValueError("CTest REQUIRED_FILES must be a list of paths")
    paths = []
    for value in values:
        path = Path(value)
        path = (path if path.is_absolute() else directory / path).resolve()
        if not path.is_file():
            raise ValueError(f"CTest required input is not a file: {path}")
        paths.append(path)
    return paths


def registered_shader_inputs(names, inventory, build):
    """Resolve SPIR-V arguments and baked shader inputs declared by CTest.

    GPU contracts declare their runtime-loaded shaders through REQUIRED_FILES.
    These paths belong to the test build, which can differ from a staged
    renderer's shader directory. Missing registrations remain runner failures.
    """
    paths = []
    for name in names:
        spec = inventory.get(name)
        if not spec or not spec.get("command"):
            continue
        properties = {row["name"]: row["value"] for row in spec.get("properties", [])}
        directory = _working_directory(properties, build)
        declared = [path for path in _required_files(properties, directory) if path.suffix.lower() == ".spv"]
        if name in GPU_TESTS and not declared:
            raise ValueError(f"{name}: CTest REQUIRED_FILES must declare the runtime shader inputs")
        paths.extend(declared)
        for argument in spec["command"][1:]:
            if not argument.lower().endswith(".spv"):
                continue
            path = Path(argument)
            path = (path if path.is_absolute() else directory / path).resolve()
            if not path.is_file():
                raise ValueError(f"{name}: shader input is not a file: {path}")
            paths.append(path)
    return list(dict.fromkeys(paths))


def read_gtest_xml(path):
    cases = []
    for case in ET.parse(path).getroot().iter("testcase"):
        name = f'{case.get("classname")}.{case.get("name")}'
        failure = case.find("failure")
        skipped = case.find("skipped")
        if failure is not None:
            status, reason = "failed", failure.text or failure.get("message")
        elif skipped is not None:
            status, reason = "skipped", skipped.text or skipped.get("message")
        elif case.get("status") == "run" and case.get("result") == "completed":
            status, reason = "passed", None
        else:
            status, reason = "untested", f'GoogleTest recorded {case.get("status")}/{case.get("result")}'
        cases.append(dict(name=name, status=status, reason=reason))
    if not cases:
        raise ValueError(f"No GoogleTest cases in {path}")
    return cases


def run_registered_tests(names, inventory, build, output, invoke, fingerprint, environment, *,
                         allow_skips=False, verify_validation=False, expected_device_uuid=None):
    """Run CTest's exact commands, with fresh private GoogleTest XML destinations."""
    output.mkdir()
    results = []
    for name in names:
        spec = inventory.get(name)
        if not spec or not spec.get("command"):
            results.append(dict(name=name, status="failed", reason="CTest registration or command is missing"))
            continue
        properties = {row["name"]: row["value"] for row in spec.get("properties", [])}
        if properties.get("DISABLED") or properties.get("FIXTURES_REQUIRED") or properties.get("ENVIRONMENT_MODIFICATION"):
            results.append(dict(name=name, status="failed", reason="This CTest command requires additional runner semantics"))
            continue
        try:
            directory = _working_directory(properties, build)
            shaders = registered_shader_inputs((name,), inventory, build)
            shader_inputs = [fingerprint(path) for path in shaders]
        except (OSError, ValueError) as error:
            results.append(dict(name=name, status="failed", reason=f"Missing or invalid CTest shader inputs: {error}"))
            continue
        env = environment.copy()
        for pair in properties.get("ENVIRONMENT", []):
            key, _, value = pair.partition("=")
            env[key] = value
        if expected_device_uuid is not None:
            env[DEVICE_UUID_ENV] = expected_device_uuid

        command = spec["command"].copy()
        xml_path = None
        for index, argument in enumerate(command):
            if argument.startswith("--gtest_output=xml:"):
                xml_path = output / f"{name}.xml"
                command[index] = f"--gtest_output=xml:{xml_path}"
                break
        result = invoke(command, output / f"{name}.log", cwd=directory, environment=env)
        result.update(name=name, shaderInputs=shader_inputs)
        tool = Path(command[0])
        if tool.is_file():
            result["commandBinary"] = fingerprint(tool)
        if len(shader_inputs) == 1:
            result["shader"] = shader_inputs[0]
        try:
            if (registered_shader_inputs((name,), inventory, build) != shaders or
                    [fingerprint(path) for path in shaders] != shader_inputs):
                raise ValueError("Shader inputs changed during the registered test")
        except (OSError, ValueError) as error:
            result.update(status="failed", reason=str(error))
        if xml_path:
            result["gtestXml"] = str(xml_path)
            try:
                cases = read_gtest_xml(xml_path)
                result["cases"] = cases
            except (OSError, ValueError, ET.ParseError) as error:
                result.update(status="failed", reason=f"Missing or invalid fresh GoogleTest results: {error}")
            else:
                statuses = {row["status"] for row in cases}
                if statuses.intersection({"failed", "untested"}):
                    result.update(status="failed", reason="A required GoogleTest case failed or did not execute")
                elif result["status"] == "passed" and "skipped" in statuses:
                    if allow_skips:
                        result["status"] = "untested" if statuses == {"skipped"} else "partial"
                    else:
                        result.update(status="failed", reason="A required CPU GoogleTest case was skipped")
        if verify_validation or expected_device_uuid is not None:
            log = Path(result["log"]).read_text(encoding="utf-8", errors="replace")
        if verify_validation:
            errors = [line for line in log.splitlines() if VALIDATION_ERROR.search(line)]
            result["validationLayerInsertions"] = sorted(set(VALIDATION_INSERTION.findall(log)))
            result["validationErrorCount"] = len(errors)
            if errors:
                result.update(status="failed", reason="Vulkan validation errors in the contract log",
                              firstValidationErrors=errors[:8])
            elif result["status"] in {"passed", "partial"}:
                try:
                    if result["validationLayerInsertions"] != ["device", "instance"]:
                        raise ValueError("The loader did not confirm Khronos validation in the contract")
                    result["synchronizationValidationInstances"] = require_sync_validation(log)
                except ValueError as error:
                    result.update(status="failed", reason=str(error))
        if expected_device_uuid is not None:
            observed = sorted({value.strip() for value in DEVICE_UUID_SELECTION.findall(log)})
            verified = observed == [expected_device_uuid]
            result["deviceSelection"] = {"expectedUuid": expected_device_uuid,
                                         "observedUuids": observed, "verified": verified}
            if not verified and (result["status"] in {"passed", "partial"} or
                                 observed and result["status"] == "untested"):
                result.update(status="failed", reason="The contract log did not verify the pinned Vulkan device UUID")
        results.append(result)
    statuses = {result["status"] for result in results}
    if "failed" in statuses:
        status = "failed"
    elif "partial" in statuses or statuses == {"passed", "untested"}:
        status = "partial"
    elif "passed" in statuses:
        status = "passed"
    else:
        status = "untested"
    return dict(status=status, tests=results)
