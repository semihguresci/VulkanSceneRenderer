#!/usr/bin/env python3
"""Replay review edits through native control requests and direct commands on Vulkan."""

import argparse
import json
import os
from pathlib import Path
import subprocess
from tempfile import mkdtemp

from display_capture_test_support import capture_environment, require_validation
from review_scene_object_fixtures import fingerprint, fixture_gltf, require, write_json


def translation(x, y=0):
    return [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, 0, 1]


def steps(recording, controls):
    def edit(action, **fields):
        return dict(reviewObject=dict(action=action, viaControls=controls, **fields))

    return {
        "select": dict(viewportPointer=dict(action="select", pixel=[640, 400])),
        "move": dict(nodeTransform=dict(node=dict(sourceNode=0), matrix=translation(.25))),
        "create": edit("createNote", name="Inspection", text="initial"),
        "place": edit("update", localTransform=translation(.5, .25)),
        "attach": edit("attach"),
        "edit": edit("editNote", text="checked"),
        "record": dict(reviewObject=dict(action="addRecording", path=str(recording))),
        "undoEdit": edit("undo"),
        "noChange": edit("editNote", text="initial"),
        "sameTarget": edit("rebind"),
        "wrongSelection": edit("editNote", expectedId=4294967295, text="stale"),
        "oldRevision": edit("editNote", expectedRevision=1, text="stale"),
        "badParent": edit("update", parent=4294967295),
        "alreadyAttached": edit("attach"),
        "redoEdit": edit("redo"),
        "undoMove": dict(sceneHistory="undo"),
        "redoMove": dict(sceneHistory="redo"),
        "copy": edit("duplicate"),
        "deleteCopy": edit("delete"),
        "undoDelete": edit("undo"),
        "undoCopy": edit("undo"),
        "detach": edit("detach"),
        "undoDetach": edit("undo"),
        "save": dict(reviewObject=dict(action="saveProject")),
        "changeSaved": edit("editNote", text="unsaved"),
        "restoreSaved": edit("undo"),
    }


def run(renderer, work, inputs, actions, *, camera_z=4, recovery=None, interval=2):
    work.mkdir()
    # Observe the frame before the next command. Recovery discovery and
    # inspection run asynchronously and need a longer interval than edits.
    events = [dict(frame=1 + interval * (i + 1), **event) for i, event in enumerate(actions.values())]
    frames = {"start": interval} if events else {"reopen": 8}
    frames.update({label: event["frame"] + interval - 1 for label, event in zip(actions, events)})
    end = max(frames.values())
    sequence = work / "sequence.json"
    write_json(sequence, dict(schemaVersion=1, frames=end, sampleFrames=[end],
                              telemetryFrames=list(frames.values())[:-1], events=events))
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    command = [
        renderer, *inputs, "--hidden", "--validation", "--width", "1280", "--height", "800",
        "--camera-position", "0", "0", str(camera_z), "--camera-target", "0", "0", "0", "--camera-fov", "43",
        "--import-scale", "1", "--no-ray-query", "--no-ddgi", "--no-taa", "--no-bloom", "--msaa", "1",
        "--render-technique", "deferred-raster", "--sky", "plain", "--fixed-dt", ".016666667",
        "--editor-layout", work / "layout.ini", "--review-recovery-dir", recovery or work / "recovery",
        "--capture-sequence", sequence, "--screenshot", work / "frame.png",
    ]
    log = work / "native.log"
    with log.open("wb") as stream:
        result = subprocess.run(command, cwd=renderer.parent, env=capture_environment(work), stdout=stream,
                                stderr=subprocess.STDOUT, timeout=120)
    require(result.returncode == 0, f"Native replay returned {result.returncode}, see {log}")
    require_validation(log)
    return {
        label: json.loads((work / ("frame.telemetry.json" if frame == end else
                                  f"frame.frame-{frame:04d}.telemetry.json")).read_bytes())
        for label, frame in frames.items()
    }


def check_native(state, x, undo, redo, label):
    host = next(row for row in state["gltfMerge"]["authoringNodes"] if row["sourceNode"] == 0)
    require(host["localColumns"][3] == [x, 0, 0, 1], f"{label} changed the host transform")
    require(state["sceneEditHistory"] == dict(undo=undo, redo=redo), f"{label} changed native history")
    require(state["nativeSceneDirty"] == bool(undo), f"{label} wrong native dirty state")


def check_recording(state, asset_id, recording, digest, label):
    asset, = state["authoredSceneObjects"]["assets"]
    tile, = state["cameraPlayer"]["tiles"]
    require(asset["kind"] == "videoFile" and asset["sha256"] == digest["sha256"] and
            Path(asset["path"]).resolve() == recording, f"{label} changed camera file")
    require(tile["assetId"] == asset["id"] == asset_id and tile["source"] == "file",
            f"{label} lost committed camera tile")


def semantic(state):
    # Compare values and relationships independently of allocated IDs, file
    # inspection progress, viewport layout, decoder availability and timestamps.
    doc = state["authoredSceneObjects"]
    keys = ("name", "kind", "text", "visible", "parent", "localTransform", "worldTransform",
            "attachmentStatus", "attachment")
    nodes = doc["nodes"]
    ids = [row["id"] for row in nodes]
    return dict(nodes=[{key: row[key] for key in keys} for row in nodes],
                selected=ids.index(doc["selected"]) if doc["selected"] is not None else None,
                media=[(row["kind"], row["sha256"]) for row in doc["assets"]],
                outcome=doc["lastOutcome"], dirty=doc["dirty"], undo=doc["undoAvailable"],
                redo=doc["redoAvailable"], nativeDirty=state["nativeSceneDirty"],
                nativeHistory=state["sceneEditHistory"])


def check_edits(states, actions, route, model_hash, recording, digest):
    def doc(label):
        return states[label]["authoredSceneObjects"]

    check_native(states["start"], 0, 0, 0, "start")
    check_native(states["select"], 0, 0, 0, "select")
    expected = dict(noChange="unchanged", sameTarget="unchanged", wrongSelection="stale", oldRevision="stale",
                    badParent="rejected", alreadyAttached="rejected")
    original, = doc("create")["nodes"]
    note_id = original["id"]
    asset_id = doc("record")["assets"][0]["id"]
    require(original["kind"] == "note" and original["name"] == "Inspection" and
            original["text"] == "initial" and original["attachment"] is None, "Note creation failed")
    require(doc("place")["nodes"][0]["worldTransform"] == translation(.5, .25), "Placement failed")
    require(doc("edit")["nodes"][0]["text"] == "checked" and doc("record")["lastOutcome"] == "applied" and
            doc("record")["nodes"] == doc("edit")["nodes"], "Recording commit changed the edited note")
    require(doc("undoEdit")["redoAvailable"] and doc("undoEdit")["nodes"][0]["text"] == "initial",
            "Undo did not reverse the edit across a camera commit")
    require(doc("redoEdit")["nodes"][0]["text"] == "checked" and not doc("redoEdit")["redoAvailable"],
            "Redo did not survive refused commands")
    require(doc("changeSaved")["nodes"][0]["text"] == "unsaved", "Post-save edit failed")
    require(doc("restoreSaved")["nodes"] == doc("save")["nodes"], "Undo did not restore saved content")
    require(doc("copy")["nodes"] == doc("undoDelete")["nodes"] and
            doc("deleteCopy")["nodes"] == doc("undoCopy")["nodes"], "Copy/delete history failed")
    require(doc("copy")["nodes"][1]["id"] != note_id, "Duplicated identity")
    require(doc("copy")["nodes"][1]["attachment"] == doc("copy")["nodes"][0]["attachment"],
            "Copy lost attachment")
    require(doc("detach")["nodes"][0]["attachment"] is None and
            doc("detach")["nodes"][0]["localTransform"] == translation(.5, .25), "Detach moved the note")

    summary = {}
    binding, recorded = None, False
    for label, event in actions.items():
        if label == "select":
            continue
        moved = label != "undoMove"
        state = states[label]
        check_native(state, .25 if moved else 0, int(moved), int(not moved), label)
        if label == "move":
            continue
        current = doc(label)
        summary[label] = semantic(state)
        if "viaControls" in event.get("reviewObject", {}):
            require(current["lastRoute"] == route, f"{label} did not use {route}")
            require(current["lastOutcome"] == expected.get(label, "applied"),
                    f'{label} returned {current["lastOutcome"]} ({current["status"]})')
        if label in expected:
            for field in ("revision", "nodes", "selected", "dirty", "undoAvailable", "redoAvailable"):
                require(current[field] == doc("undoEdit")[field], f"{label} changed {field}")
        require(current["dirty"] == (label not in ("save", "restoreSaved")), f"{label} wrong review dirty state")
        require(current["undoAvailable"], f"{label} lost authored history")
        nodes = current["nodes"]
        copied = label in ("copy", "undoDelete")
        require(len(nodes) == (2 if copied else 1) and nodes[0]["id"] == note_id, f"{label} wrong nodes")
        selection = None if label == "deleteCopy" else nodes[-1]["id"]
        require(current["selected"] == selection, f"{label} wrong selection")
        if label == "attach":
            binding = nodes[0]["attachment"]
            require(binding, "Attachment was not applied")
        recorded |= label == "record"
        if binding and label != "detach":
            node = nodes[0]
            target = node["attachment"]
            require(node["attachmentStatus"] == "Resolved" and target["sourceKey"] == "primary" and
                    target["occurrence"] == binding["occurrence"] and target["occurrence"].startswith("gltf/") and
                    target["instance"] is None and target["revision"] == model_hash,
                    f"{label} wrong attachment")
            require(node["localTransform"] == translation(.25, .25) and
                    node["worldTransform"] == translation(.5 if moved else .25, .25),
                    f"{label} did not follow native placement")
        if recorded:
            check_recording(state, asset_id, recording, digest, label)
        else:
            require(not current["assets"], f"{label} acquired an unexpected asset")
    return summary


def exercise(renderer, work, route, model, model_hash, recording, digest):
    folder = work / route
    project, edited = folder / "review.vsrproject", folder / "edited.gltf"
    actions = steps(recording, route == "controls")
    states = run(renderer, folder, ["--model", model, "--save-review-project", project, "--save-scene", edited], actions)
    summary = check_edits(states, actions, route, model_hash, recording, digest)
    saved = json.loads(project.read_bytes())
    source, = saved["sources"]
    asset, = saved["sceneObjects"]["assets"]
    node, = saved["sceneObjects"]["nodes"]
    tile, = saved["cameraLayout"]["tiles"]
    require((folder / source["path"]).resolve() == model and source["fingerprint"] == model_hash,
            "Review save changed original glTF reference")
    require((folder / asset["path"]).resolve() == recording and asset["fingerprint"] == digest and
            tile["asset"] == asset["id"], "Review save lost recording reference")
    observed = states["save"]["authoredSceneObjects"]["nodes"][0]
    require(node["text"] == "checked" and all(node[k] == observed[k] for k in node), "Wrong saved note")
    native = json.loads(edited.read_bytes())
    require(next(row for row in native["nodes"] if row["name"] == "Host")["matrix"] == translation(.25),
            "Native export lost the host edit")
    require("Inspection" not in json.dumps(native), "Authored note leaked into native export")

    project_dir = work / (route + "-project")
    reopened = run(renderer, project_dir, ["--review-project", project], {})["reopen"]
    check_native(reopened, 0, 0, 0, "project reopen")
    check_recording(reopened, asset["id"], recording, digest, "project reopen")
    doc = reopened["authoredSceneObjects"]
    restored, = doc["nodes"]
    require(not doc["dirty"] and not doc["undoAvailable"] and not doc["redoAvailable"],
            "Project reopened with stale history or dirty state")
    # Shutdown forces a final recovery probe, even on runs shorter than its
    # periodic interval. An automatic fallback update must remain clean.
    recovery = reopened["reviewRecovery"]
    require(not recovery["dirty"] and not recovery["checkpointDiagnostic"] and
            not any((project_dir / "recovery").rglob("checkpoint-*.vsrproject")),
            "Re-resolving the attachment produced a spurious recovery checkpoint")
    require(restored["id"] == node["id"] and restored["text"] == "checked" and
            all(restored["attachment"][key] == node["attachment"][key]
                for key in ("sourceKey", "occurrence", "revision", "instance")) and
            restored["attachmentStatus"] == "Resolved" and restored["worldTransform"] == translation(.25, .25),
            "Reopened note did not follow the original glTF")
    summary["reopen"] = semantic(reopened)

    changed_dir = work / (route + "-recovery")
    change = dict(reviewObject=dict(action="createNote", viaControls=route == "controls",
                                    name="Follow-up", text="recover me"))
    changed = run(renderer, changed_dir, ["--review-project", project], {"change": change})["change"]
    require(changed["authoredSceneObjects"]["dirty"], "New review content did not mark the project dirty")
    checkpoints = list((changed_dir / "recovery").rglob("checkpoint-*.vsrproject"))
    require(checkpoints, "Closing a changed project did not write a recovery checkpoint")
    latest = max(checkpoints, key=lambda path: int(path.stem.split("-")[-1]))
    recovered = json.loads(latest.read_bytes())["sceneObjects"]
    original, added = recovered["nodes"]
    require(original["id"] == node["id"] and original["attachment"]["fallbackWorld"] == translation(.25, .25)
            and added["text"] == "recover me" and recovered["assets"][0]["id"] == asset["id"],
            "Recovery lost the actual attachment fallback, added note or recording")
    summary["recovery"] = semantic(changed)

    exported = run(renderer, work / (route + "-native"), ["--model", edited], {})["reopen"]
    check_native(exported, .25, 0, 0, "native reopen")
    objects = exported.get("authoredSceneObjects", {})
    require(not objects.get("nodes") and not objects.get("assets") and not exported.get("cameraPlayer", {}).get("tiles"),
            "Review content leaked into native reopen")
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--ffmpeg", default=os.environ.get("CONTAINER_REVIEW_FFMPEG", "ffmpeg"))
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_REVIEW_COMMANDS") != "1":
        print("Set CONTAINER_RUN_GPU_REVIEW_COMMANDS=1 to run the native review command regression.")
        return 77
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="review-commands-", dir=args.output)).resolve()
    print(f"Native review command artifacts in {work}", flush=True)
    model, recording = work / "host.gltf", work / "recording.mp4"
    fixture_gltf(model, "Host", 1.3, [.2, .3, .4], [0, 0, 0])
    subprocess.run([args.ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=96x64:rate=5:duration=1", "-c:v", "mpeg4", "-pix_fmt", "yuv420p",
                    recording], check=True, timeout=30)
    model_hash, digest = fingerprint(model), fingerprint(recording)
    runs = {route: exercise(renderer, work, route, model, model_hash, recording, digest)
            for route in ("direct", "controls")}
    require(model_hash == fingerprint(model) and digest == fingerprint(recording), "Replay changed an input")
    for label, result in runs["direct"].items():
        require(result == runs["controls"][label], f"Control and direct replay diverged at {label}")
    write_json(work / "report.json", dict(host=model_hash, recording=digest, routes=runs, validation="passed"))
    print("Native and review history, recording, save/reopen and route parity passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
