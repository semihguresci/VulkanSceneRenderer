"""Install and relocate the runtime, then build and load the external host without a GPU."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from installed_cpu_sdk import invoke, read_cache, toolchain_args


SHADERS = {"geometry_debug.vert.spv", "geometry_debug.frag.spv"}


def verify_install(prefix, original, build, cache):
    config, = prefix.rglob("VulkanSceneRendererConfig.cmake")
    for name in ("VulkanSceneRendererConfigVersion.cmake", "RuntimeTargets.cmake"):
        if not config.with_name(name).is_file():
            raise RuntimeError(f"Missing {name} beside {config}")
    for script in prefix.rglob("*.cmake"):
        text = re.sub(r"[/\\]+", "/", script.read_text(encoding="utf-8")).casefold()
        for path in (original, prefix, build, Path(cache["CMAKE_HOME_DIRECTORY"])):
            if path.as_posix().casefold() in text:
                raise RuntimeError(f"Non-relocatable path {path} in {script}")

    include = prefix / "include"
    headers = {p.relative_to(include).as_posix() for p in include.rglob("*") if p.is_file()}
    if headers != {"Container/renderer/runtime/SceneRuntime.h"}:
        raise RuntimeError(f"Unexpected runtime header set: {headers}")
    data = prefix / "share" / "VulkanSceneRenderer"
    if {p.name for p in (data / "spv_shaders").iterdir()} != SHADERS:
        raise RuntimeError("The installed host needs exactly the two geometry debug shaders")
    licenses = data / "third_party_licenses"
    receipt = json.loads((licenses / "selected-dependencies.json").read_bytes())
    for row in receipt["libraries"]:
        notice = licenses / row["notice"]
        if row["name"] in ("glfw3", "imgui") or hashlib.sha256(notice.read_bytes()).hexdigest() != row["sha256"]:
            raise RuntimeError(f"Unexpected runtime notice: {notice}")
    if os.name == "nt":
        dlls = {p.name.casefold() for p in (prefix / "bin").glob("*.dll")}
        if any(name.startswith(("glfw", "imgui")) for name in dlls):
            raise RuntimeError(f"Desktop DLL in runtime install: {dlls}")
        if cache["CONTAINER_VULKAN_LOADER_AVAILABLE"] == "ON":
            for path, key in ((prefix / "bin" / "vulkan-1.dll", "CONTAINER_VULKAN_LOADER_SHA256"),
                              (licenses / "VulkanRT-License.txt", "CONTAINER_VULKAN_LOADER_LICENSE_SHA256")):
                if hashlib.sha256(path.read_bytes()).hexdigest() != cache[key]:
                    raise RuntimeError(f"Incorrect pinned Vulkan loader artifact: {path}")
        elif "vulkan-1.dll" in dlls:
            raise RuntimeError("The runtime packaged an unselected Vulkan loader")
    return config.parent, data


def exercise(args, work):
    cache = read_cache(args.build)
    original = work / "original SDK"
    invoke(work, args.cmake, "--install", args.build, "--config", args.config,
           "--prefix", original, "--component", "RuntimeSdk")
    prefix = original.rename(work / "relocated SDK")
    package_dir, data = verify_install(prefix, original, args.build, cache)

    # Put the external executable beside the installed libraries. The GPU
    # fixture can reuse this layout without knowing the producer's DLL paths.
    output = prefix / "bin"
    example = data / "examples" / "scene-runtime"
    disabled = ("Vulkan", "VulkanMemoryAllocator", "glfw3", "imgui", "glm", "nlohmann_json", "fmt", "spdlog")
    with tempfile.TemporaryDirectory(prefix="scene-host-") as directory:
        binary = Path(directory).resolve()
        invoke(work, args.cmake, *toolchain_args(cache), "-S", example, "-B", binary,
               f"-DCMAKE_PREFIX_PATH={prefix}", f"-DCMAKE_BUILD_TYPE={args.config}",
               f"-DCMAKE_TRY_COMPILE_CONFIGURATION={args.config}",
               f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=$<1:{output.as_posix()}>",
               "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF", "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF",
               *(f"-DCMAKE_DISABLE_FIND_PACKAGE_{name}=ON" for name in disabled))
        if Path(read_cache(binary)["VulkanSceneRenderer_DIR"]).resolve() != package_dir:
            raise RuntimeError(f"The host did not use the relocated package at {package_dir}")
        invoke(work, args.cmake, "--build", binary, "--config", args.config)

    host = output / ("scene_runtime_host.exe" if os.name == "nt" else "scene_runtime_host")
    shaders = output / "spv_shaders"
    for name in SHADERS:
        payload = (shaders / name).read_bytes()
        if not payload.startswith(b"\x03\x02\x23\x07") or payload != (data / "spv_shaders" / name).read_bytes():
            raise RuntimeError(f"Missing or invalid staged SPIR-V module: {name}")
    env = {k: v for k, v in os.environ.items() if k not in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "VULKAN_SDK")}
    if os.name == "nt":
        env["PATH"] = str(Path(env["SYSTEMROOT"]) / "System32")
    result = subprocess.run([host], cwd=work, env=env, stdin=subprocess.DEVNULL, timeout=30,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8", errors="replace")
    if result.returncode != 1 or "Usage: scene_runtime_host <shader-directory> <output>" not in result.stdout:
        raise RuntimeError(f"Expected usage error from the installed host, got {result.returncode}: {result.stdout}")
    args.manifest.write_text(json.dumps({"host": str(host), "shaders": str(shaders)}, indent=2), encoding="utf-8")
    print(f"Installed host is ready: {args.manifest}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--config", required=True)
    parser.add_argument("--cmake", required=True)
    parser.add_argument("--manifest", required=True, type=Path)
    args = parser.parse_args()
    args.build = args.build.resolve(strict=True)
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="sdk-", dir=args.manifest.parent.resolve()))
    exercise(args, work)


if __name__ == "__main__":
    main()
