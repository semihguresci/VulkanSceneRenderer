#!/usr/bin/env python3
"""Verify IFC takeoff, viewport selection, project replay and stale inputs on Vulkan.

Set CONTAINER_RUN_GPU_BIM_TAKEOFF=1 and pass --renderer PATH --output DIRECTORY.
Requires the desktop renderer, Vulkan with Khronos validation and Python 3.10+.
Each run keeps the copied IFC, project, native logs, PNGs and telemetry in a
fresh subdirectory. No external models or media tools are required.
"""

import argparse
import json
import math
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp

from review_document_commands_runtime_regression import run as replay
from review_scene_object_fixtures import fingerprint, require, write_json


FIXTURE = Path(__file__).resolve().parents[1] / "fixtures/ifc-takeoff/wall-m.ifc"
WALL = dict(sourceKey="bim", sourceId="#40", guid="0Vv7NfPLD0JgQvJ34mlIph")
NET = dict(set="Qto_WallBaseQuantities", name="NetVolume", kind="volume", grouping="source")
SHOW = dict(bimTakeoff=dict(action="show"))


def check_table(state, name, total, dirty):
    table = state["bimTakeoff"]
    require(table["verified"] and not table["stale"] and not table["busy"] and not table["diagnostic"] and
            table["dirty"] == dirty and table["set"] == NET["set"] and table["name"] == name and
            table["unit"] == "m3", f"Unexpected {name} state: {table}")
    expected = dict(included=int(total is not None), excluded=int(total is None), missing=0, invalid=0, unresolved=0)
    require(table["coverage"] == expected, f"Wrong split-wall coverage: {table}")
    if total is None:
        require("canonicalTotal" not in table, f"An empty scope reported a quantity: {table}")
    else:
        require(math.isclose(table["canonicalTotal"], total, rel_tol=1e-12), f"Wrong {name} total: {table}")


def check_project(state, project, status):
    review = state["reviewProject"]
    bim, = review["sources"]
    require(Path(review["path"]).resolve() == project and bim["key"] == "bim" and bim["status"] == status and
            Path(bim["path"]).resolve() == project.parent / FIXTURE.name, f"Wrong live IFC source: {review}")


def exercise(renderer, work):
    model = work / FIXTURE.name
    shutil.copyfile(FIXTURE, model)
    revision = fingerprint(model)
    project = work / "takeoff.vsrproject"
    # The fixture has two draw primitives and one window opening. The bounding
    # box and gross volume are 2.4 m3. Only the authored net value is 2.0 m3.
    commands = {
        "gross": dict(bimTakeoff=dict(NET, action="compute", name="GrossVolume", grouping="storey", filter="level 01")),
        "empty": dict(bimTakeoff=dict(NET, action="compute", filter="Level 02")),
        "net": dict(bimTakeoff=dict(NET, action="compute")),
        "locate": dict(bimTakeoff=dict(action="locate", sourceKey="bim", sourceId="#40")),
        "save": dict(reviewObject=dict(action="saveProject")),
    }
    authored = replay(renderer, work / "author", ["--model", model, "--save-review-project", project],
                      commands, camera_z=8)
    check_table(authored["gross"], "GrossVolume", 2.4, True)
    check_table(authored["empty"], "NetVolume", None, True)
    for label in ("net", "locate", "save"):
        check_table(authored[label], "NetVolume", 2.0, label != "save")
    require(authored["net"]["gui"]["selectedBimObjectIndex"] == -1 and
            authored["locate"]["scene"]["auxiliaryObjectCount"] > 1 and
            authored["locate"]["gui"]["selectedBimObjectIndex"] >= 0 and
            authored["locate"]["bimTakeoff"].get("picked") == WALL and
            authored["save"]["bimTakeoff"].get("picked") == WALL,
            "Locate did not select the split wall #40 in the viewport")
    check_project(authored["save"], project, "ready")
    saved = json.loads(project.read_bytes())
    source, = saved["sources"]
    require(saved["version"] == 15 and source["key"] == "bim" and source["fingerprint"] == revision and
            not Path(source["path"]).is_absolute() and (work / source["path"]).resolve() == model,
            "Saved project lost its relative IFC path or revision")
    expected = dict(definition=dict(NET, filter="", selected=[]),
                    revisions=[dict(sourceKey="bim", fingerprint=revision)], occurrences=[WALL], unresolved=[])
    require(saved["takeoff"] == expected, f"Wrong persisted takeoff: {saved['takeoff']}")
    manual = fingerprint(project)

    reopened = replay(renderer, work / "reopen", ["--review-project", project], {"show": SHOW})["show"]
    check_table(reopened, "NetVolume", 2.0, False)
    check_project(reopened, project, "ready")
    require(fingerprint(model) == revision and fingerprint(project) == manual, "Reopen modified an input")

    # Keep both originals intact. Change only the authored scalar in a relocated
    # copy so byte count and geometry cannot stand in for revision verification.
    changed = work / "modified"
    changed.mkdir()
    copied = changed / project.name
    shutil.copyfile(project, copied)
    replacement = changed / model.name
    replacement.write_bytes(model.read_bytes().replace(b"'NetVolume',$,$,2.0,", b"'NetVolume',$,$,2.1,"))
    altered = fingerprint(replacement)
    require(altered != revision and altered["byteSize"] == revision["byteSize"], "Expected same-size IFC alteration")
    states = replay(renderer, work / "stale", ["--review-project", copied], {"show": SHOW})
    for label, state in states.items():
        table = state["bimTakeoff"]
        require(table["stale"] and not table["verified"] and not table["dirty"] and
                "canonicalTotal" not in table and "coverage" not in table,
                f"Changed input exposed a result at {label}: {table}")
    stale = states["show"]
    check_project(stale, copied, "changed")
    table = stale["bimTakeoff"]
    require(not table["busy"] and not table["diagnostic"], f"Changed-source replay failed: {table}")
    require(fingerprint(copied) == manual and fingerprint(replacement) == altered,
            "Changed-source replay wrote an input")
    write_json(work / "report.json", dict(validation="passed", revision=revision, changed=altered, project=manual,
               author={label: authored[label]["bimTakeoff"] for label in commands},
               reopened=reopened["bimTakeoff"], stale=table))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_BIM_TAKEOFF") != "1":
        print("Set CONTAINER_RUN_GPU_BIM_TAKEOFF=1 to run the native IFC takeoff regression.")
        return 77
    renderer = args.renderer.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="takeoff-", dir=args.output)).resolve()
    print(f"Native IFC takeoff artifacts in {work}", flush=True)
    exercise(renderer, work)
    print("IFC quantities, selection, project replay and stale-source checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
