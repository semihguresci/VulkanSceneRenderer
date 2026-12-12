#!/usr/bin/env python3
"""Verify the shared Vulkan context stays independent of the desktop and presentation stack."""

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/robotics"))
from check_module_boundaries import PREFIX, load_targets, paths_from


CONTEXT = PREFIX + "vulkan_context"
HOST = "vulkan_context_lifecycle"
RENDERER = PREFIX + "renderer"
REQUIRED = {PREFIX + "vulkan_device", PREFIX + "log"}
ALLOWED = REQUIRED | {CONTEXT, PREFIX + "dlss", PREFIX + "fsr"}

# Imported libraries can be absent from the target graph. Check the resolved
# library names, including -l flags, Unix archives and Windows import libraries.
LIBRARY = re.compile(
    r'(?:^|[\s"\\/:,=])(?:-l:?)?(?:lib)?'
    r'(VulkanSceneRenderer(?:_[\w-]+)?|(?:dear_?)?imgui[\w-]*|glfw[\w-]*|Dep_(?:Windowing|UI))'
    r'(?=$|[\s".:,])', re.IGNORECASE)
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
DESKTOP_HEADER = re.compile(
    r'(?:^|/)(?:Container/app/|(?:Common)?(?:GLFW|ImGui)[^/]*|(?:Input|Window|Gui)Manager\.h$)',
    re.IGNORECASE)
DESKTOP_TYPE = re.compile(r'\b(?:GLFWwindow|ImGui\w*|AppConfig|InputManager|WindowManager)\b')


def check_headers():
    # Follow the host's public includes too, including the swapchain and synchronization APIs.
    pending = [ROOT / "tests/platform/vulkan_context_lifecycle.cpp",
               ROOT / "include/Container/renderer/platform/VulkanContext.h",
               ROOT / "include/Container/renderer/platform/VulkanContextInitializer.h"]
    visited = set()
    while pending:
        header = pending.pop()
        if header in visited:
            continue
        visited.add(header)
        text = re.sub(r"//[^\n]*|/\*.*?\*/", "", header.read_text(encoding="utf-8"), flags=re.DOTALL)
        for include in INCLUDE.findall(text):
            include = include.replace("\\", "/")
            if DESKTOP_HEADER.search(include):
                raise ValueError(f"{header} includes desktop header {include}.")
            if include.startswith("Container/"):
                pending.append(ROOT / "include" / include)
        if match := DESKTOP_TYPE.search(text):
            raise ValueError(f"{header} exposes desktop type {match[0]}.")


def check_targets(targets, context_only):
    names = {target["id"]: name for name, target in targets.items()}
    graph = {name: [names[edge["id"]] for edge in target.get("dependencies", [])]
             for name, target in targets.items()}
    if CONTEXT not in graph or targets.get(HOST, {}).get("type") != "EXECUTABLE":
        raise ValueError(f"Expected {CONTEXT} and executable {HOST} in the CMake codemodel.")
    context_paths = paths_from(CONTEXT, graph)
    if missing := REQUIRED.difference(context_paths):
        raise ValueError(f"{CONTEXT} is missing {sorted(missing)}.")
    host_paths = paths_from(HOST, graph)
    if CONTEXT not in host_paths:
        raise ValueError(f"{HOST} must link {CONTEXT}.")

    # File API executable dependencies include the static link closure.
    # The host must not introduce additional project libraries of its own.
    host_allowed = {CONTEXT} | ALLOWED.intersection(context_paths)
    for root, paths, allowed in ((CONTEXT, context_paths, ALLOWED), (HOST, host_paths, host_allowed)):
        for name, path in paths.items():
            if name not in allowed and (name.startswith(PREFIX) or LIBRARY.search(name)):
                raise ValueError(f"Unexpected Vulkan context dependency: {' -> '.join(path)}.")
        for name in (root, *paths):
            for entry in targets[name].get("link", {}).get("commandFragments", []):
                if entry["role"] == "libraries":
                    for library in LIBRARY.findall(entry["fragment"]):
                        if library not in allowed:
                            raise ValueError(f"{name} links an unexpected library: {entry['fragment']}.")

    if context_only:
        for name in targets:
            if LIBRARY.search(name) and name not in ALLOWED:
                raise ValueError(f"Unexpected target in context-only build: {name}.")
    elif RENDERER not in graph or CONTEXT not in paths_from(RENDERER, graph):
        raise ValueError(f"Desktop target {RENDERER} must reach the same {CONTEXT}.")


def check_negative_controls(targets, context_only):
    """Inject failures into copies of the generated graph, never the build files."""
    def reject(changes, expected):
        try:
            check_targets(targets | changes, context_only)
        except ValueError as error:
            if expected not in str(error):
                raise
            return
        raise AssertionError(f"Accepted a forbidden dependency: {expected}")

    bridge, window = "TestBridge", PREFIX + "window"
    dependencies = [*targets[CONTEXT].get("dependencies", []), {"id": bridge}]
    window_target = targets.get(window, {"id": window})
    reject({CONTEXT: targets[CONTEXT] | {"dependencies": dependencies},
            bridge: {"id": bridge, "dependencies": [{"id": window_target["id"]}]},
            window: window_target}, " -> ".join((CONTEXT, bridge, window)))
    for library in ("-lglfw3", r"C:\sdk\lib\imgui.lib"):
        link = {"commandFragments": [{"role": "libraries", "fragment": library}]}
        reject({HOST: targets[HOST] | {"link": link}}, library)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--config", default="Release")
    parser.add_argument("--context-only", action="store_true")
    args = parser.parse_args()
    try:
        targets = load_targets(args.build, args.config)
        check_targets(targets, args.context_only)
        check_headers()
        check_negative_controls(targets, args.context_only)
    except (AssertionError, KeyError, OSError, ValueError) as error:
        parser.exit(1, f"Vulkan context boundary check failed: {error}\n")
    print(f"{HOST} and {CONTEXT} are independent of desktop libraries. Negative controls passed.")


if __name__ == "__main__":
    main()
