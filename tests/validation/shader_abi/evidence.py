"""Capture compilation evidence in build rules, independently of the ABI verdict."""

import hashlib
import json
from functools import lru_cache
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
INVENTORY = HERE / "inventory.json"


def load_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


@lru_cache(maxsize=None)
def compiler_identity(compiler, listing):
    libraries = listing.read_text(encoding="utf-8").splitlines()
    return {"path": compiler.as_posix(), "sha256": sha(compiler),
            "libraries": {name: sha(Path(name)) for name in libraries}}


def shader_record(build, filename):
    recipe = build / "shader-abi/recipes" / (filename + ".txt")
    build_id, compiler, source, *flags = recipe.read_text(encoding="utf-8").splitlines()
    base = build / "shader_reload_interfaces"
    return {
        "buildId": build_id, "module": filename, "recipeSha256": sha(recipe),
        "compiler": compiler_identity(Path(compiler), build / "shader-abi/compiler-libraries.txt"),
        "flags": flags,
        "source": Path(source).resolve().relative_to(ROOT).as_posix(), "sourceSha256": sha(Path(source)),
        "spirvSha256": sha(build / "spv_shaders" / filename),
        "reflectionSha256": sha(base / (filename + ".json")),
        "depfileSha256": sha(base / (filename + ".d")),
        "dependenciesSha256": (base / (filename + ".d.sha256")).read_text(encoding="ascii").strip(),
        "lookupsSha256": sha(base / (filename + ".d.lookups")),
    }


def layout_settings(options, definitions):
    packing = [arg for arg in options.split(";") if arg.startswith(("/Zp", "-Zp", "-fpack-struct"))]
    return packing, sorted(arg for arg in definitions.split(";") if arg.startswith("GLM_FORCE_"))


def host_record(build, config, executable):
    directory = build / "shader-abi"
    inputs = directory / config / "host-inputs.txt"
    (build_id, configuration, compiler, options, definitions, includes, renderer_flags, renderer_defs,
     scene_flags, scene_defs, *paths) = inputs.read_text(encoding="utf-8").splitlines()
    result = json.loads(subprocess.check_output([str(executable)]))
    if result["buildId"] != build_id or result["configuration"] != configuration or configuration != config:
        raise ValueError("The host executable belongs to a different build or configuration")
    result["compiler"] = dict(compiler=compiler, options=options, definitions=definitions, includes=includes)
    for target, flags, defs in (("renderer", renderer_flags, renderer_defs), ("scene", scene_flags, scene_defs)):
        if layout_settings(flags, defs) != layout_settings(options, definitions):
            raise ValueError(f"{target} and host probe use different packing or GLM definitions")
        result["compiler"][target] = dict(options=flags, definitions=defs)
    result["inputs"] = {name: sha(ROOT / name) for name in paths}
    result["recipes"] = {file: sha(directory / "recipes" / (file + ".txt"))
                         for file in load_json(INVENTORY)["variants"]}
    result["settingsSha256"] = sha(inputs)
    result["executableSha256"] = sha(executable)
    return result


if __name__ == "__main__":
    command, directory, name, *args = sys.argv[1:]
    tree = Path(directory)
    if command == "shader":
        write_json(tree / "shader-abi/recipes" / (name + ".json"), shader_record(tree, name))
    elif command == "host":
        write_json(tree / "shader-abi" / name / "host.json", host_record(tree, name, Path(args[0])))
    else:
        raise SystemExit("Unknown evidence command " + command)
