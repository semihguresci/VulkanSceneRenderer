#!/usr/bin/env python3
"""Replay named IFC coordination checks in the stock Vulkan editor with sync validation."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp
from zipfile import ZipFile

from bim_clearance_runtime_regression import guid, write_layer_view, write_model
from review_document_commands_runtime_regression import run as replay
from review_scene_object_fixtures import fingerprint, require


def command(action, **fields):
    return {"bimClash": dict(action=action, **fields)}


def exercise(renderer, work):
    model = work / "mechanical.ifc"
    write_model(model)
    project = work / "services.vsrproject"
    archive = work / "clearance.bcfzip"
    report = work / "run.json"
    original = fingerprint(model)
    layers = work / "markers.bcfv"
    write_layer_view(layers, model, hashlib.sha256(model.read_bytes()).hexdigest(), metres_per_unit=1)
    # A separate, reproducible documentation view has no path or project status
    # overlays. It also checks the live panel and marker after a second run.
    proof = replay(renderer, work / "witness", ["--model", model], {
        "marker": dict(bimViewpoint=dict(action="import", path=str(layers))),
        "create": command("create", name="Service gap", guidsA=[guid(1)], guidsB=[guid(2)],
                          minimumClearanceMeters=.1),
        "run": command("run", check="Service gap", wait=True),
        "review": command("review", check="Service gap", result=0, disposition="inReview", note="Check routing"),
        "repeat": command("run", check="Service gap", wait=True),
        "frame": command("frame", check="Service gap", result=0),
    })["frame"]
    require(proof["bimClash"]["markerDrawCount"] > 0 and proof["coordinationChecks"][0]["revision"] == 2,
            "The live pair did not publish its witness after rerun")
    first = replay(renderer, work / "author", ["--model", model, "--save-review-project", project], {
        "create": command("create", name="Clearance", guidsA=[guid(1)], guidsB=[guid(2)],
                          minimumClearanceMeters=.1),
        "copy": command("duplicate", check="Clearance", name="Temporary"),
        "rename": command("rename", check="Temporary", name="Other"),
        "remove": command("delete", check="Other"),
        "run": command("run", check="Clearance", wait=True),
        "select": command("frame", check="Clearance", result=0),
        "review": command("review", check="Clearance", result=0, disposition="accepted", note="Measured on site"),
        "link": command("topic", check="Clearance", result=0, path=str(archive)),
        "repeat": command("topic", check="Clearance", result=0, path=str(archive)),
        "report": command("report", check="Clearance", path=str(report)),
        "hard": command("create", name="Intersections", guidsA=[guid(7)], guidsB=[guid(8)]),
        "hardRun": command("run", check="Intersections", wait=True),
        "save": dict(reviewObject=dict(action="saveProject")),
    }, camera_z=12)
    initial, = first["create"]["coordinationChecks"]
    kept, duplicate = first["copy"]["coordinationChecks"]
    require(kept["id"] == initial["id"] != duplicate["id"] and
            first["rename"]["coordinationChecks"][1]["id"] == duplicate["id"] and
            first["remove"]["coordinationChecks"] == [initial], "Definition management lost stable IDs")
    require(first["select"]["bimClash"]["selected"] == 0 and
            first["select"]["coordinationChecks"][0]["live"], "Could not frame live clash evidence")
    saved = json.loads(project.read_bytes())
    check, hard = saved["coordinationChecks"]
    require(saved["version"] == 16 and check["id"] == kept["id"], "Project lost the saved check")
    require(hard["definition"]["algorithm"] == "hardClash" and
            math.isclose(hard["latest"]["hits"][0]["volumeCubicMeters"], .064, rel_tol=1e-4),
            "Wrong hard clash volume in cubic metres")
    evidence = json.loads(report.read_bytes())
    require(evidence["complete"] and evidence["check"] == check and evidence["counts"]["new"] == 1,
            "Export does not match the project")
    source, = check["latest"]["sources"]
    row, = check["findings"]
    hit = row["current"]["hit"]
    require(source["fingerprint"] == original and len(source["placementRevision"]) == 64 and
            math.isclose(hit["clearanceMeters"], .075, abs_tol=2e-6) and
            hit["relation"] == "Gap" and hit["firstPoint"] != hit["secondPoint"] and
            row["reviews"][0]["disposition"] == "accepted", "Incorrect metric witness or review evidence")
    topic = row["topicGuid"]
    with ZipFile(archive) as file:
        markup, = [name for name in file.namelist() if name.endswith("/markup.bcf")]
        require(topic and topic in markup and b"Measured on site" in file.read(markup), "Incorrect BCF topic")
        viewpoints = [file.read(name) for name in file.namelist() if name.endswith(".bcfv")]
        require(len(viewpoints) == 1 and all(guid(n).encode() in viewpoints[0] for n in (1, 2)) and
                b"ifc:3:bim" in viewpoints[0], "Duplicate or unqualified BCF viewpoint")
    before = fingerprint(project)
    history = work / "history.json"
    cancelled = work / "cancelled.json"
    second = replay(renderer, work / "reopen", ["--review-project", project], {
        "rerun": command("run", check=check["id"], wait=True),
        "report": command("report", check=check["id"], path=str(history)),
        "cancel": command("run", check=check["id"], wait=True, cancel=True),
        "aborted": command("report", check=check["id"], path=str(cancelled)),
    })
    require(not second["start"]["coordinationChecks"][0]["live"], "Restored a stale live result")
    comparison = json.loads(history.read_bytes())
    same, = comparison["check"]["findings"]
    require(comparison["counts"]["persistent"] == 1 and same["reviews"] == row["reviews"] and
            same["topicGuid"] == topic and not same["needsReview"] and same["before"] == row["current"],
            "Reopen did not retain the review, topic and previous witness")
    abort = json.loads(cancelled.read_bytes())
    require(not abort["complete"] and abort["check"]["latest"]["cancelled"] and
            abort["counts"]["notRechecked"] == 1 and abort["counts"]["resolved"] == 0 and
            abort["check"]["lastComplete"] == comparison["check"]["latest"],
            "Cancellation discarded the prior complete run or implicitly resolved the clash")
    require(fingerprint(project) == before and fingerprint(model) == original, "Replay modified its inputs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_BIM_COORDINATION") != "1":
        print("Set CONTAINER_RUN_GPU_BIM_COORDINATION=1 to run the Vulkan coordination regression.")
        return 77
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="checks-", dir=args.output)).resolve()
    print(f"Native coordination artifacts in {work}", flush=True)
    exercise(args.renderer.resolve(strict=True), work)
    print("Named checks, comparison, metric evidence, BCF links and cancellation passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
