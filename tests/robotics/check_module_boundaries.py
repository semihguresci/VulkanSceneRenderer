#!/usr/bin/env python3
"""Check the generated CMake dependency graph for robotics and the CPU profile."""

import argparse
from collections import deque
import json
from pathlib import Path
import re


PREFIX = "VulkanSceneRenderer_"

# Keep the computational modules isolated from importers and editor targets.
# The order here also makes the test output a readable dependency inventory.
CORE = {
    "robotics_clock": set(),
    "robotics_drive": set(),
    "robotics_sensors": {"robotics_drive", "fingerprint"},
    "robotics_dataset": {"robotics_sensors", "robotics_drive", "fingerprint"},
    "robotics_twin": {"robotics_scene", "robotics_sensors", "robotics_drive", "fingerprint"},
    "robotics_scene": set(),
    "robotics_collision_geometry": {"robotics_scene"},
    "robotics_usd": {"robotics_scene", "robotics_collision_geometry", "fingerprint"},
}
FOUNDATION = {"fingerprint": set(), "review_project": {"fingerprint"}, "launch": set()}
PHYSICS = {
    "physics_world": set(),
    "robotics_collision": {"physics_world", "robotics_collision_geometry", "robotics_scene"},
    "robotics_simulation": {
        "robotics_clock", "robotics_drive", "robotics_collision",
        "robotics_collision_geometry", "robotics_scene", "physics_world",
    },
    "robotics_fleet": {
        "robotics_simulation", "robotics_twin", "robotics_clock", "robotics_drive",
        "robotics_collision", "robotics_collision_geometry", "robotics_scene",
        "robotics_sensors", "fingerprint", "physics_world",
    },
}
EDITOR = {
    "VulkanSceneRenderer", PREFIX + "Core", PREFIX + "renderer",
    PREFIX + "scene", PREFIX + "ui", PREFIX + "window", PREFIX + "physics",
}
SDK_LIBRARY = re.compile(
    r'(?:^|[\s"/\\])(?:-l|lib)?'
    r'(?:rclcpp|rcl|rosidl[\w_]*|rmw[\w_]*|tf2_ros|isaac_?(?:sim|lab)|omni\.isaac[\w.]*)'
    r'(?:$|[\s".-])',
    re.IGNORECASE,
)
GRAPHICS_LIBRARY = re.compile(
    r'(?:^|[\s"/\\])(?:-l|lib)?'
    r'(?:vulkan(?:-1)?|vulkanmemoryallocator|vma|vk_mem_alloc|glfw(?:3(?:dll)?)?|imgui|slang(?:-compiler)?)'
    r'(?:$|[\s".:-])',
    re.IGNORECASE,
)


def read_json(path):
    return json.loads(path.read_bytes())


def load_targets(build, config):
    reply = build / ".cmake" / "api" / "v1" / "reply"
    indexes = sorted(reply.glob("index-*.json"))
    if not indexes:
        raise ValueError(f"CMake File API reply is missing in {reply}. Reconfigure the test build.")
    index = read_json(indexes[-1])
    models = [item for item in index["objects"]
              if item["kind"] == "codemodel" and item["version"]["major"] == 2]
    if not models:
        raise ValueError(f"{indexes[-1]} has no codemodel v2 reply.")
    model = read_json(reply / models[0]["jsonFile"])
    selected = next((entry for entry in model["configurations"] if entry["name"] == config), None)
    if selected is None:
        names = ", ".join(repr(entry["name"]) for entry in model["configurations"])
        raise ValueError(f"Configuration {config!r} is missing. Available configurations are {names}.")
    return {entry["name"]: read_json(reply / entry["jsonFile"]) for entry in selected["targets"]}


def paths_from(start, graph):
    paths = {start: (start,)}
    pending = deque([start])
    while pending:
        parent = pending.popleft()
        for child in graph[parent]:
            if child not in paths:
                paths[child] = (*paths[parent], child)
                pending.append(child)
    del paths[start]
    return paths


def check_cpu_surface(targets, expected):
    for module in expected:
        name = "cpu_headers_" + module
        if targets.get(name, {}).get("type") != "OBJECT_LIBRARY":
            raise ValueError(f"Missing standalone public header checks for {module}.")
    disabled = EDITOR | {"Jolt", "Dep_VulkanCore", "Dep_Windowing",
                         "shaders", "generate_models", "copy_materials", "copy_hdr", "stage_runtime_assets",
                         "ContainerCapture", "ContainerCaptureClient", "OpenVdbTool", "OpenVdbTransportRender"}
    for name, target in targets.items():
        if (name in disabled or GRAPHICS_LIBRARY.search(name)
                or (name.startswith(PREFIX) and name.removeprefix(PREFIX) not in expected)
                or (name.startswith("BimRobotics") and name != "BimRoboticsDataset")):
            raise ValueError(f"Unexpected target in the CPU profile: {name}.")
        # Imported libraries are not always nodes in the codemodel. Check the
        # resolved link lines, including cpu_header_consumer's full static closure.
        for fragment in target.get("link", {}).get("commandFragments", []):
            if fragment["role"] == "libraries" and GRAPHICS_LIBRARY.search(fragment["fragment"]):
                raise ValueError(f"{name} links a graphics dependency: {fragment['fragment']}.")


def check_targets(targets, physics, urdf, cpu_only=False):
    names = {target["id"]: name for name, target in targets.items()}
    graph = {name: [names[edge["id"]] for edge in target.get("dependencies", [])]
             for name, target in targets.items()}
    expected = dict(CORE)
    if cpu_only:
        if physics or urdf:
            raise ValueError("The CPU profile does not include physics or URDF.")
        expected.update(FOUNDATION)
    if physics:
        expected.update(PHYSICS)
    if urdf:
        expected["urdf"] = {"robotics_clock"}
        if physics:
            expected["urdf_physics"] = {"urdf", "robotics_clock", "physics_world"}

    for suffix, role_deps in expected.items():
        name = PREFIX + suffix
        if name not in graph:
            raise ValueError(f"The configured target graph is missing {name}.")
        cxx = [group for group in targets[name].get("compileGroups", []) if group["language"] == "CXX"]
        if not cxx or any(int(group.get("languageStandard", {}).get("standard", 0)) < 23 for group in cxx):
            raise ValueError(f"{name} must compile as C++23 or newer.")
        paths = paths_from(name, graph)
        project_deps = {dep.removeprefix(PREFIX) for dep in paths if dep.startswith(PREFIX)}
        if project_deps != role_deps:
            missing = sorted(role_deps - project_deps)
            unexpected = [" -> ".join(paths[PREFIX + dep]) for dep in sorted(project_deps - role_deps)]
            raise ValueError(f"{name}: missing module dependencies {missing}, unexpected paths {unexpected}.")
        if (suffix in CORE or suffix == "urdf") and "Jolt" in paths:
            raise ValueError(f"Unexpected physics dependency: {' -> '.join(paths['Jolt'])}.")
        if suffix == "physics_world" and "Jolt" not in paths:
            raise ValueError(f"{name} must link the Jolt backend.")
        print(f"{name}: {', '.join(sorted(project_deps)) or '(no project-library dependencies)'}")

    if cpu_only:
        check_cpu_surface(targets, expected)
    else:
        owners = [name for name, target in targets.items()
                  for source in target.get("sources", [])
                  if Path(source["path"]).name == "vma_impl.cpp"]
        if owners != [PREFIX + "gpu_resource"]:
            raise ValueError(f"Expected a single VMA implementation in GPU resources, found: {owners}.")
        if PREFIX + "gpu_resource" not in paths_from(PREFIX + "renderer", graph):
            raise ValueError("The renderer does not link the GPU resource library.")

    optional = {
        "BimRoboticsCollision": physics,
        "BimRoboticsSim": physics,
        "BimRoboticsFleet": physics,
        "BimRoboticsNavigation": physics,
        "BimRoboticsNavMap": physics,
        PREFIX + "robotics_diagnostics": physics,
        **{PREFIX + suffix: physics for suffix in PHYSICS},
        "BimRoboticsUrdf": urdf,
        PREFIX + "urdf": urdf,
        PREFIX + "urdf_assets": urdf,
        PREFIX + "urdf_physics": physics and urdf,
    }
    for name, enabled in optional.items():
        if (name in targets) != enabled:
            expected_state = "present" if enabled else "absent"
            raise ValueError(f"{name} must be {expected_state} with physics={physics}, URDF={urdf}.")

    standalone_tests = {"drive_actuation_tests": "robotics_drive",
                        "drive_sensor_tests": "robotics_sensors",
                        "raycast_lidar_tests": "robotics_sensors",
                        "dataset_simulation_report_tests": "robotics_dataset",
                        "robotics_dataset_reader_tests": "robotics_dataset",
                        "twin_replay_tests": "robotics_twin",
                        "twin_ingest_tests": "robotics_twin"}
    if physics:
        standalone_tests["physics_world_tests"] = "physics_world"
    executables = {"BimRoboticsDataset": {"robotics_dataset"}}
    if cpu_only:
        standalone_tests.update({
            "ReviewProjectValidator": "review_project",
            "persistent_pipeline_cache_tests": "fingerprint",
            "review_project_tests": "review_project",
            "review_project_recovery_tests": "review_project",
            "inspection_characteristics_tests": "review_project",
            "bim_construction_schedule_tests": "review_project",
            "bim_robotics_scene_tests": "robotics_scene",
            "bim_sensor_label_tests": "robotics_scene",
            "bim_collision_geometry_tests": "robotics_collision_geometry",
        })
        executables["cpu_header_consumer"] = set(expected)
    else:
        executables.update({"BimRoboticsAssets": {"robotics_assets"},
                            "BimRoboticsScene": {"robotics_scene"},
                            "BimRoboticsUsd": {"robotics_usd"},
                            "BimRoboticsTwin": {"robotics_twin", "robotics_sensors", "geometry"}})
    executables.update({name: {module} for name, module in standalone_tests.items()})
    if physics:
        executables["BimRoboticsCollision"] = {"robotics_assets", "robotics_collision", "robotics_diagnostics"}
        executables["BimRoboticsSim"] = {"robotics_assets", "robotics_sensors", "robotics_simulation"}
        executables["BimRoboticsFleet"] = {"robotics_assets", "robotics_fleet", "robotics_simulation", "robotics_twin"}
        executables["BimRoboticsNavigation"] = {"robotics_assets", "robotics_sensors", "robotics_simulation"}
        executables["BimRoboticsNavMap"] = {"robotics_assets", "robotics_collision"}
    if urdf:
        executables["BimRoboticsUrdf"] = {"urdf", "urdf_assets"}
    for name, modules in executables.items():
        if name not in targets:
            raise ValueError(f"The configured target graph is missing executable {name}.")
        paths = paths_from(name, graph)
        missing = sorted(PREFIX + module for module in modules if PREFIX + module not in paths)
        if missing:
            raise ValueError(f"{name} is missing its module dependencies {missing}.")
        for editor in sorted(EDITOR.intersection(paths)):
            raise ValueError(f"Headless executable has an editor dependency: {' -> '.join(paths[editor])}.")
        if name in standalone_tests:
            module = standalone_tests[name]
            allowed = {PREFIX + role for role in expected[module] | {module}}
            for dep, path in paths.items():
                if dep.startswith(PREFIX) and dep not in allowed:
                    raise ValueError(f"Standalone test has a broad dependency: {' -> '.join(path)}.")
        for linked in (name, *paths):
            for fragment in targets[linked].get("link", {}).get("commandFragments", []):
                if fragment["role"] == "libraries" and SDK_LIBRARY.search(fragment["fragment"]):
                    raise ValueError(f"{name} reaches a ROS or Isaac runtime via {linked}: {fragment['fragment']}.")
        print(f"{name}: links {', '.join(sorted(modules))} outside the editor dependency graph")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--physics", choices=("0", "1"), required=True)
    parser.add_argument("--urdf", choices=("0", "1"), required=True)
    parser.add_argument("--cpu-only", action="store_true", help="Check the CPU profile and its public consumers")
    args = parser.parse_args()
    try:
        check_targets(load_targets(args.build, args.config), args.physics == "1", args.urdf == "1", args.cpu_only)
    except (KeyError, OSError, ValueError) as error:
        parser.exit(1, f"Robotics module boundary check failed: {error}\n")


if __name__ == "__main__":
    main()
