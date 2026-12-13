"""Exercise fail-closed provenance and unsupported reflection without touching the build."""

import argparse
from contextlib import contextmanager
from pathlib import Path
import shutil
import struct
import tempfile

import check
from evidence import INVENTORY, load_json, sha, write_json
from reflection import reflect


@contextmanager
def rejected(reason):
    try:
        yield
    except (ValueError, FileNotFoundError) as error:
        if reason not in str(error):
            raise AssertionError(f"Expected {reason!r}, got {error}") from error
    else:
        raise AssertionError(f"Accepted invalid evidence, expected {reason!r}")


@contextmanager
def restore(*files):
    original = [path.read_bytes() for path in files]
    try:
        yield
    finally:
        for path, data in zip(files, original):
            path.write_bytes(data)


def evidence_cases(args, scratch):
    inventory = load_json(INVENTORY)
    source = args.build
    args.build = scratch
    module = "gbuffer.vert.spv"
    directory = scratch / "shader-abi"
    host = directory / args.config / "host.json"
    settings = host.with_name("host-inputs.txt")
    receipt = directory / "recipes" / (module + ".json")
    recipe = receipt.with_suffix(".txt")
    for path in [host, settings, directory / "compiler-libraries.txt",
                 *[directory / "recipes" / (name + ".txt") for name in inventory["variants"]]]:
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / path.relative_to(scratch), path)
    for name in inventory["variants"]:
        for folder, suffix in (("shader-abi/recipes", ".json"), ("spv_shaders", ""),
                               ("shader_reload_interfaces", ".json"), ("shader_reload_interfaces", ".d"),
                               ("shader_reload_interfaces", ".d.lookups"), ("shader_reload_interfaces", ".d.sha256")):
            path = Path(folder) / (name + suffix)
            (scratch / folder).mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / path, scratch / path)

    def verify():
        check.validate_inputs(args, inventory)

    verify()
    with rejected("different CMake build"):
        check.validate_inputs(argparse.Namespace(**(vars(args) | {"build_id": "foreign"})), inventory)
    with restore(receipt), rejected("different builds"):
        write_json(receipt, dict(load_json(receipt), buildId="foreign"))
        verify()
    with restore(host), rejected("stale or foreign inputs"):
        saved = load_json(host)
        saved["inputs"]["include/Container/utility/SceneData.h"] = "previous header"
        write_json(host, saved)
        verify()
    with restore(settings), rejected("stale or foreign compiler"):
        lines = settings.read_text(encoding="utf-8").splitlines()
        lines[3] += " -DGLM_FORCE_DEFAULT_ALIGNED_GENTYPES"
        settings.write_text("\n".join(lines) + "\n", encoding="utf-8")
        verify()
    with restore(settings), rejected("renderer and host probe use different packing"):
        lines = settings.read_text(encoding="utf-8").splitlines()
        lines[6] += ";/Zp1"
        settings.write_text("\n".join(lines) + "\n", encoding="utf-8")
        verify()
    with restore(recipe), rejected("stale or foreign recipes"):
        with recipe.open("a", encoding="utf-8") as file:
            file.write("-DDDGI_DISABLED=1\n")
        verify()
    interfaces = scratch / "shader_reload_interfaces"
    reflection = interfaces / (module + ".json")
    binary = scratch / "spv_shaders" / module
    with restore(binary), rejected("stale or foreign spirvSha256"):
        binary.write_bytes((binary.parent / "gbuffer.frag.spv").read_bytes())
        verify()
    with restore(reflection), rejected("stale or foreign reflectionSha256"):
        reflection.write_text("{}", encoding="utf-8")
        verify()
    with restore(reflection), rejected(module + ".json"):
        reflection.unlink()
        verify()
    lookups = interfaces / (module + ".d.lookups")
    depfile = interfaces / (module + ".d")
    with restore(depfile, receipt), rejected(module + " shader source or include fingerprint is stale"):
        # A recorded dependency can change even when the main source is identical.
        original = depfile.read_text(encoding="utf-8")
        changed = original.replace("lighting_structs.slang", "gbuffer.slang")
        if original == changed:
            raise AssertionError("Expected the camera declaration in the compiler dependency list")
        depfile.write_text(changed, encoding="utf-8")
        write_json(receipt, dict(load_json(receipt), depfileSha256=sha(depfile)))
        verify()
    with restore(lookups, receipt), rejected(module + " shader include lookups changed"):
        # Simulate the appearance of an earlier candidate in the lookup path.
        with lookups.open("a", encoding="utf-8") as file:
            file.write(f"- {binary.as_posix()}\n")
        write_json(receipt, dict(load_json(receipt), lookupsSha256=sha(lookups)))
        verify()

    def parse():
        return reflect(load_json(reflection), binary.read_bytes(), "vertMain", "vertex", set(inventory["blocks"]))

    parse()
    with restore(reflection), rejected("Slang reflection version"):
        write_json(reflection, dict(load_json(reflection), version="unknown"))
        parse()
    with restore(binary), rejected("MatrixStride"):
        data = bytearray(binary.read_bytes())
        index = 20
        while index < len(data):
            opcode, count = struct.unpack_from("<HH", data, index)
            if opcode == 72 and struct.unpack_from("<I", data, index + 12)[0] == 7:
                # Delete OpMemberDecorate MatrixStride while retaining Slang JSON.
                del data[index:index + count * 4]
                break
            index += count * 4
        binary.write_bytes(data)
        parse()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="shader evidence ") as work:
        evidence_cases(check.arguments(), Path(work))
    print("Rejected stale artifacts, different builds and unsupported or missing layout facts")
