"""Compile isolated Slang mutations against an unmodified production host manifest."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from check import compare_variant, load_json
from reflection import reflect


VERTEX = "gbuffer.vert.spv"
FRAGMENT = "gbuffer.frag.spv"

# Each case must compile, pass reflection normalization and fail specifically
# at the host comparison. The first pair reorders equal-size matrices.
CASES = (
    (VERTEX, "uCamera", "offset", (
        ("lighting_structs.slang", r"(column_major\s+float4x4\s+viewProj;)(\s+)"
         r"(column_major\s+float4x4\s+inverseViewProj;)", r"\3\2\1"),
    )),
    (VERTEX, "uObjects", "arrayStride", (
        ("object_data_common.slang", r"uint4\s+temporalInfo;", r"\g<0> float4 extra;"),
    )),
    (VERTEX, "uObjects", "binding", (
        ("gbuffer.slang", r"vk::binding\(1,\s*0\)", "vk::binding(8, 0)"),
    )),
    (VERTEX, "uCamera", "type", (
        ("gbuffer.slang", r"ConstantBuffer<CameraBuffer>", "StructuredBuffer<CameraBuffer>"),
        ("gbuffer.slang", r"uCamera\.viewProj", "uCamera[0].viewProj"),
    )),
    (VERTEX, "uCamera", "major", (
        ("lighting_structs.slang", r"(struct\s+CameraBuffer\s*\{\s*)column_major", r"\1row_major"),
    )),
    (VERTEX, "materialTextures", "count", (
        ("gbuffer.slang", r"materialTextures\[MATERIAL_TEXTURE_DESCRIPTOR_COUNT\]",
         "materialTextures[MATERIAL_TEXTURE_DESCRIPTOR_COUNT + 1]"),
    )),
    (FRAGMENT, "pc", "size", (
        ("push_constants_common.slang", r"struct\s+BindlessPushConstants\s*\{[^}]*sectionPlane;",
         r"\g<0> float4 extra;"),
    )),
    # Regroup the same six planes without changing the enclosing block size.
    (FRAGMENT, "uSceneClip", "arrayStride", (
        ("scene_clip_common.slang", r"boxClipPlanes\[6\]", "boxClipPlanes[3][2]"),
        ("scene_clip_common.slang", r"sceneClip\.boxClipPlanes\[i\]", "sceneClip.boxClipPlanes[i / 2u][i % 2u]"),
    )),
)


def compile_variant(build, filename, blocks, changes=()):
    recipe = build / "shader-abi" / "recipes" / (filename + ".txt")
    _, compiler, source, *flags = recipe.read_text(encoding="utf-8").splitlines()
    source = Path(source).resolve(strict=True)
    entry = flags[flags.index("-entry") + 1]
    stage = {VERTEX: "vertex", FRAGMENT: "fragment"}[filename]
    with tempfile.TemporaryDirectory(prefix="shader-abi-") as directory:
        root = Path(directory)
        shaders = shutil.copytree(source.parent, root / "shaders")
        project_includes = [i + 1 for i, flag in enumerate(flags) if flag == "-I"
                            and Path(flags[i + 1]).resolve() == source.parent]
        if not project_includes:
            raise AssertionError(f"{filename}: recipe missing production shader include directory")
        for index in project_includes:
            flags[index] = str(shaders)

        for file, pattern, replacement in changes:
            path = shaders / file
            text, hits = re.subn(pattern, replacement, path.read_text(encoding="utf-8"))
            if hits != 1:
                raise AssertionError(f"{file}: expected one edit for {pattern!r}, found {hits}")
            path.write_text(text, encoding="utf-8")

        reflection = root / (filename + ".json")
        binary = root / filename
        subprocess.run([compiler, str(shaders / source.name), *flags,
                        "-reflection-json", str(reflection), "-o", filename],
                       cwd=root, check=True, timeout=90)
        return reflect(load_json(reflection), binary.read_bytes(), entry, stage, blocks)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--config", required=True)
    args = parser.parse_args()
    inventory = load_json(Path(__file__).with_name("inventory.json"))
    host = load_json(args.build / "shader-abi" / args.config / "host.json")
    blocks = set(inventory["blocks"])

    # Rule out unrelated failures from relocating the project sources.
    for filename in (VERTEX, FRAGMENT):
        compare_variant(inventory, host, filename, compile_variant(args.build, filename, blocks))

    for filename, resource, prop, changes in CASES:
        print(f"Testing {filename} {resource} {prop}", flush=True)
        reflected = compile_variant(args.build, filename, blocks, changes)
        try:
            compare_variant(inventory, host, filename, reflected)
        except ValueError as exc:
            if not all(token in str(exc) for token in (filename, resource, prop)):
                raise AssertionError(f"Unexpected rejection for {filename} {resource} {prop}: {exc}") from exc
            print(f"Rejected as expected: {exc}")
        else:
            raise AssertionError(f"Accepted incompatible {filename} {resource} {prop}")


if __name__ == "__main__":
    main()
