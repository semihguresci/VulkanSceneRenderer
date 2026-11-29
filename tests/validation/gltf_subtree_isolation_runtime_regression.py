"""Verify temporary glTF subtree visibility through raster, picking, and Save As."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from display_capture_test_support import Asset, validation_log_error


OPT_IN = "CONTAINER_RUN_GPU_GLTF_SUBTREE_ISOLATION"
TECHNIQUES = ("deferred-raster", "forward-raster")
WIDTH, HEIGHT = 640, 360
CAMERA_Z, CAMERA_FOV = 6., 45.
UNLIT = "KHR_materials_unlit"
VISIBILITY = "KHR_node_visibility"
ROOT, FIRST, HIDDEN_CHILD, SECOND, CONTEXT, HIDDEN_SIBLING, HIDDEN_PARENT, INHERITED, NEST, NESTED = range(10)
SITE = {
    FIRST: (-2., .8),
    HIDDEN_CHILD: (-2., -.8),
    SECOND: (0., .8),
    CONTEXT: (2., .8),
    HIDDEN_SIBLING: (2., -.8),
    INHERITED: (0., -.8),
    NESTED: (-2., 0.),
}
NAMES = (
    "First bracket", "Shared fastener A", "Pre-hidden child", "Shared fastener B",
    "Independent context", "Pre-hidden sibling", "Pre-hidden parent",
    "Locally visible under hidden parent", "Nested carrier", "Visible nested marker",
)
LOCALLY_HIDDEN = {HIDDEN_CHILD, HIDDEN_SIBLING, HIDDEN_PARENT}
DISPLAYED = frozenset((FIRST, SECOND, CONTEXT, NESTED))
ISOLATED = frozenset((FIRST, NESTED))
REST_OF_SCENE = frozenset((SECOND, CONTEXT))
SETUP = "Hide context"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def write_json(path, content):
    path.write_text(json.dumps(content, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def fixture(path, *, replacement=False):
    asset = Asset()
    model = asset.model
    model["extras"] = {"isolationFixture": "replacement" if replacement else "original"}
    model["extensionsUsed"] = [UNLIT, VISIBILITY]
    model["materials"] = [
        dict(extensions={UNLIT: {}}, pbrMetallicRoughness=dict(baseColorFactor=[*rgb, 1.]))
        for rgb in ([.86, .08, .035], [.035, .83, .15])
    ]
    points = ((-.28, -.23, 0.), (.28, -.23, 0.), (.28, .23, 0.), (-.28, .23, 0.))
    attributes = {
        "POSITION": asset.accessor("VEC3", points),
        "NORMAL": asset.accessor("VEC3", [(0., 0., 1.)] * len(points)),
    }
    indices = asset.accessor("SCALAR", [0, 1, 2, 0, 2, 3], 5123, indices=True)
    model["meshes"] = [
        dict(primitives=[dict(attributes=attributes, indices=indices, material=material)])
        for material in range(len(model["materials"]))
    ]
    model["nodes"] = [dict(name=name) for name in NAMES]
    for source, (x, y) in SITE.items():
        model["nodes"][source].update(mesh=0 if source in (FIRST, SECOND) else 1,
                                      translation=[x, y, 0.])
    model["nodes"][ROOT]["children"] = [FIRST, HIDDEN_CHILD, HIDDEN_PARENT, NEST]
    model["nodes"][HIDDEN_PARENT]["children"] = [INHERITED]
    model["nodes"][NEST]["children"] = [NESTED]
    for source in (*LOCALLY_HIDDEN, INHERITED):
        model["nodes"][source]["extensions"] = {VISIBILITY: dict(visible=source == INHERITED)}
    model["scenes"] = [
        dict(name="All branches", nodes=[ROOT, SECOND, CONTEXT, HIDDEN_SIBLING]),
        dict(name="Without first bracket", nodes=[SECOND, CONTEXT, HIDDEN_SIBLING]),
    ]
    asset.write(path)


def pixel(source):
    x, y = SITE[source]
    pixels_per_unit = HEIGHT / (2 * CAMERA_Z * math.tan(math.radians(CAMERA_FOV / 2)))
    return [round(WIDTH / 2 + x * pixels_per_unit), round(HEIGHT / 2 - y * pixels_per_unit)]


class Sequence:
    def __init__(self):
        self.frame = 1
        self.events = []
        self.samples = {}

    def event(self, **fields):
        self.frame += 1
        self.events.append(dict(frame=self.frame, **fields))

    def isolate(self, source):
        self.event(subtreeIsolation={"sourceNode": source})

    def sample(self, label, visible, *, root=None, probe=None, setup=False, scene=0, replaced=False):
        if probe is not None:
            self.frame += 2
            self.event(viewportPointer=dict(action="select", pixel=pixel(probe)))
        self.frame += 3
        if probe is not None:
            self.events.append(dict(frame=self.frame, depthProbe=pixel(probe)))
        self.samples[label] = dict(frame=self.frame, visible=visible, root=root, probe=probe,
                                   setup=setup, scene=scene, replaced=replaced)

    def write(self, path):
        write_json(path, dict(schemaVersion=1, frames=self.frame, events=self.events,
                              sampleFrames=[sample["frame"] for sample in self.samples.values()],
                              camera=[dict(frame=1, position=[0., 0., CAMERA_Z], target=[0., 0., 0.])]))


def live_sequence(replacement):
    seq = Sequence()
    seq.sample("baseline", DISPLAYED, probe=SECOND)
    seq.event(nodeFlags=dict(sourceNode=CONTEXT, visible=False))
    seq.event(renderSetup=dict(action="capture", name=SETUP))
    seq.event(sceneHistory="undo")
    seq.isolate(ROOT)
    seq.sample("isolated-visible-descendant", ISOLATED, root=ROOT, probe=NESTED)
    seq.sample("isolated-shared-occurrence", ISOLATED, root=ROOT, probe=FIRST)
    seq.sample("isolated-excluded-shared-occurrence", ISOLATED, root=ROOT, probe=SECOND)
    seq.sample("isolated-prehidden-descendant", ISOLATED, root=ROOT, probe=HIDDEN_CHILD)
    seq.isolate(SECOND)
    seq.sample("retargeted-shared-occurrence", {SECOND}, root=SECOND, probe=SECOND)
    seq.sample("retargeted-old-subtree-excluded", {SECOND}, root=SECOND, probe=FIRST)
    seq.event(subtreeIsolation={"exit": True})
    seq.sample("restored-first-occurrence", DISPLAYED, probe=FIRST)
    seq.sample("restored-unrelated", DISPLAYED, probe=CONTEXT)
    seq.sample("restored-sibling-stays-hidden", DISPLAYED, probe=HIDDEN_SIBLING)
    seq.isolate(ROOT)
    seq.event(renderSetup=dict(action="activate", name=SETUP))
    seq.sample("render-setup-exits-isolation", DISPLAYED - {CONTEXT}, setup=True)
    seq.event(renderSetup=dict(action="deactivate"))
    seq.sample("render-setup-exit-keeps-isolation-cleared", DISPLAYED)
    seq.isolate(ROOT)
    seq.event(nodeAuthoring=dict(action="delete-subtree", sourceNode=ROOT))
    seq.sample("deleted-root-exits-isolation", REST_OF_SCENE, probe=SECOND)
    seq.event(sceneHistory="undo")
    seq.sample("undo-does-not-reactivate-isolation", DISPLAYED)
    seq.isolate(ROOT)
    seq.event(gltfScene=1)
    seq.sample("scene-switch-exits-isolation", REST_OF_SCENE, scene=1)
    seq.event(gltfScene=0)
    seq.sample("return-does-not-reactivate-isolation", DISPLAYED)
    seq.isolate(ROOT)
    seq.event(reload=str(replacement))
    seq.sample("replacement-exits-isolation", DISPLAYED, probe=CONTEXT, replaced=True)
    # --save-scene executes after this final member set has been presented.
    seq.isolate(ROOT)
    seq.sample("save-while-isolated", ISOLATED, root=ROOT, replaced=True)
    return seq


def reopen_sequence():
    seq = Sequence()
    seq.sample("reopened-shared-first", DISPLAYED, probe=FIRST)
    seq.sample("reopened-shared-second", DISPLAYED, probe=SECOND)
    seq.sample("reopened-hidden-child", DISPLAYED, probe=HIDDEN_CHILD)
    seq.sample("reopened-unrelated", DISPLAYED, probe=CONTEXT)
    return seq


def capture(renderer, directory, model, technique, sequence, environment, *, export=None):
    directory.mkdir(parents=True)
    sequence_path, output = directory / "sequence.json", directory / "viewport.png"
    sequence.write(sequence_path)
    args = [str(renderer), "--model", str(model), "--import-scale", "1", "--hidden",
            "--validation", "--no-ui", "--msaa", "1", "--no-taa", "--no-bloom", "--no-ray-query",
            "--no-ddgi", "--render-technique", technique, "--display-mode", "lit",
            "--width", str(WIDTH), "--height", str(HEIGHT),
            "--camera-position", "0", "0", str(CAMERA_Z), "--camera-target", "0", "0", "0",
            "--camera-fov", str(CAMERA_FOV), "--tone-map", "neutral", "--sky", "plain",
            "--background-color", ".08", ".09", ".12", "--fixed-dt", ".016666667",
            "--capture-sequence", str(sequence_path), "--screenshot", str(output), "--screenshot-viewport"]
    if export:
        export.parent.mkdir()
        args += ["--save-scene", str(export)]
    write_json(directory / "command.json", args)
    log = directory / "renderer.log"
    with log.open("w", encoding="utf-8") as stream:
        completed = subprocess.run(args, cwd=renderer.parent, env=environment, stdout=stream,
                                   stderr=subprocess.STDOUT, timeout=170,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(completed.returncode == 0 and not validation_log_error(messages)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages,
            f"Vulkan capture failed or did not use validation: {log}")
    return output


def sample_image(output, frame, final_frame):
    return output if frame == final_frame else output.with_name(f"{output.stem}.frame-{frame:04d}.png")


def image_membership(path, visible):
    from PIL import Image, ImageStat

    colors = {}
    with Image.open(path) as image:
        require(image.format == "PNG" and image.size == (WIDTH, HEIGHT), f"Wrong viewport PNG: {path}")
        rgb = image.convert("RGB")
        for source in SITE:
            x, y = pixel(source)
            sample = ImageStat.Stat(rgb.crop((x - 4, y - 4, x + 5, y + 5))).mean
            reference = ImageStat.Stat(rgb.crop((24, y - 4, 33, y + 5))).mean
            delta = max(abs(a - b) for a, b in zip(sample, reference, strict=True))
            if source in visible:
                channel = 0 if source in (FIRST, SECOND) else 1
                other = max(value for index, value in enumerate(sample) if index != channel)
                require(sample[channel] > other + 20 and delta > 24,
                        f"{path}: {NAMES[source]} missing or wrong color at {(x, y)}: {sample}")
            else:
                require(delta < 5, f"{path}: hidden {NAMES[source]} rendered at {(x, y)}: {sample}")
            colors[NAMES[source]] = sample
    return colors


def check_selection(state, rows, probe, visible, path):
    expected_pixel = pixel(probe)
    depth = state["depthProbe"]
    require(depth["pixel"] == expected_pixel, f"{path}: wrong pick probe pixel")
    interaction = depth["sceneInteraction"]
    raw_id, gpu, cpu = interaction["rawGpuId"], interaction["gpu"], interaction["cpu"]
    selected = state["gui"]["selectedMeshNodeId"]
    require(type(raw_id) is int and gpu is not None and cpu is not None, f"{path}: missing pick readback")
    # Every test surface is opaque. The optional transparent pick-depth
    # attachment is unavailable when there are no transparent pick draws.
    opaque_depth = depth["opaque"]
    if not visible:
        require(raw_id == 0 and opaque_depth == 0 and selected in (-1, 2**32 - 1)
                and all(route[key] is None for route in (gpu, cpu) for key in ("hit", "selection", "hover")),
                f"{path}: hidden {NAMES[probe]} was pickable")
        return dict(rawGpuId=raw_id, sourceNode=None, opaqueDepth=opaque_depth)

    hit = gpu["hit"]
    require(raw_id > 0 and opaque_depth is not None and opaque_depth > 0 and hit is not None
            and hit == gpu["selection"] == cpu["hit"] == cpu["selection"]
            and selected == hit["graphNode"],
            f"{path}: GPU, CPU, and viewport selection differ for {NAMES[probe]}")
    x, y = SITE[probe]
    columns = state["camera"]["unjitteredViewProjColumns"]
    clip_z = x * columns[0][2] + y * columns[1][2] + columns[3][2]
    clip_w = x * columns[0][3] + y * columns[1][3] + columns[3][3]
    require(math.isclose(opaque_depth, clip_z / clip_w, rel_tol=0., abs_tol=2e-6),
            f"{path}: depth does not match the opaque fixture plane at {NAMES[probe]}")
    cursor = selected
    ancestors = []
    while cursor != -1:
        require(cursor in rows and cursor not in ancestors, f"{path}: invalid picked ancestry")
        ancestors.append(cursor)
        cursor = rows[cursor]["parentGraphNode"]
    names = [rows[node]["name"] for node in ancestors]
    require(NAMES[probe] in names, f"{path}: picked wrong occurrence for {NAMES[probe]}: {names}")
    other = SECOND if probe == FIRST else FIRST
    require(NAMES[other] not in names, f"{path}: shared mesh resolved to both instances: {names}")
    return dict(rawGpuId=raw_id, graphNode=selected, sourceNode=hit["sourceNode"],
                sourceMesh=hit["sourceMesh"], opaqueDepth=opaque_depth, hierarchy=names)


def verify_sequence(output, seq, technique, source, replacement, *, reopened=False):
    evidence = {}
    for label, expected in seq.samples.items():
        path = sample_image(output, expected["frame"], seq.frame)
        state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
        metadata = json.loads(Path(f"{path}.capture.json").read_bytes())
        require(state["validationEnabled"] and state["technique"] == technique
                and state["resolution"] == [WIDTH, HEIGHT] and metadata["source"] == "viewport"
                and not metadata["includesUi"],
                f"{path}: wrong renderer or capture source")
        require(Path(state["scene"]["primary"]).resolve() == (replacement if expected["replaced"] else source)
                and state["gltfScenes"]["selected"] == expected["scene"],
                f"{path}: wrong model or active glTF scene")
        require(state["camera"]["position"] == [0., 0., CAMERA_Z],
                f"{path}: scene changes moved the fixed fixture camera")
        flags = state["gltfNodeFlags"]
        rows = {row["graphNode"]: row for row in flags["nodes"]}
        require(not flags["truncated"], f"{path}: missing hierarchy evidence")
        authored = {row["name"]: row for row in rows.values() if row["sourceIndex"] >= 0}
        isolation = state["subtreeIsolation"]
        root = expected["root"]
        require(isolation["rootGraphNode"] == (-1 if root is None else authored[NAMES[root]]["graphNode"])
                and isolation["rootSourceNode"] == (-1 if root is None else root),
                f"{path}: wrong isolation root: {isolation}")
        require(state["renderSetup"]["active"] == (SETUP if expected["setup"] else None),
                f"{path}: unexpected render setup preview")

        for index in SITE:
            row = authored.get(NAMES[index])
            if label == "deleted-root-exits-isolation" and index not in {SECOND, CONTEXT, HIDDEN_SIBLING}:
                require(row is None or row["retired"], f"{path}: deleted node was retained")
                continue
            require(row is not None and row["localVisible"] == (index not in LOCALLY_HIDDEN),
                    f"{path}: isolation altered the authored flag for {NAMES[index]}")
            if label == "scene-switch-exits-isolation" and index not in {SECOND, CONTEXT, HIDDEN_SIBLING}:
                require(not row["active"], f"{path}: alternate glTF scene retained an inactive member")
                continue
            inherited = index in DISPLAYED and (index != CONTEXT or not expected["setup"])
            require(row["active"] and row["inheritedVisible"] == inherited
                    and row["effectiveVisible"] == (index in expected["visible"]),
                    f"{path}: wrong inherited or presented flag for {NAMES[index]}: {row}")

        record = dict(frame=expected["frame"], isolation=isolation,
                      pixels=image_membership(path, expected["visible"]),
                      drawCount=state["gltfInstancing"]["drawCount"])
        if not reopened:
            require(record["drawCount"] == len(expected["visible"]), f"{path}: wrong raster draw membership")
        probe = expected["probe"]
        if probe is not None:
            record["pick"] = check_selection(state, rows, probe, probe in expected["visible"], path)
        evidence[label] = record

    if not reopened:
        a = evidence["isolated-shared-occurrence"]["pick"]
        b = evidence["retargeted-shared-occurrence"]["pick"]
        require(a["sourceNode"] == FIRST and b["sourceNode"] == SECOND
                and a["graphNode"] != b["graphNode"] and a["sourceMesh"] == b["sourceMesh"] == 0,
                f"{output}: isolation treated shared mesh data as one occurrence")
    return evidence


def verify_export(path, original):
    from gltf_accessor_runtime_regression import load_asset

    saved, buffers = load_asset(path)
    source = json.loads(original.read_bytes())
    require(saved["extras"] == source["extras"] and buffers and all(buffers),
            f"{path}: missing source document or packed geometry")
    by_name = {node["name"]: node for node in saved["nodes"] if "name" in node}
    for index, node in enumerate(source["nodes"]):
        expected = node.get("extensions", {}).get(VISIBILITY)
        name = NAMES[index]
        require(name in by_name and by_name[name].get("extensions", {}).get(VISIBILITY) == expected,
                f"{path}: Save As changed the authored visibility of {name}")
    require(len(saved["scenes"]) == len(source["scenes"]), f"{path}: scene list was lost on save")
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--managed-output", action="store_true")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--layer-dir", type=Path)
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run the renderer")
        return 77

    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    source, replacement = output / "shared.gltf", output / "replacement.gltf"
    print(f"glTF subtree isolation evidence: {output}", flush=True)
    fixture(source)
    fixture(replacement, replacement=True)
    live, reopened = live_sequence(replacement), reopen_sequence()
    live.write(output / "live-sequence.json")
    reopened.write(output / "reopen-sequence.json")
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    if args.generate_only:
        return 0

    renderer = args.renderer.resolve(strict=True)
    environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if args.layer_dir:
        environment["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    report = dict(passed=False, rendererSha256=hashlib.sha256(renderer.read_bytes()).hexdigest(), techniques={})
    try:
        for technique in TECHNIQUES:
            directory = output / technique
            saved = directory / "export" / "portable.glb"
            shots = capture(renderer, directory / "live", source, technique, live, environment, export=saved)
            retained = verify_sequence(shots, live, technique, source, replacement)
            sha = verify_export(saved, replacement)
            shots = capture(renderer, directory / "reopened", saved, technique, reopened, environment)
            report["techniques"][technique] = dict(live=retained, exportedSha256=sha,
                reopened=verify_sequence(shots, reopened, technique, saved, None, reopened=True))
        report["passed"] = True
    finally:
        write_json(output / "results.json", report)
    print("Both raster paths, occurrence-sensitive picks, isolation lifecycle, and portable Save As verified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
