"""Install and relocate the CPU SDK, then exercise only its public CMake interface."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


HEADERS = {
    "Foundation": ("ContainerCore.h", "utility/ContentFingerprint.h", "utility/ModelImportCancellation.h"),
    "ReviewProject": ("utility/BimConstructionSchedule.h", "utility/BimCoordination.h",
                      "utility/BimCoordinationReport.h", "utility/BimTakeoff.h",
                      "utility/InspectionCharacteristics.h", "utility/ReviewHandoff.h",
                      "utility/ReviewProject.h", "utility/ReviewObjectSession.h"),
    "Clock": ("robotics/SimClock.h",),
    "Drive": ("robotics/DifferentialDrive.h",),
}


def read_cache(build):
    contents = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    return dict(re.findall(r"^(\w+):\w+=(.*)$", contents, re.MULTILINE))


def toolchain_args(cache):
    args = ["-G", cache["CMAKE_GENERATOR"]]
    for key, option in (("CMAKE_GENERATOR_PLATFORM", "-A"), ("CMAKE_GENERATOR_TOOLSET", "-T")):
        if cache.get(key):
            args.extend((option, cache[key]))
    for key in ("CMAKE_GENERATOR_INSTANCE", "CMAKE_CXX_COMPILER", "CMAKE_MAKE_PROGRAM"):
        if cache.get(key):
            args.append(f"-D{key}={cache[key]}")
    return args


def invoke(work, *command, expected_errors=()):
    # Keep the compiler environment (in particular MSVC's developer shell), but
    # do not inherit package registries, toolchains, include flags or DESTDIR.
    excluded = {"DESTDIR", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "CPATH", "CPLUS_INCLUDE_PATH",
                "VULKAN_SDK", "DISPLAY", "WAYLAND_DISPLAY"}
    env = {key: value for key, value in os.environ.items()
           if key.upper() not in excluded and not key.upper().startswith(
               ("CMAKE_", "VCPKG_", "VULKANSCENERENDERER_", "GLM_", "NLOHMANN_JSON_"))}
    print("+", *command, flush=True)
    result = subprocess.run(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            encoding="utf-8", errors="replace", timeout=240)
    if expected_errors:
        diagnostic = " ".join(result.stdout.split())
        if result.returncode == 0 or not all(text in diagnostic for text in expected_errors):
            raise RuntimeError(f"Expected configure rejection containing {expected_errors}\n{result.stdout}")
    elif result.returncode:
        raise RuntimeError(f"Command exited with status {result.returncode}\n{result.stdout}")
    else:
        print(result.stdout, end="")


def verify_install(prefix, original, build, cache):
    config, = prefix.rglob("VulkanSceneRendererConfig.cmake")
    if not config.with_name("VulkanSceneRendererConfigVersion.cmake").is_file():
        raise RuntimeError(f"Missing package version file beside {config}")
    forbidden = (original, prefix, build, Path(cache["CMAKE_HOME_DIRECTORY"]), Path(cache["CMAKE_CACHEFILE_DIR"]))
    for script in prefix.rglob("*.cmake"):
        contents = re.sub(r"[/\\]+", "/", script.read_text(encoding="utf-8")).casefold()
        for path in forbidden:
            if path.as_posix().casefold() in contents:
                raise RuntimeError(f"Non-relocatable path {path} in {script}")

    include = prefix / "include" / "Container"
    expected = {name for headers in HEADERS.values() for name in headers}
    actual = {path.relative_to(include).as_posix() for path in include.rglob("*") if path.is_file()}
    if expected != actual:
        raise RuntimeError(f"SDK headers missing {expected - actual}, unexpected {actual - expected}")
    for file in prefix.rglob("*"):
        if file.is_file() and (file.relative_to(prefix).parts[0] == "bin" or file.suffix in {".spv", ".slang"}):
            raise RuntimeError(f"Unexpected renderer runtime artifact in CPU package: {file}")
    return config.parent


def header_project(source):
    # Each sibling calls find_package alone. Imported targets and usage
    # requirements from other components must not hide an incomplete export.
    source.mkdir()
    root = ["cmake_minimum_required(VERSION 3.23)", "project(CpuSdkHeaders LANGUAGES CXX)",
            "set(CMAKE_UNITY_BUILD OFF)", "set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)"]
    for component, headers in HEADERS.items():
        directory = source / component
        directory.mkdir()
        root.append(f"add_subdirectory({component})")
        target = f"VulkanSceneRenderer::{component}"
        lines = []
        if component != "Drive":
            lines.append("set(CMAKE_DISABLE_FIND_PACKAGE_glm ON)")
        if component != "ReviewProject":
            lines.append("set(CMAKE_DISABLE_FIND_PACKAGE_nlohmann_json ON)")
        lines.extend((
            f"find_package(VulkanSceneRenderer 1.0.0 EXACT CONFIG REQUIRED COMPONENTS {component})",
            f"get_target_property(kind {target} TYPE)",
            f"get_target_property(imported {target} IMPORTED)",
            'if(NOT imported OR NOT kind STREQUAL "STATIC_LIBRARY")',
            f'    message(FATAL_ERROR "{target} must be an imported static library")',
            "endif()",
        ))
        for header in headers:
            unit = Path(header).stem
            (directory / f"{unit}.cpp").write_text(f"#include <Container/{header}>\n", encoding="utf-8")
            lines.extend((f"add_library(check_{unit} OBJECT {unit}.cpp)",
                          f"target_link_libraries(check_{unit} PRIVATE {target})"))
        (directory / "CMakeLists.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    (source / "CMakeLists.txt").write_text("\n".join(root) + "\n", encoding="utf-8")


def exercise(args, work):
    cache = read_cache(args.build)
    original = work / "original SDK"
    invoke(work, args.cmake, "--install", args.build, "--config", args.config,
           "--prefix", original, "--component", "CpuSdk")
    prefix = original.rename(work / "relocated SDK")
    package_dir = verify_install(prefix, original, args.build, cache)
    tools = work / "installed project tools"
    invoke(work, args.cmake, "--install", args.build, "--config", args.config,
           "--prefix", tools, "--component", "ProjectTools")
    validator = tools / "bin" / ("ReviewProjectValidator.exe" if os.name == "nt" else "ReviewProjectValidator")

    configure = [args.cmake, *toolchain_args(cache), f"-DCMAKE_PREFIX_PATH={prefix}",
                 f"-Dglm_DIR={args.glm_dir}", f"-Dnlohmann_json_DIR={args.json_dir}",
                 f"-DCMAKE_BUILD_TYPE={args.config}", f"-DCMAKE_TRY_COMPILE_CONFIGURATION={args.config}",
                 "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF", "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF",
                 "-DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON", "-DCMAKE_DISABLE_FIND_PACKAGE_glfw3=ON",
                 "-DCMAKE_DISABLE_FIND_PACKAGE_imgui=ON", "-DCMAKE_DISABLE_FIND_PACKAGE_VulkanMemoryAllocator=ON"]
    example = prefix / "share" / "VulkanSceneRenderer" / "examples" / "cpu-sdk"
    headers = work / "header checks"
    header_project(headers)
    for source, binary in ((example, work / "example build"), (headers, work / "header build")):
        invoke(work, *configure, "-S", source, "-B", binary)
        if Path(read_cache(binary)["VulkanSceneRenderer_DIR"]).resolve() != package_dir:
            raise RuntimeError(f"{source} did not consume the relocated package at {package_dir}")
        invoke(work, args.cmake, "--build", binary, "--config", args.config, "--parallel", "2")
        if source == example:
            invoke(work, args.ctest, "--test-dir", binary, "-C", args.config,
                   "--output-on-failure", "--no-tests=error")
            invoke(work, validator, "--inspect-local", binary / "cpu-sdk-data/inspection.vsrproject")

    for name, request, diagnostic in (
        ("version", "2.0 CONFIG REQUIRED COMPONENTS Foundation", ("VulkanSceneRenderer", "2.0", "1.0.0")),
        ("component", "1.0 CONFIG REQUIRED COMPONENTS Renderer", ("Unsupported component 'Renderer'",)),
    ):
        source = work / f"unsupported {name}"
        source.mkdir()
        (source / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.23)\nproject(UnsupportedRequest LANGUAGES CXX)\n"
            f'find_package(VulkanSceneRenderer {request} PATHS "${{CMAKE_PREFIX_PATH}}" NO_DEFAULT_PATH)\n',
            encoding="utf-8")
        invoke(work, *configure, "-S", source, "-B", source / "build", expected_errors=diagnostic)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--config", required=True)
    parser.add_argument("--cmake", required=True)
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--glm-dir", required=True, type=Path)
    parser.add_argument("--json-dir", required=True, type=Path)
    args = parser.parse_args()
    for key in ("build", "glm_dir", "json_dir"):
        setattr(args, key, getattr(args, key).resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="cpu-sdk-") as directory:
        exercise(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
