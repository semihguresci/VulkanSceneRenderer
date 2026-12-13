"""Qualify the bounded raster interface inventory against its original build."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from evidence import HERE, INVENTORY, ROOT, host_record, load_json, sha, shader_record, write_json
from reflection import reflect


def match(where, fact, expected, actual):
    if type(expected) is not type(actual) or expected != actual:
        raise ValueError(f"{where} {fact}: host={expected!r}, shader={actual!r}")


def check_block(where, host, block_name, resource):
    expected = host["types"][block_name]
    block = resource["block"]
    match(where, "block", block_name, block["name"])
    if resource["type"] == "storageBuffer":
        match(where, "arrayStride", expected["size"], resource["arrayStride"])
    match(where, "size", expected["size"], block["size"])
    # The driver receives copied bytes. The allocation address of a C++ push
    # value can have weaker alignment than the block in shader memory.
    if resource["type"] != "pushConstant":
        match(where, "alignment", expected["alignment"], block["alignment"])
    fields = block["members"]
    match(where, "member names", sorted(expected["members"]), sorted(fields))
    for name, field in expected["members"].items():
        reflected = fields[name]
        for prop in ("offset", "arrayStride", "matrixStride", "major", "size", "type",
                     "components", "arrayCount", "rows", "columns"):
            if prop in field or prop in reflected:
                match(f"{where}.{name}", prop, field.get(prop), reflected.get(prop))
        match(f"{where}.{name}", "traits", sorted(field), sorted(reflected))
    return expected["host"]


def active_names(inventory, variant):
    entry = inventory["entries"][variant["interface"]]
    groups = list(entry["active"])
    if variant.get("ddgi"):
        groups.append("ddgi")
    if variant.get("msaa"):
        groups.append("contact")
    return {name for group in groups for name in inventory["groups"].get(group, [group])}


def compare_variant(inventory, host, filename, reflected):
    variant = inventory["variants"][filename]
    pipeline = variant["pipeline"]
    entry = inventory["entries"][variant["interface"]]
    where = f"{filename} {entry['entry']} ({pipeline})"
    active = active_names(inventory, variant)
    match(where, "active resources", sorted(active), sorted(reflected))
    layout = host["pipelines"][pipeline]
    order = layout["ddgi" if variant.get("ddgi") else "base"]
    # The inventory labels declaration rows, not their binding numbers. For
    # example the sixth DDGI read declaration has Vulkan binding number 11.
    declarations = {}
    for index, key in enumerate(order):
        if key in ("Empty", "Oit"):
            continue
        rows = host["layouts"][key]
        labels = inventory["layoutRows"][key]
        if len(labels) != len(rows) or len({r["binding"] for r in rows}) != len(rows):
            raise ValueError(f"{where} {key}: duplicate binding or unlabelled layout change")
        for label, row in zip(labels, rows):
            if label is None:
                continue
            if label == "uCamera" and key != ("Lighting" if pipeline == "DeferredLighting" else "Scene"):
                continue
            declarations[label] = dict(row, set=index, layout=key)
    mappings = {}
    for name, resource in reflected.items():
        location = f"{where} {name}"
        if name == "pc":
            declaration = layout["push"]
            props = ("type", "offset", "size")
        else:
            label = inventory["aliases"].get(name, name)
            if label not in declarations:
                raise ValueError(f"{location}: no matching host descriptor declaration")
            declaration = declarations[label]
            props = ("set", "binding", "type", "count")
        if entry["stage"] not in declaration["stages"]:
            raise ValueError(f"{location} stage: host={declaration['stages']}, shader={entry['stage']}")
        for prop in props:
            expected = declaration[prop]
            if prop == "count" and name in inventory["runtimeArrays"]:
                if expected <= 0:
                    raise ValueError(f"{location}: invalid host sampler capacity {expected}")
                expected = 0  # Slang and SPIR-V runtime array, no static length
            match(location, prop, expected, resource[prop])
        mappings[name] = dict(declaration)
        if name in inventory["blocks"]:
            block = inventory["blocks"][name]
            if name == "pc":
                block = block[pipeline]
            mappings[name]["hostType"] = check_block(location, host, block, resource)
    return mappings


def require_fresh(where, saved, actual):
    for key in sorted(saved.keys() | actual.keys()):
        if saved.get(key) != actual.get(key):
            raise ValueError(f"{where}: stale or foreign {key} evidence, rebuild shader_interfaces")


def validate_inputs(args, inventory):
    """Check all build identities before issuing any compatibility verdict."""
    build = args.build
    directory = build / "shader-abi"
    host = load_json(directory / args.config / "host.json")
    if host["buildId"] != args.build_id:
        raise ValueError("Host evidence belongs to a different CMake build")
    require_fresh("host", host, host_record(build, args.config, args.host))
    records = {}
    if not inventory["variants"] or inventory["schema"] != 1:
        raise ValueError("Missing or unsupported shader inventory")
    for filename, variant in inventory["variants"].items():
        record = load_json(directory / "recipes" / (filename + ".json"))
        if record["buildId"] != host["buildId"]:
            raise ValueError(f"{filename}: host and shader belong to different builds")
        require_fresh(filename, record, shader_record(build, filename))
        entry = inventory["entries"][variant["interface"]]
        flags = record["flags"]
        defines = [arg[2:] for arg in flags if arg.startswith("-D") and
                   not arg.startswith("-DCONTAINER_HAS_NANOVDB=")]
        if (record["source"] != "shaders/" + variant["source"] or
                flags[-2:] != ["-entry", entry["entry"]] or defines != variant.get("defines", []) or
                "-matrix-layout-column-major" not in flags):
            raise ValueError(f"{filename}: wrong source, entry point or compile options {flags}")
        records[filename] = record
    # Use exactly the dependency and include-search rules used for hot reload.
    result = subprocess.run([args.cmake, f"-DROOT={ROOT.as_posix()}", f"-DBUILD={build.as_posix()}",
                             "-DMODULES=" + ";".join(records), "-P", str(HERE / "VerifyDependencies.cmake")],
                            capture_output=True, text=True, errors="replace")
    if result.returncode:
        raise ValueError(f"Stale shader dependencies: {result.stderr.strip()}")
    return host, records


def verified_bytes(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"{path.name} changed during shader qualification")
    return data


def qualify(args, report):
    inventory = load_json(INVENTORY)
    host, records = validate_inputs(args, inventory)
    report.update(buildId=host["buildId"], configuration=args.config,
                  inventorySha256=sha(INVENTORY), hostSha256=sha(args.build / "shader-abi" / args.config / "host.json"),
                  unqualified=inventory["unqualified"], variants={})
    covered = set()
    for filename, record in records.items():
        variant = inventory["variants"][filename]
        entry = inventory["entries"][variant["interface"]]
        reflection = json.loads(verified_bytes(args.build / "shader_reload_interfaces" / (filename + ".json"),
                                               record["reflectionSha256"]))
        binary = verified_bytes(args.build / "spv_shaders" / filename, record["spirvSha256"])
        try:
            resources = reflect(reflection, binary, entry["entry"], entry["stage"], set(inventory["blocks"]))
        except ValueError as exc:
            raise ValueError(f"{filename}: {exc}") from exc
        declarations = compare_variant(inventory, host, filename, resources)
        covered.update(v["block"]["name"] for v in resources.values() if "block" in v)
        report["variants"][filename] = dict(
            evidence=record, pipeline=variant["pipeline"], entry=entry["entry"], stage=entry["stage"],
            inactive=sorted({item["name"] for item in reflection["parameters"]} - resources.keys()),
            host=declarations, shader=resources)
    match("qualified inventory", "blocks", sorted(host["types"]), sorted(covered))
    report.update(coveredBlocks=sorted(covered), status="passed")


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--config", required=True)
    parser.add_argument("--build-id", required=True)
    parser.add_argument("--host", required=True, type=Path)
    parser.add_argument("--cmake", required=True)
    return parser.parse_args()


def main():
    args = arguments()
    destination = args.build / "shader-abi" / args.config / "coverage.json"
    report = {"schema": "container.raster-shader-interfaces", "version": 1, "status": "unqualified"}
    write_json(destination, report)
    try:
        qualify(args, report)
    except (OSError, KeyError, TypeError, IndexError, ValueError, subprocess.CalledProcessError) as exc:
        report["error"] = str(exc)
        write_json(destination, report)
        print(f"Unqualified shader interfaces: {exc}", file=sys.stderr)
        return 1
    write_json(destination, report)
    print(f"Verified {len(report['variants'])} raster variants and {len(report['coveredBlocks'])} "
          f"host blocks ({destination})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
