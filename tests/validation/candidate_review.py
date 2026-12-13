"""Qualify a mixed IFC/glTF review on the packaged renderer, without private probes."""

import json
import math
from pathlib import Path
import shutil
import subprocess

from review_document_commands_runtime_regression import check_native, check_recording, run as replay, steps, translation
from review_scene_object_fixtures import fingerprint, fixture_gltf, require, write_json


IFC = Path(__file__).resolve().parents[1] / "fixtures/measurement/ruler-millimetres.ifc"
# The two transformed IFC triangle centroids are three metres apart. The
# central glTF badge is in front of the IFC and clear of both measurement rays.
ENDPOINTS = [[1, 1, -2], [4, 1, -2]]
BACKEND = "deferred-raster"


def read(path):
    return json.loads(path.read_bytes())


def check_ruler(ruler, bim):
    require(ruler["kind"] == "twoPoint" and ruler["status"] == "verified" and
            ruler["canonicalUnit"] == ruler["displayUnit"] == "m" and ruler["calibrationStatus"] == "known" and
            math.isclose(ruler["canonicalValue"], 3.0, abs_tol=2e-5), "Wrong calibrated IFC distance or units")
    for n, (anchor, point) in enumerate(zip(ruler["anchors"], ENDPOINTS, strict=True), 1):
        obj = anchor["source"]["object"]
        require(anchor["fromGeometry"] and anchor["status"] == "verified" and
                math.dist(anchor["worldPosition"], point) < 2e-5 and obj["sourceKey"] == "bim" and
                obj["ifcGuid"] == str(n) + "A" * 21 and obj["fingerprint"] == bim,
                f"IFC ruler endpoint {n} lost its geometry, position or source revision")


def run(candidate, work):
    work = work.resolve()
    fixtures = work / "fixtures"
    original, moved = work / "original", work / "moved"
    report = {"capabilities": {"backend": BACKEND, "mixedReview": "supported", "mediaReferences": "supported",
                               "videoDecoding": "unqualified"}, "receipts": {}}

    def launch(label, args, actions=None, **options):
        states = replay(candidate.renderer, work / label, args, actions or {}, camera_z=8, **options)
        for key, state in states.items():
            require(state["build"]["revision"] == candidate.revision and state["technique"] == BACKEND,
                    f"{label}/{key} unexpected renderer revision or technique")
            recovery = state["reviewRecovery"]
            require(not recovery["checkpointDiagnostic"] and not recovery["browserDiagnostic"],
                    f"{label}/{key} recovery error: {recovery}")
        report["receipts"][label] = f"{label}/frame.telemetry.json"
        return states

    with candidate.step("author", "host.gltf + ruler-millimetres.ifc + recording.mp4", BACKEND):
        fixtures.mkdir()
        shutil.copyfile(IFC, fixtures / IFC.name)
        fixture_gltf(fixtures / "host.gltf", "Host", .55, [.2, .3, .4], [0, 0, 0])
        subprocess.run([candidate.ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                        "testsrc2=size=96x64:rate=5:duration=1", "-c:v", "mpeg4", "-pix_fmt", "yuv420p",
                        fixtures / "recording.mp4"], timeout=30, check=True)
        for path in sorted(fixtures.iterdir()):
            candidate.fixture(path)
        # Keep the declared input set immutable and move the actual review
        # bundle. A stray absolute reference to its original path must fail.
        shutil.copytree(fixtures, original)
        model, bim, media = (original / name for name in ("host.gltf", IFC.name, "recording.mp4"))
        hashes = {key: fingerprint(path) for key, path in (("primary", model), ("bim", bim), ("media", media))}
        project, edited = original / "review.vsrproject", original / "edited.gltf"
        edits = steps(media, False)
        actions = {key: edits[key] for key in ("select", "move", "create", "place", "attach", "edit", "record")}
        actions["ruler"] = {"reviewObject": {"action": "measureDistance", "endpoints": ENDPOINTS}}
        actions["save"] = edits["save"]
        authored = launch("edit", ["--model", model, "--bim-model", bim, "--save-review-project", project,
                                   "--save-scene", edited], actions)
        check_native(authored["save"], .25, 1, 0, "project save")
        require(not authored["save"]["authoredSceneObjects"]["dirty"], "Project save left the review dirty")
        baseline = read(project)
        ruler, = baseline["measurements"]
        check_ruler(ruler, hashes["bim"])
        note, = baseline["sceneObjects"]["nodes"]
        binding = note["attachment"]
        require(note["kind"] == "note" and note["text"] == "checked" and binding["sourceKey"] == "primary" and
                binding["occurrence"].startswith("gltf/") and binding["revision"] == hashes["primary"] and
                note["localTransform"] == translation(.25, .25), "Wrong saved note, placement or glTF occurrence")
        asset, = baseline["sceneObjects"]["assets"]
        tile, = baseline["cameraLayout"]["tiles"]
        require(asset["fingerprint"] == hashes["media"] and tile["asset"] == asset["id"],
                "Review lost the recording or its layout")
        native = read(edited)
        require(next(row for row in native["nodes"] if row["name"] == "Host")["matrix"] == translation(.25) and
                all(value not in json.dumps(native) for value in ("Inspection", "recording.mp4", ruler["name"])),
                "Native glTF lost the edit or contains review metadata")
        project_hash = fingerprint(project)
        report.update(measurement=ruler, noteId=note["id"], occurrence=binding["occurrence"], mediaId=asset["id"])

    def check_live(state, path, *, missing=False, recovered=False):
        check_native(state, 0, 0, 0, path.name)
        check_recording(state, asset["id"], media, hashes["media"], path.name)
        review = state["reviewProject"]
        rows = {r["key"]: r for r in review["sources"]}
        require(Path(review["path"]).resolve() == path and set(rows) == {"primary", "bim"} and
                rows["primary"]["status"] == "ready" and Path(rows["primary"]["path"]).resolve() == model and
                rows["bim"]["status"] == ("missing" if missing else "ready") and
                (missing or Path(rows["bim"]["path"]).resolve() == bim), f"{path} incorrect source state: {rows}")
        live, = review["measurements"]
        require(live["id"] == ruler["id"] and (live["status"] == "Verified") == (not missing) and
                math.isclose(live["value"], 3.0, abs_tol=2e-5), f"{path} incorrect ruler state: {live}")
        nodes = state["authoredSceneObjects"]["nodes"]
        current = nodes[0]
        require(current["id"] == note["id"] and current["text"] == note["text"] and
                current["attachmentStatus"] == "Resolved" and current["worldTransform"] == translation(.25, .25) and
                all(current["attachment"][k] == binding[k] for k in ("occurrence", "sourceKey", "revision", "instance")),
                f"{path} lost the note or followed the exported scene instead of the original model")
        require(len(nodes) == (2 if recovered else 1) and (not recovered or nodes[1]["text"] == "recover me"),
                f"{path} unexpected recovered content")

    def check_saved(path):
        data = read(path)
        sources = {row["key"]: row for row in data["sources"]}
        for key, file, scale in (("bim", bim, .001), ("primary", model, 1.0)):
            source = sources[key]
            require(not Path(source["path"]).is_absolute() and (path.parent / source["path"]).resolve() == file and
                    source["fingerprint"] == hashes[key] and fingerprint(file) == hashes[key] and
                    math.isclose(source["metresPerSourceUnit"], scale, rel_tol=1e-6),
                    f"{path} incorrect {key} path, revision or scale")
        require(data["measurements"] == [ruler], f"{path} changed the saved measurement")
        recording, = data["sceneObjects"]["assets"]
        require(recording == asset and (path.parent / recording["path"]).resolve() == media and
                fingerprint(media) == hashes["media"] and data["cameraLayout"]["tiles"] == [tile],
                f"{path} lost the media or tile identity")
        return data

    with candidate.step("relocate", "review.vsrproject + edited.gltf", BACKEND):
        original.rename(moved)
        model, bim, media, project, edited = (moved / p.name for p in (model, bim, media, project, edited))
        check_saved(project)
        check_live(launch("moved-review", ["--review-project", project])["reopen"], project)
        exported = launch("moved-native", ["--model", edited])["reopen"]
        check_native(exported, .25, 0, 0, "relocated native glTF")
        require(not exported.get("authoredSceneObjects", {}).get("nodes") and
                not exported.get("cameraPlayer", {}).get("tiles"), "Unexpected native review objects or media")

    with candidate.step("relink", IFC.name, BACKEND):
        replacement = moved / "relocated" / IFC.name
        replacement.parent.mkdir()
        bim.rename(replacement)
        linked = moved / "relinked.vsrproject"
        target = dict(sourceKey="bim", path=str(replacement))
        relink = launch("relink", ["--review-project", project, "--save-review-project", linked], {
            "inspect": dict(reviewObject=dict(action="inspectRelink", **target)),
            "confirm": dict(reviewObject=dict(action="confirmMatchingRelink", **target)),
            "save": edits["save"],
        })
        check_live(relink["start"], linked, missing=True)
        check_live(relink["inspect"], linked, missing=True)
        report["missingMeasurementStatus"] = relink["start"]["reviewProject"]["measurements"][0]["status"]
        bim = replacement
        check_live(relink["confirm"], linked)
        check_live(relink["save"], linked)
        check_saved(linked)
        manual_hash = fingerprint(linked)

    with candidate.step("checkpoint", linked.name, BACKEND):
        store = work / "journal"
        added = dict(reviewObject=dict(action="createNote", name="Follow-up", text="recover me"))
        dirty = launch("unsaved", ["--review-project", linked], {"added": added}, recovery=store)["added"]
        require(dirty["authoredSceneObjects"]["dirty"], "The follow-up did not mark the project dirty")
        descriptor, = store.rglob("checkpoint-1.json")
        entry = read(descriptor)
        payload = descriptor.with_suffix(".vsrproject")
        require(entry["manualFingerprint"] == manual_hash and Path(entry["manualPath"]).resolve() == linked and
                entry["payloadFingerprint"] == fingerprint(payload), "Recovery refers to the wrong base or payload")
        restored = read(payload)["sceneObjects"]["nodes"][1]
        require(restored["text"] == "recover me", "Checkpoint lost the unsaved note")
        # A manual save retires the checkpoint. Preserve a small receipt of
        # its published identity before asking the application to recover it.
        write_json(work / "unsaved/checkpoint.json", entry)
        report["checkpoint"] = entry

    with candidate.step("recover", linked.name, BACKEND):
        recovered = moved / "recovered.vsrproject"
        recovery = launch("recover", ["--review-project", linked, "--save-review-project", recovered], {
            "restore": dict(reviewObject=dict(action="recoverCheckpoint", checkpoint=entry["id"])),
            "save": edits["save"],
        }, recovery=store, interval=24)
        require(recovery["start"]["reviewRecovery"]["offerOnStartup"] and
                recovery["restore"]["reviewRecovery"]["recovered"] and
                recovery["restore"]["reviewRecovery"]["dirty"], "Checkpoint was not offered and applied")
        check_live(recovery["restore"], linked, recovered=True)
        check_live(recovery["save"], recovered, recovered=True)
        require(check_saved(recovered)["sceneObjects"]["nodes"][1] == restored and not descriptor.exists(),
                "Manual recovery save lost the follow-up or failed to retire the checkpoint")

    with candidate.step("reopen", recovered.name, BACKEND):
        state = launch("final", ["--review-project", recovered], recovery=store)["reopen"]
        check_live(state, recovered, recovered=True)
        require(not state["reviewRecovery"]["offerOnStartup"] and not state["reviewRecovery"]["dirty"] and
                not state["authoredSceneObjects"]["dirty"], "Reopen offered stale recovery or unsaved content")
        require(fingerprint(project) == project_hash and fingerprint(linked) == manual_hash,
                "The original or manually relinked project was overwritten")
        report["outputs"] = {p.relative_to(work).as_posix(): fingerprint(p) for p in (project, edited, linked, recovered)}
    return report
