#!/usr/bin/env python3
"""Verify the scene host and desktop share the renderer without importing the editor."""

import argparse
from pathlib import Path
import re

from check_vulkan_context_boundary import (
    DESKTOP_HEADER, DESKTOP_TYPE, INCLUDE, LIBRARY, PREFIX, ROOT, load_targets, paths_from,
)


HOST = "scene_runtime_host"
SHADERS = "scene_runtime_shaders"
SDK = PREFIX + "scene_runtime"
RUNTIME = PREFIX + "runtime"
FRONTEND = PREFIX + "renderer"
PRESENTATION = PREFIX + "presentation"
CORE = PREFIX + "Core"
WINDOW = PREFIX + "window"
UI = PREFIX + "ui"
DESKTOP = {name.casefold() for name in (
    "VulkanSceneRenderer", CORE, FRONTEND, PRESENTATION, WINDOW, UI, PREFIX + "bim_ui_support",
    "Dep_Windowing", "Dep_UI",
)}
PRODUCTION = {
    "src/renderer/core/FrameRecorder.cpp", "src/renderer/core/FrameSubmission.cpp",
    "src/renderer/core/RenderGraph.cpp", "src/renderer/core/RenderTechnique.cpp",
    "src/renderer/scene/SceneRasterPassRecorder.cpp", "src/renderer/deferred/DeferredRasterTechnique.cpp",
    "src/renderer/forward/ForwardRasterTechnique.cpp", "src/renderer/pathtracing/ReferencePathTracingTechnique.cpp",
}
DESKTOP_SOURCES = {
    PRESENTATION: {"src/renderer/platform/FramePresentation.cpp", "src/renderer/platform/WindowInputBridge.cpp"},
    WINDOW: {"src/utility/WindowManager.cpp", "src/utility/InputManager.cpp"},
    UI: {"src/utility/GuiManager.cpp"},
    FRONTEND: {"src/renderer/core/RendererFrontend.cpp"},
    CORE: {"src/app/Application.cpp", "src/app/ApplicationSensorCamera.cpp"},
}
HEADERS = tuple(ROOT / "include/Container/renderer" / path for path in (
    "runtime/SceneRuntime.h", "core/FrameSubmission.h", "core/FrameRecorder.h", "core/RenderTechnique.h",
))


def desktop_library(name):
    return name.casefold() in DESKTOP or name.casefold().startswith(("glfw", "imgui", "dear_imgui", "dearimgui"))


def check_headers(overrides=None):
    """Follow project includes, including quotes relative to the including header."""
    overrides = overrides or {}
    pending = list(HEADERS)
    seen = set()
    while pending:
        header = pending.pop()
        if header in seen:
            continue
        seen.add(header)
        source = overrides[header] if header in overrides else header.read_text(encoding="utf-8")
        text = re.sub(r"//[^\n]*|/\*.*?\*/", "", source, flags=re.DOTALL)
        for spelling in INCLUDE.findall(text):
            include = spelling.replace("\\", "/")
            path = ((ROOT / "include" if include.startswith("Container/") else header.parent) / include).resolve()
            if DESKTOP_HEADER.search(include) or DESKTOP_HEADER.search(path.as_posix()):
                raise ValueError(f"{header} includes desktop header {include}.")
            if include.startswith("Container/") or path in overrides or path.is_file():
                pending.append(path)
        if match := DESKTOP_TYPE.search(text) or re.search(r"\b(?:GuiManager|RendererFrontend)\b", text):
            raise ValueError(f"{header} exposes desktop type {match[0]}.")
    return len(seen)


def check_targets(targets, runtime_only):
    names = {target["id"]: name for name, target in targets.items()}
    graph = {name: [names[edge["id"]] for edge in target.get("dependencies", [])]
             for name, target in targets.items()}
    for name, kind in ((HOST, "EXECUTABLE"), (SDK, "SHARED_LIBRARY"), (RUNTIME, "STATIC_LIBRARY")):
        if targets.get(name, {}).get("type") != kind:
            raise ValueError(f"Expected {name} as {kind} in the CMake codemodel.")

    def require_edges(root, expected):
        if root not in graph:
            raise ValueError(f"Missing target {root}.")
        if missing := expected.difference(paths_from(root, graph)):
            raise ValueError(f"{root} is missing dependencies {sorted(missing)}.")

    require_edges(HOST, {SDK, SHADERS})
    require_edges(SDK, {RUNTIME})
    require_edges(RUNTIME, {PREFIX + "vulkan_context", PREFIX + "gpu_resource", PREFIX + "scene"})
    paths = {HOST: (HOST,), **paths_from(HOST, graph)}
    for name, path in paths.items():
        if desktop_library(name) or any(map(desktop_library, LIBRARY.findall(name))):
            raise ValueError(f"Unexpected runtime dependency: {' -> '.join(path)}.")
    if runtime_only:
        for name in graph:
            if desktop_library(name):
                raise ValueError(f"Desktop target in the runtime-only profile: {name}.")
    else:
        require_edges("VulkanSceneRenderer", {CORE})
        require_edges(CORE, {FRONTEND})
        require_edges(FRONTEND, {RUNTIME, PRESENTATION, UI})
        require_edges(PRESENTATION, {WINDOW})

    # Check files compiled by the actual production target, and guard against
    # the editor silently building separate copies of the same implementations.
    owners = {RUNTIME: PRODUCTION, SDK: {"src/renderer/runtime/SceneRuntime.cpp"},
              HOST: {"examples/scene-runtime/main.cpp"}}
    if not runtime_only:
        owners.update(DESKTOP_SOURCES)
    desktop_sources = set().union(*DESKTOP_SOURCES.values())
    for owner in set(paths) | owners.keys():
        sources = {Path(s["path"]).as_posix() for s in targets[owner].get("sources", [])}
        if missing := owners.get(owner, set()) - sources:
            raise ValueError(f"Missing production sources in {owner}: {sorted(missing)}.")
        if owner != RUNTIME and (duplicates := PRODUCTION.intersection(sources)):
            raise ValueError(f"{owner} recompiles runtime sources: {sorted(duplicates)}.")
        if owner in paths and (unexpected := desktop_sources.intersection(sources)):
            raise ValueError(f"{owner} compiles desktop sources: {sorted(unexpected)}.")

    # Imported packages and raw -l flags can bypass codemodel target edges.
    # Require the actual import library on the consumer and the production
    # static library on the shared SDK, in addition to the graph traversal.
    for name in (targets if runtime_only else paths):
        linked = set()
        for item in targets[name].get("link", {}).get("commandFragments", []):
            if item["role"] != "libraries":
                continue
            for library in LIBRARY.findall(item["fragment"]):
                if desktop_library(library) or (name == HOST and library != SDK):
                    raise ValueError(f"{name} links an unexpected library: {item['fragment']}.")
                linked.add(library)
        expected = {HOST: SDK, SDK: RUNTIME}.get(name)
        if expected and expected not in linked:
            raise ValueError(f"{name} has no resolved link to {expected}.")
    return len(paths)


def check_negative_controls(targets, runtime_only):
    """Use copies of generated data, so failed controls cannot corrupt the build."""
    def reject(expected, changes=None, overrides=None):
        try:
            if overrides:
                check_headers(overrides)
            else:
                check_targets(targets | changes, runtime_only)
        except ValueError as error:
            if expected not in str(error):
                raise
            return
        raise AssertionError(f"Accepted a forbidden dependency or missing source: {expected}")

    runtime = targets[RUNTIME]
    bridge = "IllegalBridge"
    window = targets.get(WINDOW, {"id": WINDOW})
    reject(f"{bridge} -> {WINDOW}", {
        RUNTIME: runtime | {"dependencies": [*runtime["dependencies"], {"id": bridge}]},
        bridge: {"id": bridge, "dependencies": [{"id": window["id"]}]}, WINDOW: window,
    })
    for target, library in ((SDK, "-lglfw3"), (HOST, r"C:\sdk\lib\imgui.lib"), (HOST, f"lib{RUNTIME}.a")):
        fragments = targets[target]["link"]["commandFragments"]
        link = {"commandFragments": [*fragments, {"role": "libraries", "fragment": library}]}
        reject(library, {target: targets[target] | {"link": link}})
    reject("FrameRecorder.cpp", {RUNTIME: runtime | {"sources": [
        entry for entry in runtime["sources"] if not entry["path"].endswith("/FrameRecorder.cpp")
    ]}})
    reject("FramePresentation.cpp", {RUNTIME: runtime | {"sources": [
        *runtime["sources"], {"path": "src/renderer/platform/FramePresentation.cpp"}
    ]}})
    reject("GLFWwindow", overrides={HEADERS[0]: '#include "Injected.h"',
                                    HEADERS[0].with_name("Injected.h"): "struct GLFWwindow;"})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--config", default="Release")
    parser.add_argument("--runtime-only", action="store_true")
    args = parser.parse_args()
    try:
        targets = load_targets(args.build, args.config)
        count = check_targets(targets, args.runtime_only)
        headers = check_headers()
        check_negative_controls(targets, args.runtime_only)
    except (AssertionError, KeyError, OSError, ValueError) as error:
        parser.exit(1, f"Scene runtime boundary check failed: {error}\n")
    print(f"Verified the runtime host across {count} targets and {headers} headers. Negative controls passed.")


if __name__ == "__main__":
    main()
