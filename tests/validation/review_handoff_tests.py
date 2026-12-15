"""Exercise the native handoff CLI with portable, CPU-only review inputs."""

import argparse
import base64
import copy
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from xml.etree import ElementTree
import zlib

from review_scene_object_fixtures import fingerprint, fixture_gltf, require, write_json


IFC = Path(__file__).resolve().parents[1] / "fixtures/measurement/ruler-millimetres.ifc"
GUID_A, GUID_B = ("1" + "A" * 21, "2" + "A" * 21)
IDENTITY = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
VIEW_ID = "2eef5bf7-652e-48c9-8f78-ee8cefbeb73e"
VIEW = f"""<VisualizationInfo Guid="{VIEW_ID}">
  <Components><Selection><Component IfcGuid="{GUID_A}"/></Selection><Visibility DefaultVisibility="true"/></Components>
  <PerspectiveCamera>
    <CameraViewPoint><X>0</X><Y>-9</Y><Z>0</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>1</Y><Z>0</Z></CameraDirection>
    <CameraUpVector><X>0</X><Y>0</Y><Z>1</Z></CameraUpVector>
    <FieldOfView>43</FieldOfView><AspectRatio>1.6</AspectRatio>
  </PerspectiveCamera>
</VisualizationInfo>
"""


def read(path):
    return json.loads(path.read_bytes())


def png(rgb):
    # Three distinct 1x1 PNG files named label.png exercise collision handling.
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    header = struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(bytes([0, *rgb]))) + chunk(b"IEND", b""))


def models(folder):
    host = folder / "model/host.gltf"
    host.parent.mkdir(parents=True)
    fixture_gltf(host, "Host", .55, [1, 1, 1], [0, 0, 0])
    model = read(host)
    data = base64.b64decode(model["buffers"][0]["uri"].split(",")[1])
    uv = struct.pack("<8f", 0, 0, 1, 0, 1, 1, 0, 1)
    (host.parent / "host.bin").write_bytes(data + uv)
    (host.parent / "textures").mkdir()
    (host.parent / "textures/label.png").write_bytes(png([16, 189, 84]))
    model["buffers"] = [dict(uri="host.bin", byteLength=len(data + uv))]
    model["bufferViews"].append(dict(buffer=0, byteOffset=len(data), byteLength=len(uv), target=34962))
    model["accessors"].append(dict(bufferView=2, componentType=5126, count=4, type="VEC2"))
    model["meshes"][0]["primitives"][0]["attributes"]["TEXCOORD_0"] = 2
    model["images"] = [dict(uri="textures/label.png")]
    model["textures"] = [dict(source=0)]
    model["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"] = dict(index=0)
    write_json(host, model)
    return host, shutil.copyfile(IFC, folder / "ruler.ifc")


def asset(folder, name, kind, path, *, dependencies=(), **options):
    row = dict(id=name, kind=kind, path=path.relative_to(folder).as_posix(), fingerprint=fingerprint(path),
               dependencies=[dict(path=p, fingerprint=fingerprint(path.parent / p)) for p in dependencies],
               metresPerSourceUnit=None, gltfScene=None, width=0, height=0)
    row.update(options)
    return row


def add_references(folder, project):
    notes = folder / "notes"
    notes.mkdir()
    (notes / "label.png").write_bytes(png([65, 50, 201]))
    (notes / "issue.bcfv").write_text(VIEW, encoding="utf-8")
    (notes / "markup.bcf").write_text(f"""<Markup>
  <Topic Guid="3443d21c-4862-4cce-bb18-0373462812b5" TopicType="Issue" TopicStatus="Open">
    <Title>Check clearance</Title>
    <CreationDate>2026-03-01T12:00:00Z</CreationDate><CreationAuthor>review@example.invalid</CreationAuthor>
    <Viewpoints><ViewPoint Guid="{VIEW_ID}">
      <Viewpoint>issue.bcfv</Viewpoint><Snapshot>label.png</Snapshot>
    </ViewPoint></Viewpoints>
  </Topic>
</Markup>""", encoding="utf-8")
    project["annotationPaths"] = ["notes/markup.bcf"]
    image = folder / "label.png"
    image.write_bytes(png([251, 60, 25]))
    scene = project["sceneObjects"]
    scene["assets"].append(asset(folder, "diagram", "image", image, width=1, height=1))
    scene["nodes"].append(dict(id=max(row["id"] for row in scene["nodes"]) + 1, name="Plan", kind="image",
                               visible=True, parent=None, asset="diagram", localTransform=IDENTITY[:12] + [-1, -1, 0, 1],
                               vertices=[], text="", dimensions=[1, 1]))


def session(folder):
    # CPU inventory only. The native regression uses a real encoded clip.
    track = folder / "archive/track-000"
    track.mkdir(parents=True)
    media = track / "segment-000001.mp4"
    media.write_bytes(b"committed segment bytes")
    size = media.stat().st_size
    write_json(track / "segment-000001.json", dict(schema="container.camera-segment", version=1, ordinal=1,
                                                  codec="h264", media=media.name, mediaBytes=size))
    index = track.parent / "session.json"
    write_json(index, dict(schema="container.camera-session", version=1, state="complete", committedBytes=size,
                           tracks=[dict(directory=track.name, robotId="robot", cameraId="front")], telemetry=[]))
    return asset(folder, "archive", "cameraSession", index,
                 dependencies=["track-000/segment-000001.json", "track-000/segment-000001.mp4"])


def mixed_project(folder):
    host, bim = models(folder)
    video = folder / "clip.mp4"
    video.write_bytes(b"standalone recording bytes")
    assets = [asset(folder, "badge", "gltf", host, dependencies=["host.bin", "textures/label.png"],
                    metresPerSourceUnit=1.0, gltfScene=0),
              asset(folder, "anchors", "bim", bim, metresPerSourceUnit=.001),
              asset(folder, "recording", "videoFile", video), session(folder)]
    sources = []
    for row, key, kind in zip(assets[:2], ("primary", "bim"), ("primaryGltf", "bimModel")):
        fields = {k: row[k] for k in ("path", "fingerprint", "dependencies", "metresPerSourceUnit", "gltfScene")}
        sources.append(dict(key=key, kind=kind, importScale=1.0, placementMatrix=None,
                            placementTranslation=[5, 0, 0] if key == "primary" else [0, 0, 0], **fields))
    selection = dict(sourceKey="bim", ifcGuid=GUID_B, ifcSourceId="#45", fingerprint=fingerprint(bim),
                     gltfScene=None, gltfInstance=None, gltfPrimitive=None, gltfSourceNode=None)
    attachment = dict(instance=None, sourceKey="bim", revision=fingerprint(bim), occurrence="bim/#45",
                      fallbackWorld=IDENTITY)
    note = dict(id=1, name="Site note", kind="note", visible=True, parent=None, asset=None, localTransform=IDENTITY,
                vertices=[], text="Check clearance", dimensions=[1, 1], attachment=attachment)
    tiles = [dict(id=1, source="file", asset="recording", robotId="", cameraId="", positionNs=0,
                  followSession=False, speed=1),
             dict(id=2, source="archive", asset="archive", robotId="robot", cameraId="front", positionNs=0,
                  followSession=True, speed=1)]
    layout = dict(tiles=tiles, sessionAsset="archive", pinnedTile=1, columns=2, visible=True,
                  sessionPositionNs=0, sessionSpeed=1, capturePolicy="operatorUi")
    instances = [dict(id=i, name=row["id"], kind="model", visible=True, parent=None, asset=row["id"],
                      localTransform=IDENTITY, vertices=[], text="", dimensions=[1, 1])
                 for i, row in enumerate(assets[:2], 2)]
    project = dict(format="VulkanSceneRendererReviewProject", version=12, sources=sources,
                   viewpointXml=VIEW, viewpointStateXml=VIEW, selection=selection, measurements=[],
                   sceneObjects=dict(assets=assets, nodes=[note, *instances]), cameraLayout=layout,
                   inspectionChecks=[], explosionViews=[], assemblyParts=[])
    add_references(folder, project)
    path = folder / "coordination.vsrproject"
    write_json(path, project)
    return path


def invoke(validator, *args, success=True):
    run = subprocess.run([validator, *args], capture_output=True, timeout=30)
    require((run.returncode == 0) == success, f"{args}: exit {run.returncode}: {run.stdout!r} {run.stderr!r}")
    report = json.loads(run.stdout)
    if not success:
        require(report["diagnostics"] and not report.get("valid", report.get("ready")), report)
    return report


def local(root, name):
    path = (root / name).resolve()
    require(not Path(name).is_absolute() and path.is_relative_to(root), f"Nonportable path {name}")
    return path


def check_bcf(root, project):
    markup = local(root, project["annotationPaths"][0])
    entry = ElementTree.parse(markup).find("Topic/Viewpoints/ViewPoint")
    view = local(markup.parent, entry.findtext("Viewpoint"))
    snapshot = local(markup.parent, entry.findtext("Snapshot"))
    camera = ElementTree.parse(view).getroot()
    require(camera.attrib["Guid"] == entry.attrib["Guid"] == VIEW_ID and
            camera.find("Components/Selection/Component").attrib["IfcGuid"] == GUID_A and
            snapshot.read_bytes() == png([65, 50, 201]), "Lost BCF view or snapshot")
    return view


def verify_contents(validator, directory, source, full):
    # Derive hashes, file set and byte count from disk, independently of both reports.
    manifest = read(directory / "handoff.json")
    require(manifest["schema"] == "container.review-handoff" and manifest["version"] == 1 and
            manifest["projectVersion"] == source["version"] and manifest["complete"] is full and
            bool(manifest["omissions"]) != full, manifest)
    files = set()
    for entry in manifest["files"]:
        path = local(directory, entry["destination"])
        if entry["included"]:
            require(fingerprint(path) == entry["fingerprint"], entry)
            files.add(path)
        else:
            require(not full and not entry["required"] and not path.exists(), entry)
    actual = {file for file in directory.rglob("*") if file.is_file()} - {directory / "handoff.json"}
    require(actual == files and manifest["totalBytes"] == sum(p.stat().st_size for p in actual),
            f"Missing or stray payloads {files ^ actual}")
    verified = invoke(validator, "--verify-handoff", directory)
    require(verified["valid"] and verified["complete"] is full and
            verified["totalBytes"] == manifest["totalBytes"], verified)
    project = read(directory / "review.vsrproject")
    check_bcf(directory, project)
    normalized = copy.deepcopy(project)
    for rows, originals in ((normalized["sources"], source["sources"]),
                            (normalized["sceneObjects"]["assets"], source["sceneObjects"]["assets"])):
        for row, old in zip(rows, originals, strict=True):
            target = local(directory, row["path"])
            if not full and row["kind"] in {"videoFile", "cameraSession"}:
                require(not target.exists(), row)
            else:
                require(target in files and fingerprint(target) == old["fingerprint"], row)
                for dep in row["dependencies"]:
                    file = local(target.parent, dep["path"])
                    require(file in files and fingerprint(file) == dep["fingerprint"], dep)
                if row["kind"] in {"gltf", "primaryGltf"}:
                    model = read(target)
                    require((target.parent / model["images"][0]["uri"]).read_bytes() == png([16, 189, 84]),
                            "Failed to resolve glTF texture")
            row["path"] = old["path"]
    normalized["annotationPaths"] = source["annotationPaths"]
    require(normalized == source, "Collector changed review state or source identities")
    return project


def snapshot(folder):
    return {path: (path.stat().st_ino, path.stat().st_mtime_ns, fingerprint(path))
            for path in folder.rglob("*") if path.is_file()}


def exercise(validator, work):
    original = work / "original"
    project = mixed_project(original)
    source = read(project)
    before = snapshot(original)
    preview = invoke(validator, "--preview-handoff", project)
    require(preview["ready"] and preview["complete"] and preview["totalBytes"] > 0, preview)
    require(preview == invoke(validator, "--preview-handoff", project), "Nondeterministic preflight")
    for row in preview["files"]:
        require(row["kind"] and row["included"] and row["status"] == "ready" and
                isinstance(row["required"], bool) and row["destination"], row)
        require(fingerprint(Path(row["original"])) == row["fingerprint"], row)
    planned = {Path(row["original"]).resolve() for row in preview["files"]}
    require(set(before) == planned, "Preview inventory differs from the original project tree")
    full, partial = work / "complete", work / "no recordings"
    omitted = invoke(validator, "--exclude-media", "--preview-handoff", project)
    require(omitted["ready"] and not omitted["complete"] and
            any(not row["included"] and row["kind"] == "session" for row in omitted["files"]), omitted)
    for target, plan, options in [(full, preview, []), (partial, omitted, ["--exclude-media"])]:
        done = invoke(validator, *options, "--collect-handoff", project, target)
        require(done["ready"] and done["complete"] == plan["complete"] and
                done["totalBytes"] == plan["totalBytes"] == read(target / "handoff.json")["totalBytes"], done)
    published = snapshot(full)
    invoke(validator, "--collect-handoff", project, full, success=False)
    require(snapshot(full) == published and snapshot(original) == before, "A saved input or destination changed")

    # Include the BCF snapshot even though the project stores only the markup path.
    # File sizes alone cannot establish that the glTF texture is unchanged.
    for name, status in (("notes/label.png", "missing"), ("model/textures/label.png", "changed"),
                         ("clip.mp4", "missing"), ("label.png", "unreadable")):
        path = original / name
        data = path.read_bytes()
        if status == "changed":
            path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        else:
            path.unlink()
            if status == "unreadable":
                path.mkdir()
        failed = invoke(validator, "--preview-handoff", project, success=False)
        require(any(row["status"] == status and Path(row["original"]) == path for row in failed["files"]), failed)
        failed_target = work / status
        invoke(validator, "--collect-handoff", project, failed_target, success=False)
        require(not failed_target.exists(), f"Published {status} input")
        if name == "clip.mp4":
            excluded = invoke(validator, "--exclude-media", "--preview-handoff", project)
            require(excluded["ready"] and not excluded["complete"] and
                    any(not row["included"] and row["status"] == "missing" for row in excluded["files"]), excluded)
        if status == "unreadable":
            path.rmdir()
        path.write_bytes(data)

    stale = copy.deepcopy(source)
    stale["sceneObjects"]["nodes"][0]["attachment"]["revision"] = fingerprint(original / "clip.mp4")
    write_json(project, stale)
    unresolved = invoke(validator, "--preview-handoff", project, success=False)
    require(any("attachment" in message.lower() for message in unresolved["diagnostics"]), unresolved)
    write_json(project, source)

    original.rename(work / "unavailable")
    elsewhere = work / "recipient"
    elsewhere.mkdir()
    new = full.rename(elsewhere / "moved")
    verify_contents(validator, new, source, True)
    verify_contents(validator, partial.rename(elsewhere / "partial"), source, False)
    scanned = invoke(validator, "--inspect-local", new / "review.vsrproject")
    require(scanned["manifestValid"] and scanned["inspected"] and
            all(row["status"] in {"available", "identical"} for row in scanned["checks"]), scanned)
    markup = local(new, read(new / "review.vsrproject")["annotationPaths"][0])
    snapshot_path = markup.parent / "label.png"
    snapshot_path.write_bytes(png([1, 2, 3]))
    invoke(validator, "--verify-handoff", new, success=False)
    snapshot_path.write_bytes(png([65, 50, 201]))
    (markup.parent / "issue.bcfv").unlink()
    invoke(validator, "--verify-handoff", new, success=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--validator", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="handoff-", dir=args.output) as directory:
        exercise(args.validator.resolve(strict=True), Path(directory).resolve())
    print("Review preflight, portable collection, omissions, relocation and offline integrity passed.")


if __name__ == "__main__":
    main()
