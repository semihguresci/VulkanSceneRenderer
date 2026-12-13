"""Compare real, display-free scene renders from the build tree and relocated SDK."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from display_capture_test_support import capture_environment, require_validation


# frame number, scene revision, target generation, width, height, object X, camera Y
FRAMES = {
    "first": (1, 1, 1, 160, 96, -.25, 0),
    "retained": (2, 1, 1, 160, 96, -.25, 0),
    "moved": (3, 2, 1, 160, 96, .25, 0),
    "resized": (4, 2, 2, 224, 128, .25, .125),
}


def verify_frame(path, width, height, cx, dy):
    ppm = path.read_bytes()
    magic, size, maximum, data = ppm.split(b"\n", 3)
    if (magic, size, maximum) != (b"P6", f"{width} {height}".encode(), b"255") or len(data) != width * height * 3:
        raise ValueError(f"{path}: invalid PPM layout or extent")

    def color(i, j):
        start = (j * width + i) * 3
        return data[start:start + 3]

    # Sample the diagnostic palette instead of depending on GPU-specific rounding.
    background = bytes(3)
    front = color(round((1 + cx) * width / 2), height // 2)
    back = color(width // 6, height // 2)
    if len({background, front, back}) != 3:
        raise ValueError(f"{path}: missing triangle, panel or background")
    for j in range(height):
        y = 1 - 2 * (j + .5) / height - dy
        for i in range(width):
            x = 2 * (i + .5) / width - 1
            side = .4 * (.75 - y) / 1.25 - abs(x - cx)
            # Ignore subpixel rasterization differences at primitive edges.
            if min(abs(abs(x) - .8), abs(abs(y) - .65), abs(y + .5), abs(side)) < .001:
                continue
            panel = abs(x) < .8 and abs(y) < .65
            triangle = y > -.5 and side > 0
            expected = front if triangle else back if panel else background
            if color(i, j) != expected:
                raise ValueError(f"{path}: wrong coverage or depth order at ({i}, {j})")
    return sha256(ppm).hexdigest()


def run(host, shaders, work):
    work.mkdir()
    log = work / "host.log"
    print(f"Host log: {log}", flush=True)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = capture_environment(work)
    for key in ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XDG_RUNTIME_DIR", "MIR_SOCKET"):
        env.pop(key, None)
    with log.open("wb") as stream:
        result = subprocess.run([host, shaders, work, "--validation"], cwd=work, env=env,
                                stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=120)
    if result.returncode:
        raise RuntimeError(f"Scene host exited with status {result.returncode}, see {log}")
    require_validation(log)
    lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    devices = [line for line in lines if line.startswith("device=")]
    if (len(devices) != 2 or devices[0] != devices[1] or " driver=" not in devices[0] or
            not devices[0].endswith(" surface=none swapchain=none presentQueue=none validation=1")):
        raise ValueError(f"{log}: unexpected devices or presentation state {devices}")
    print(devices[0])
    rejected = [line for line in lines if line.startswith("rejected ")]
    for marker, count in (("geometry_debug.vert.spv", 1), ("geometry_debug.frag.spv", 2),
                          ("Submit a scene", 2), ("Mesh index", 2), ("extent 0x96", 2),
                          ("readback buffer size", 2)):
        if sum(marker in line for line in rejected) != count:
            raise ValueError(f"{log}: expected {count} rejections matching {marker!r}")

    frames = {}
    for cycle in (1, 2):
        if lines.count(f"cycle={cycle} teardown=complete") != 1:
            raise ValueError(f"{log}: missing teardown for cycle {cycle}")
        for name, (frame, revision, generation, w, h, cx, dy) in FRAMES.items():
            if lines.count(f"{name} frame={frame} scene={revision} target={generation} {w}x{h}") != 2:
                raise ValueError(f"{log}: wrong frame or generation for {name}")
            digest = verify_frame(work / str(cycle) / f"{name}.ppm", w, h, cx, dy)
            if frames.setdefault(name, digest) != digest:
                raise ValueError(f"{log}: inconsistent {name} across context lifetimes")
    if frames["first"] != frames["retained"] or frames["first"] == frames["moved"]:
        raise ValueError(f"{log}: failed update rollback or transform publication")
    return {"device": devices[0], "frames": frames,
            "sha256": {file.name: sha256(file.read_bytes()).hexdigest() for file in (
                host, shaders / "geometry_debug.vert.spv", shaders / "geometry_debug.frag.spv")}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("host", "shaders", "manifest", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_SCENE_RUNTIME") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_SCENE_RUNTIME=1 to run GPU validation")
        return 77
    installed = json.loads(args.manifest.read_text(encoding="utf-8"))
    work = Path(tempfile.mkdtemp(prefix="frames-", dir=args.output.resolve()))
    local = run(args.host.resolve(strict=True), args.shaders.resolve(strict=True), work / "local")
    external = run(Path(installed["host"]), Path(installed["shaders"]), work / "installed")
    (work / "report.json").write_text(json.dumps({"local": local, "installed": external}, indent=2), encoding="utf-8")
    if local["device"] != external["device"] or local["frames"] != external["frames"]:
        raise ValueError(f"{work}: installed runtime and build tree disagree")
    print(f"Verified 16 frame captures across four lifetimes. Report: {work / 'report.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
