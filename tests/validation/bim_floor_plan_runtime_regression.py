"""Check BIM floor-plan display, depth, and scene-linear capture across techniques."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from display_capture_test_support import Asset, validation_log_error


WIDTH, HEIGHT = 320, 240
POSITION, TARGET = [0, 3, 8], [0, 1, 0]
FOV = 45
FRAMES = {"off": 4, "ground": 5, "source": 6, "dim": 7, "narrow": 8, "depth": 9, "off-again": 10}
COMPARISONS = ("path-tracing", "forward-raster")
SOURCE = "source-elevation"
GROUND = "projected-ground"
GUI_RELOAD_FRAME = 5
GUI_RELOAD_HEIGHTS = (1.2, 2.7)
GUI_RELOAD_CASES = (
    (2, "original-off", "forward-raster", False),
    (4, "original-on", "forward-raster", True),
    (8, "replacement-off", "forward-raster", False),
    (12, "replacement-on", "forward-raster", True),
    (16, "replacement-off-again", "forward-raster", False),
    (20, "replacement-reenabled", "forward-raster", True),
    (24, "retained-deferred", "deferred-raster", True),
    (28, "retained-forward", "forward-raster", True),
)
STOREY_PANELS = (
    ("Ground", (-3., .4, -1.85, 1.05), {"storeyName": "Ground", "storeyId": "ground-id"}),
    ("", (-.55, 2.25, .55, 2.95), {}),
    ("upper-id", (1.85, 1.7, 3., 2.5), {"storeyId": "upper-id"}),
)
# Capture each change after one submitted frame. The Forward switch leaves the
# selected storey and line style in place, so it exercises retained state.
STOREY_CASES = (
    (4, "all-source", "deferred-raster", "", SOURCE, True),
    (8, "ground", "deferred-raster", "Ground", SOURCE, True),
    (12, "live-forward-ground", "forward-raster", "Ground", SOURCE, True),
    (16, "upper-id", "forward-raster", "upper-id", SOURCE, True),
    (20, "missing-storey", "forward-raster", "Missing storey", SOURCE, True),
    (24, "upper-projected", "forward-raster", "upper-id", GROUND, True),
    (28, "overlay-off", "forward-raster", "upper-id", GROUND, False),
    (32, "overlay-on", "forward-raster", "upper-id", GROUND, True),
    (36, "clear", "forward-raster", "", GROUND, True),
    (40, "back-to-deferred", "deferred-raster", "", SOURCE, True),
)
TERRAIN_PLAN_PANELS = (
    ("Terrain DTM", (-3.65, .75, -2.05, 1.75)),
    ("IfcWall", (-.7, 1.2, .7, 2.05)),
    ("Terrain DSM", (2.05, 1.65, 3.65, 2.45)),
)
TERRAIN_PLAN_CASES = (
    (4, "deferred-raster", None), (8, "deferred-raster", GROUND), (12, "deferred-raster", SOURCE),
    (16, "forward-raster", None), (20, "forward-raster", GROUND), (24, "forward-raster", SOURCE),
)
TERRAIN_PLAN_MODES = ("terrain-exclusion", "terrain-edge-control")
VISIBILITY_SELECTED_STOREY = "visibility-fixture:storey-selected"
VISIBILITY_FILTER_PHASES = (
    ("source-all-off", SOURCE, 0xFFFFFFFF, False, ""),
    ("source-all-on", SOURCE, 0xFFFFFFFF, True, ""),
    ("source-unique-off", SOURCE, 0, False, ""),
    ("source-unique-on", SOURCE, 0, True, ""),
    ("source-shared-on", SOURCE, 1, True, ""),
    ("source-restored", SOURCE, 0xFFFFFFFF, True, ""),
    ("ground-all-on", GROUND, 0xFFFFFFFF, True, ""),
    ("ground-unique-on", GROUND, 0, True, ""),
    ("ground-shared-on", GROUND, 1, True, ""),
    ("ground-restored", GROUND, 0xFFFFFFFF, True, ""),
    ("source-exact-storey", SOURCE, 0xFFFFFFFF, True, VISIBILITY_SELECTED_STOREY),
    ("source-exact-storey-hidden", SOURCE, 1, True, VISIBILITY_SELECTED_STOREY),
    ("source-exact-storey-restored", SOURCE, 0xFFFFFFFF, True, VISIBILITY_SELECTED_STOREY),
    ("ground-exact-storey", GROUND, 0xFFFFFFFF, True, VISIBILITY_SELECTED_STOREY),
    ("ground-exact-storey-hidden", GROUND, 1, True, VISIBILITY_SELECTED_STOREY),
    ("ground-exact-storey-restored", GROUND, 0xFFFFFFFF, True, VISIBILITY_SELECTED_STOREY),
)
VISIBILITY_FILTER_CASES = tuple(
    (4 * (index + 1), technique, label, elevation, hidden, enabled, storey_id)
    for index, (technique, (label, elevation, hidden, enabled, storey_id)) in enumerate(
        (technique, phase) for technique in ("deferred-raster", "forward-raster")
        for phase in VISIBILITY_FILTER_PHASES)
)
VISIBILITY_SVG_LINES = {
    "source-all-on": (((40., 50.), (88., 50.)), ((112., 50.), (160., 50.))),
    "source-unique-on": (((112., 50.), (160., 50.)),),
    "source-shared-on": (((40., 50.), (88., 50.)), ((112., 50.), (160., 50.))),
    "source-exact-storey-hidden": (((40., 50.), (88., 50.)),),
}
OVERVIEW_EXTENT = (512, 384)
OVERVIEW_CASES = (
    (4, "deferred-off", "deferred-raster", False),
    (8, "deferred-on", "deferred-raster", True),
    (12, "forward-preserved", "forward-raster", True),
    (16, "forward-off", "forward-raster", False),
    (20, "forward-on", "forward-raster", True),
)
LIT_OCCLUSION_CASES = (
    (4, "deferred-off", "deferred-raster", False, False),
    (8, "deferred-on", "deferred-raster", True, False),
    (12, "deferred-exposure", "deferred-raster", True, False),
    (16, "deferred-off-again", "deferred-raster", False, False),
    (20, "deferred-depth", "deferred-raster", True, True),
    (24, "deferred-restored", "deferred-raster", True, False),
    (28, "forward-preserved", "forward-raster", True, False),
    (32, "forward-off", "forward-raster", False, False),
    (36, "forward-depth", "forward-raster", True, True),
    (40, "forward-restored", "forward-raster", True, False),
    (44, "deferred-return", "deferred-raster", True, False),
)
LIT_OCCLUSION_COLOR = (.64, .035, .64)
SSR_GLASS_CASES = (
    (6, "deferred-raster", "off"),
    (12, "deferred-raster", "presentation"),
    (18, "deferred-raster", "depth"),
    (24, "forward-raster", "depth"),
    (30, "forward-raster", "off"),
    (36, "forward-raster", "presentation"),
)
SSR_MSAA_SWITCH_FRAMES = (19, 43)
# The depth-tested settings stay active on both switch frames.
SSR_MSAA_DIAGNOSTIC_CASES = (
    *SSR_GLASS_CASES[:3],
    (SSR_MSAA_SWITCH_FRAMES[0], "forward-raster", "depth"),
    *SSR_GLASS_CASES[3:],
    (42, "forward-raster", "depth"),
    (SSR_MSAA_SWITCH_FRAMES[1], "deferred-raster", "depth"),
    (48, "deferred-raster", "depth"),
)
SSR_MSAA_DIAGNOSTIC_MODES = ("ssr-diagnostic-msaa", "linear-ssr-diagnostic-msaa")
SSR_FLOOR_PLAN_MODES = {
    "ssr-glass": "high",
    "ssr-diagnostic": "confidence",
    "linear-ssr-diagnostic": "confidence",
    "linear-ssr-miss-reason": "miss-reason",
    **dict.fromkeys(SSR_MSAA_DIAGNOSTIC_MODES, "confidence"),
}
SSR_CONFIDENCE, SSR_MISS_REASON = 3, 8
DEPTH_TRANSPARENCY_ZONES = (
    ("clear", -1.2, (), 0),
    ("behind", -.4, (-1.5, -1.2), 166),
    ("front", .4, (1.2, 1.5), 166),
    ("opaque", 1.2, (1.5,), 255),
)
DEPTH_TRANSPARENCY_CASES = (
    (4, "off", "deferred-raster"), (8, "depth", "deferred-raster"), (12, "no-depth", "deferred-raster"),
    (16, "off", "forward-raster"), (20, "depth", "forward-raster"), (24, "no-depth", "forward-raster"),
)
DENSE_DEPTH_TRANSPARENCY_CASES = (
    (4, "off", "deferred-raster"), (8, "no-depth", "deferred-raster"), (12, "depth", "deferred-raster"),
    (16, "retained-depth", "forward-raster"), (20, "off", "forward-raster"),
    (24, "depth", "forward-raster"), (28, "no-depth", "forward-raster"),
)
DENSE_REAR_LAYERS, DENSE_REAR_ALPHA = 64, 8
DEPTH_TRANSPARENCY_RUNS = {
    "depth-transparency": DEPTH_TRANSPARENCY_CASES,
    "linear-depth-transparency": tuple(case for case in DEPTH_TRANSPARENCY_CASES if case[1] != "no-depth"),
    "overview-depth-transparency": DEPTH_TRANSPARENCY_CASES,
}
OIT_DIAGNOSTIC_MODES = {
    "capture-occlusion": 17,
    "transparency": 6,
    "revealage": 7,
    "capture-coverage": 15,
    "capture-overlap": 16,
}
SHADOW_PLAN_MODES = ("shadow-cascades", "shadow-cascades-lit-control")
SHADOW_PLAN_CASES = (
    (4, "deferred-off", "deferred-raster", False), (8, "deferred-on", "deferred-raster", True),
    (12, "forward-retained", "forward-raster", True), (16, "forward-off", "forward-raster", False),
    (20, "forward-on", "forward-raster", True), (24, "deferred-return", "deferred-raster", True),
)
SHADOW_PLAN_COLOR = (.1, 1, .1)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def panel(mesh_id, bounds, z, *, upper_z=None):
    left, bottom, right, top = bounds
    upper_z = z if upper_z is None else upper_z
    # Dotbim Z-up axes map (x, y, z) to (x, z, -y) in renderer space.
    points = [[left, -z, bottom], [right, -z, bottom], [right, -upper_z, top], [left, -upper_z, top]]
    return {"mesh_id": mesh_id, "coordinates": [value for point in points for value in point],
            "indices": [0, 1, 2, 0, 2, 3]}


def fixture(path, *, wall_y=(1.2, 2.1), wall_guid="wall"):
    model = {
        "schema_version": "1.1.0",
        "meshes": [panel(1, (-2, wall_y[0], 2, wall_y[1]), 0), panel(2, (-2.2, .2, -.25, .8), 1.2)],
        "elements": [
            {"mesh_id": 1, "guid": wall_guid, "type": "IfcWall", "storeyName": "Upper",
             "color": {"r": 164, "g": 164, "b": 164, "a": 255}},
            # Roofs contribute depth, but the floor-plan extractor excludes them.
            {"mesh_id": 2, "guid": "occluder", "type": "IfcRoof",
             "color": {"r": 202, "g": 202, "b": 202, "a": 255}},
        ],
    }
    path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")


def storey_fixture(path):
    model = {"schema_version": "1.1.0", "meshes": [], "elements": []}
    for index, (_, bounds, metadata) in enumerate(STOREY_PANELS, start=1):
        model["meshes"].append(panel(index, bounds, 0))
        model["elements"].append({"mesh_id": index, "guid": f"panel-{index}", "type": "IfcWall",
                                  "color": {"r": 164, "g": 164, "b": 164, "a": 255}, **metadata})
    path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")


def terrain_plan_fixture(path, *, edge_control=False):
    model = {"schema_version": "1.1.0", "meshes": [], "elements": []}
    for index, (kind, bounds) in enumerate(TERRAIN_PLAN_PANELS, start=1):
        terrain = kind != "IfcWall"
        # A steep terrain face with horizontal top and bottom edges qualifies geometrically for linework.
        model["meshes"].append(panel(index, bounds, 0, upper_z=-.35 if terrain else None))
        color = {"r": 48, "g": 185, "b": 52} if terrain else {"r": 164, "g": 164, "b": 164}
        model["elements"].append({"mesh_id": index, "guid": f"panel-{index}",
                                  "type": "IfcWall" if edge_control else kind, "color": {**color, "a": 255}})
    path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")


def visibility_filter_fixture(path):
    model = {"schema_version": "1.1.0", "meshes": [], "elements": []}
    for index, (name, bounds) in enumerate((
        ("unique-wall", (-3., 1.2, -.6, 2.1)),
        ("shared-first", (.6, 1.2, 3., 2.1)),
        ("shared-second", (.6, 1.2, 3., 2.7)),
    ), start=1):
        # The right occurrences have the same authored bottom edge. Hiding
        # its first contributor must retain linework owned by the second.
        model["meshes"].append(panel(index, bounds, 0))
        model["elements"].append({"mesh_id": index, "guid": name, "type": "IfcWall",
                                  "storeyName": "Repeated storey",
                                  "storeyId": ("visibility-fixture:storey-other" if index == 3
                                                else VISIBILITY_SELECTED_STOREY),
                                  "color": {"r": 164, "g": 164, "b": 164, "a": 255}})
    path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")


def overview_transparency_fixture(path):
    meshes = [panel(1, (-3., 1.1, -.55, 2.25), 0), panel(2, (.55, 1.1, 3., 2.25), 0)]
    # Two nearly opaque transparent roofs cover only the left wall. Roofs do not
    # contribute plan lines. The right wall provides a control in the same frame.
    meshes += [panel(3, (-3.45, .7, -.25, 2.65), 1.2), panel(4, (-3.45, .7, -.25, 2.65), 1.5)]
    elements = []
    for mesh_id, name, kind, gray, alpha in (
        (1, "left-wall", "IfcWall", 145, 255), (2, "right-wall", "IfcWall", 145, 255),
        (3, "left-roof-back", "IfcRoof", 180, 250), (4, "left-roof-front", "IfcRoof", 180, 250),
    ):
        elements.append({"mesh_id": mesh_id, "guid": name, "type": kind,
                         "color": {"r": gray, "g": gray, "b": gray, "a": alpha}})
    path.write_text(json.dumps({"schema_version": "1.1.0", "meshes": meshes, "elements": elements},
                               indent=2) + "\n", encoding="utf-8")


def lit_occlusion_fixture(path):
    # In screen order: two transparent roofs, an opaque roof, and open space.
    # IfcRoof triangles contribute occlusion and never generate floor-plan lines.
    parts = (
        ("transparent-wall", "IfcWall", (-1.40, 1.1, -.72, 2.25), 0, 145, 255),
        ("opaque-wall", "IfcWall", (-.34, 1.1, .34, 2.25), 0, 145, 255),
        ("clear-wall", "IfcWall", (.72, 1.1, 1.40, 2.25), 0, 145, 255),
        ("transparent-roof-back", "IfcRoof", (-1.58, .7, -.60, 2.65), 1.2, 180, 250),
        ("transparent-roof-front", "IfcRoof", (-1.58, .7, -.60, 2.65), 1.5, 180, 250),
        ("opaque-roof", "IfcRoof", (-.47, .7, .47, 2.65), 1.2, 180, 255),
    )
    meshes, elements = [], []
    for mesh_id, (name, kind, bounds, z, gray, alpha) in enumerate(parts, start=1):
        meshes.append(panel(mesh_id, bounds, z))
        elements.append({"mesh_id": mesh_id, "guid": name, "type": kind,
                         "color": {"r": gray, "g": gray, "b": gray, "a": alpha}})
    path.write_text(json.dumps({"schema_version": "1.1.0", "meshes": meshes, "elements": elements},
                               indent=2) + "\n", encoding="utf-8")


def transmission_glass_fixture(path):
    asset = Asset()
    extension = "KHR_materials_transmission"
    asset.model["extensionsUsed"] = [extension]
    asset.model["materials"] = [{
        "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1], "metallicFactor": 0, "roughnessFactor": .05},
        "extensions": {extension: {"transmissionFactor": .9}},
    }]
    # This pane covers the left BIM wall. Optical transmission triggers the
    # scene snapshot that an ordinary alpha-blended BIM roof does not request.
    positions = [(-1.6, .7, 1.8), (-.58, .7, 1.8), (-.58, 2.65, 1.8), (-1.6, 2.65, 1.8)]
    asset.model["meshes"] = [{"primitives": [{
        "attributes": {"POSITION": asset.accessor("VEC3", positions),
                       "NORMAL": asset.accessor("VEC3", [(0, 0, 1)] * 4)},
        "indices": asset.accessor("SCALAR", [0, 1, 2, 0, 2, 3], 5123, indices=True),
        "material": 0,
    }]}]
    asset.write(path)


def depth_transparency_fixture(path, *, dense=False):
    meshes, elements = [], []

    def add_panel(name, kind, bounds, z, gray, alpha):
        mesh_id = len(meshes) + 1
        meshes.append(panel(mesh_id, bounds, z))
        elements.append({"mesh_id": mesh_id, "guid": name, "type": kind,
                         "color": {"r": gray, "g": gray, "b": gray, "a": alpha}})

    for label, x, roof_depths, alpha in DEPTH_TRANSPARENCY_ZONES:
        # The wall generates ground-plan linework at y=0, z=0. Its mesh starts
        # higher, so it cannot hide transparent roofs behind the measured line.
        add_panel(f"{label}-wall", "IfcWall", (x - .25, .65, x + .25, 1.2), 0, 145, 255)
        half_height = .28
        if dense and label == "behind":
            roof_depths = tuple(-1.2 - i * .012 for i in range(DENSE_REAR_LAYERS))
            alpha = DENSE_REAR_ALPHA
            # Keep the stack narrow enough to fit the global and striped pools.
            half_height = .075
        for i, z in enumerate(roof_depths):
            # The larger roof covers the entire line with margin and does not
            # generate its own plan edges. Only its depth changes between pairs.
            add_panel(f"{label}-roof-{i}", "IfcRoof", (x - .34, -half_height, x + .34, half_height), z, 180, alpha)
    path.write_text(json.dumps({"schema_version": "1.1.0", "meshes": meshes, "elements": elements},
                               indent=2) + "\n", encoding="utf-8")


def shadow_cascades_fixture(path):
    # Matching linework with opaque depth behind both strips, and two nearly
    # opaque transparent panes only in front of the left strip.
    parts = (
        ("left-plan", "IfcWall", (-1.35, 0, -.25, 1.3), 0, 130, 255),
        ("right-plan", "IfcWall", (.25, 0, 1.35, 1.3), 0, 130, 255),
        ("backing", "IfcRoof", (-1.5, -.45, 1.5, 1.5), -.45, 72, 255),
        ("glass1", "IfcRoof", (-1.45, -.2, -.20, .32), .40, 190, 250),
        ("glass2", "IfcRoof", (-1.45, -.2, -.20, .32), .70, 190, 250),
    )
    meshes, elements = [], []
    for mesh_id, (name, kind, bounds, z, gray, alpha) in enumerate(parts, start=1):
        meshes.append(panel(mesh_id, bounds, z))
        elements.append(dict(mesh_id=mesh_id, guid=name, type=kind, color=dict(r=gray, g=gray, b=gray, a=alpha)))
    path.write_text(json.dumps(dict(schema_version="1.1.0", meshes=meshes, elements=elements), indent=2) + "\n",
                    encoding="utf-8")


def settings(*, enabled=True, elevation=GROUND, depth=False, color=(1, 0, 0), opacity=1, width=5):
    return {"enabled": enabled, "elevation": elevation, "depthTest": depth,
            "color": list(color), "opacity": opacity, "lineWidth": width}


def ssr_glass_style(mode):
    return settings(enabled=mode != "off", elevation=SOURCE, depth=mode != "presentation",
                    color=LIT_OCCLUSION_COLOR, width=3)


def depth_transparency_cases(mode, dense):
    if dense and mode != "linear-depth-transparency":
        return DENSE_DEPTH_TRANSPARENCY_CASES
    return DEPTH_TRANSPARENCY_RUNS[mode]


def sequence_plan(mode, comparison, *, dense=False, replacement=None, drawing_output=None):
    if mode == "visibility-filter":
        events = []
        technique = "deferred-raster"
        for frame, next_technique, label, elevation, hidden, enabled, storey_id in VISIBILITY_FILTER_CASES:
            event = {"frame": frame - 1, "bimHiddenObject": hidden, "bimStoreyIdFilter": storey_id,
                     "bimFloorPlan": settings(enabled=enabled, elevation=elevation, color=(0, 0, 1))}
            if next_technique != technique:
                event["technique"] = next_technique
            if drawing_output is not None and label in VISIBILITY_SVG_LINES:
                event["bimDrawingExport"] = {"path": str(drawing_output / f"{next_technique}-{label}.svg"),
                                              "mode": "plan", "paperWidthMm": 200, "paperHeightMm": 100,
                                              "modelUnitsPerPaperMm": .05}
            events.append(event)
            technique = next_technique
        return [case[0] for case in VISIBILITY_FILTER_CASES], events
    if mode in TERRAIN_PLAN_MODES:
        events = []
        technique = TERRAIN_PLAN_CASES[0][1]
        for frame, next_technique, elevation in TERRAIN_PLAN_CASES:
            event = {"frame": frame - 1, "bimFloorPlan":
                     settings(enabled=elevation is not None, elevation=elevation or GROUND, color=(0, 0, 1))}
            if next_technique != technique:
                event["technique"] = next_technique
            events.append(event)
            technique = next_technique
        return [case[0] for case in TERRAIN_PLAN_CASES], events
    if mode in SSR_FLOOR_PLAN_MODES:
        cases = SSR_MSAA_DIAGNOSTIC_CASES if mode in SSR_MSAA_DIAGNOSTIC_MODES else SSR_GLASS_CASES
        events = []
        last_technique, last_style = cases[0][1], None
        for frame, technique, style in cases:
            event = {"frame": frame if frame in SSR_MSAA_SWITCH_FRAMES else frame - 5}
            if technique != last_technique:
                event["technique"] = technique
            if style != last_style:
                event["bimFloorPlan"] = ssr_glass_style(style)
            if len(event) > 1:
                events.append(event)
            last_technique, last_style = technique, style
        return [case[0] for case in cases], events
    if mode == "gui-reload":
        require(replacement is not None, "The GUI reload requires a replacement BIM fixture")
        style = settings(elevation=SOURCE, color=(0, 0, 1), width=3)
        off = {**style, "enabled": False}
        return [case[0] for case in GUI_RELOAD_CASES], [
            {"frame": 1, "bimFloorPlan": off},
            {"frame": 3, "bimFloorPlan": style},
            {"frame": GUI_RELOAD_FRAME, "guiReload": str(replacement), "guiWaitForLoad": True, "bimFloorPlan": off},
            {"frame": 9, "bimFloorPlan": style},
            {"frame": 13, "bimFloorPlan": off},
            {"frame": 17, "bimFloorPlan": style},
            {"frame": 21, "technique": "deferred-raster"},
            {"frame": 25, "technique": "forward-raster"},
        ]
    if mode in SHADOW_PLAN_MODES:
        style = settings(elevation=SOURCE, color=SHADOW_PLAN_COLOR)
        return [case[0] for case in SHADOW_PLAN_CASES], [
            {"frame": 1, "orthographic": True, "bimFloorPlan": {**style, "enabled": False}},
            {"frame": 2, "lightAdd": {"type": "point"}},
            {"frame": 7, "bimFloorPlan": style},
            {"frame": 11, "technique": "forward-raster"},
            {"frame": 15, "bimFloorPlan": {**style, "enabled": False}},
            {"frame": 19, "bimFloorPlan": style},
            {"frame": 23, "technique": "deferred-raster"},
        ]
    if mode in DEPTH_TRANSPARENCY_RUNS or mode in OIT_DIAGNOSTIC_MODES:
        cases = DEPTH_TRANSPARENCY_CASES if mode in OIT_DIAGNOSTIC_MODES else depth_transparency_cases(mode, dense)
        events = [{"frame": 2, "orthographic": True}]
        last_technique = cases[0][2]
        for frame, stage, technique in cases:
            event = {"frame": frame - 1}
            if stage != "retained-depth":
                event["bimFloorPlan"] = settings(enabled=stage != "off", depth=stage != "no-depth",
                                                 color=LIT_OCCLUSION_COLOR)
            if technique != last_technique:
                event["technique"] = technique
            events.append(event)
            last_technique = technique
        return [frame for frame, _, _ in cases], events
    if mode == "lit-occlusion":
        events = [{"frame": 2, "orthographic": True}]
        last_technique, last_style = "deferred-raster", None
        for frame, label, technique, enabled, depth in LIT_OCCLUSION_CASES:
            style = settings(enabled=enabled, elevation=SOURCE, depth=depth, color=LIT_OCCLUSION_COLOR)
            event = {"frame": frame - 1}
            if technique != last_technique:
                event["technique"] = technique
            if style != last_style:
                event["bimFloorPlan"] = style
            if label == "deferred-exposure":
                event["exposure"] = .25
            elif label == "deferred-off-again":
                event["exposure"] = 1
            events.append(event)
            last_technique, last_style = technique, style
        return [case[0] for case in LIT_OCCLUSION_CASES], events
    if mode == "linear-occlusion":
        style = settings(elevation=SOURCE, color=LIT_OCCLUSION_COLOR)
        return [4, 8, 12, 16], [
            {"frame": 1, "bimFloorPlan": {**style, "enabled": False}},
            {"frame": 2, "orthographic": True},
            {"frame": 7, "bimFloorPlan": style},
            {"frame": 11, "technique": comparison},
            {"frame": 15, "bimFloorPlan": {**style, "enabled": False}},
        ]
    if mode == "overview-transparency":
        style = settings(elevation=SOURCE, color=(1, 0, 1))
        return [case[0] for case in OVERVIEW_CASES], [
            {"frame": 1, "bimFloorPlan": {**style, "enabled": False}},
            {"frame": 2, "orthographic": True},
            {"frame": 7, "bimFloorPlan": style},
            {"frame": 11, "technique": comparison},
            {"frame": 15, "bimFloorPlan": {**style, "enabled": False}},
            {"frame": 19, "bimFloorPlan": style},
        ]
    if mode == "storey-filter":
        events = []
        technique, storey, style = "deferred-raster", None, None
        for frame, _, next_technique, next_storey, elevation, enabled in STOREY_CASES:
            next_style = settings(elevation=elevation, enabled=enabled, color=(0, 0, 1))
            event = {"frame": frame - 1}
            if next_technique != technique:
                event["technique"] = next_technique
            if next_storey != storey:
                event["bimStoreyFilter"] = next_storey
            if next_style != style:
                event["bimFloorPlan"] = next_style
            events.append(event)
            technique, storey, style = next_technique, next_storey, next_style
        return [case[0] for case in STOREY_CASES], events
    if mode == "styled":
        events = [
            (4, settings(enabled=False)),
            (5, settings()),
            (6, settings(elevation="source-elevation", color=(0, 0, 1))),
            (7, settings(opacity=.25)),
            (8, settings(width=1)),
            (9, settings(depth=True)),
            (10, settings(enabled=False)),
        ]
        return list(FRAMES.values()), [{"frame": frame, "bimFloorPlan": style} for frame, style in events]
    if mode == "linear":
        events = [
            (1, settings(enabled=False)), (2, settings()),
            (3, settings(elevation="source-elevation", color=(0, 0, 1))),
            (4, settings(depth=True, opacity=.25, width=1)), (5, settings(enabled=False)),
        ]
        return [1, 2, 3, 4, 5], [{"frame": frame, "bimFloorPlan": style} for frame, style in events]
    if mode == "linear-control":
        return [1, 2, 3, 4, 5], []
    if mode == "switch":
        return [4, 8, 12], [
            {"frame": 1, "bimFloorPlan": settings(elevation="source-elevation", color=(0, 0, 1))},
            {"frame": 5, "technique": comparison},
            {"frame": 9, "technique": "deferred-raster"},
        ]
    if mode == "depth-view":
        return [4, 8, 12, 16], [
            {"frame": 1, "bimFloorPlan": settings(enabled=False)},
            {"frame": 5, "bimFloorPlan": settings(elevation="source-elevation")},
            {"frame": 9, "technique": comparison},
            {"frame": 13, "bimFloorPlan": settings(enabled=False)},
        ]
    raise ValueError(mode)


def read_capture(image, frame, technique, *, extent=(WIDTH, HEIGHT)):
    import cv2
    import numpy as np
    from PIL import Image

    metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
    state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
    width, height = extent
    require((metadata["width"], metadata["height"], metadata["includesUi"]) == (width, height, False), metadata)
    require(state["technique"] == technique and state["validationEnabled"], state.get("technique"))
    if image.suffix == ".exr":
        source = "path-trace-mean" if technique == "path-tracing" else "raster-scene-composite"
        require(metadata["source"] == source and metadata["colorSpace"] == "linear-sRGB"
                and not metadata["exposureApplied"] and not metadata["toneMappingApplied"], metadata)
        bgr = cv2.imdecode(np.frombuffer(image.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
        require(bgr is not None and bgr.shape == (height, width, 3) and bgr.dtype == np.float32
                and np.isfinite(bgr).all(), f"Invalid raw scene-linear capture {image}")
        pixels = bgr[:, :, ::-1]
    else:
        require(metadata["source"] == "viewport", metadata)
        with Image.open(image) as png:
            require(png.format == "PNG" and png.size == extent, image)
            pixels = np.asarray(png.convert("RGB"))
    return {"frame": frame, "image": str(image), "state": state, "pixels": pixels,
            "metadata": metadata, "decodedSha256": hashlib.sha256(pixels.tobytes()).hexdigest()}


def check_floor_plan_recording(sample, route, *, multisample_oit=False):
    state, metadata = sample["state"], sample["metadata"]
    require(metadata["bim"] == state["bim"], "Image sidecar and CLI BIM telemetry disagree")
    overlay = state["bim"]["floorPlan"]
    pipeline = {"none": None, "oit": "bim-floor-plan-oit-msaa" if multisample_oit else "bim-floor-plan-oit",
                "scene-color": f"bim-floor-plan-{'depth' if overlay['depthTest'] else 'no-depth'}",
                "presentation": f"bim-floor-plan-display-{'depth' if overlay['depthTest'] else 'no-depth'}"}[route]
    require("recordedRoute" in overlay and "recordedPipeline" in overlay,
            f"Missing submitted floor-plan recording telemetry: {sample['image']}, {overlay}")
    require(overlay["recordedRoute"] == route and overlay["recordedPipeline"] == pipeline,
            f"Expected recorded floor-plan route {route}/{pipeline}: {sample['image']}, {overlay}")


def check_floor_plan_telemetry(sample, style, *, storey=None, has_lines=True, recorded_route=None,
                               multisample_oit=False, require_legacy_fallback=True):
    state, metadata = sample["state"], sample["metadata"]
    bim = state["bim"]
    require(metadata["bim"] == bim, "Image sidecar and CLI BIM telemetry disagree")
    require(bim["modelFormat"] == "bim" and bim["revision"] == state["build"]["revision"]
            and bim["technique"] == state["technique"], bim)
    overlay = bim["floorPlan"]
    if style is None:
        style = settings(enabled=False, color=(.02, .02, .02), opacity=.85, width=1)
    # Scene-linear EXR is available only in Lit and omits the display mode field.
    view_mode = metadata.get("displayMode", 0)
    if state["technique"] == "path-tracing" or (view_mode == 0 and not style["depthTest"]):
        route = "presentation-overlay"
    elif view_mode == 8:
        route = "overview"
    elif view_mode == 4:
        route = "excluded-by-display-mode"
    elif view_mode == 11:
        route = "diagnostic-grayscale"
    else:
        route = "scene-color"
    require(overlay["viewportRoute"] == route, overlay)
    image_route = "excluded-from-scene-linear" if Path(sample["image"]).suffix == ".exr" else route
    require(metadata["bimFloorPlanImageRoute"] == image_route, metadata)
    require(overlay["requested"] == style["enabled"] and overlay["enabled"] == (style["enabled"] and has_lines),
            overlay)
    if storey is not None:
        require(overlay["storeyFilter"] == storey, overlay)
    for key in ("elevation", "depthTest", "lineWidth"):
        require(overlay[key] == style[key], overlay)
    require(math.isclose(overlay["opacity"], style["opacity"], abs_tol=1e-6)
            and all(math.isclose(actual, expected, abs_tol=1e-6)
                    for actual, expected in zip(overlay["color"], style["color"], strict=True)), overlay)
    overview_overlay = route == "overview" and not style["depthTest"]
    width = style["lineWidth"] if state["wideLinesSupported"] else 1
    if overview_overlay:
        require(1 <= overlay["rasterLineWidth"] <= width, overlay)
    else:
        require(overlay["rasterLineWidth"] == width, overlay)
    projected, source = overlay["projectedGroundDrawCount"], overlay["sourceElevationDrawCount"]
    require((projected > 0 and source > 0) if has_lines else projected == source == 0, overlay)
    require(overlay["drawCount"] == (source if style["elevation"] == "source-elevation" else projected), overlay)
    pipeline = "bim-floor-plan-display" if route == "presentation-overlay" or overview_overlay else "bim-floor-plan"
    require(overlay["pipelineReady"] and overlay["pipeline"] ==
            f"{pipeline}-{'depth' if style['depthTest'] else 'no-depth'}", overlay)
    if not overlay["enabled"] or image_route == "excluded-from-scene-linear":
        recorded_route = "none"
    elif recorded_route is None:
        # The Depth diagnostic hides the ink in post-process after the legacy
        # scene-color draw has already been submitted.
        if route == "excluded-by-display-mode" and view_mode != 4:
            recorded_route = "none"
        else:
            recorded_route = "presentation" if route == "presentation-overlay" or overview_overlay else "scene-color"
    if require_legacy_fallback and recorded_route == "scene-color" and style["depthTest"] and view_mode in (0, 8):
        active = {entry["name"] for entry in state["passes"] if entry["active"]}
        require(not {"OitClear", "OitResolve"} <= active,
                f"Legacy floor-plan fallback unexpectedly has eligible transparent work: {sample['image']}")
    check_floor_plan_recording(sample, recorded_route, multisample_oit=multisample_oit)


def record(renderer, model, output, technique, mode, report, *, comparison, generate_only, check_telemetry,
           dense=False, replacement=None, msaa_samples=1, primary_model=None):
    frames, events = sequence_plan(mode, comparison, dense=dense, replacement=replacement, drawing_output=output)
    name = f"{technique}-{mode}"
    sequence = output / f"{name}.sequence.json"
    sequence_data = {"schemaVersion": 1, "frames": frames[-1], "sampleFrames": frames, "events": events}
    gui_reload = mode == "gui-reload"
    if gui_reload:
        # Model replacement auto-frames the new scene. Restore the same witness camera after the GUI load.
        sequence_data["camera"] = [{"frame": frame, "position": POSITION, "target": TARGET}
                                   for frame in (1, frames[-1])]
    sequence.write_text(json.dumps(sequence_data, indent=2) + "\n", encoding="utf-8")
    extension = "exr" if mode.startswith("linear") else "png"
    screenshot = output / f"{name}.{extension}"
    depth_roofs = mode in DEPTH_TRANSPARENCY_RUNS or mode in OIT_DIAGNOSTIC_MODES
    roof_fixture = (mode in ("overview-transparency", "lit-occlusion", "linear-occlusion")
                    or mode in SSR_FLOOR_PLAN_MODES or depth_roofs or mode in SHADOW_PLAN_MODES)
    display_modes = {"depth-view": "depth", "overview-transparency": "overview",
                     "overview-depth-transparency": "overview", "shadow-cascades": "shadow-cascades"}
    display_mode = mode if mode in OIT_DIAGNOSTIC_MODES else display_modes.get(mode, "lit")
    width, height = OVERVIEW_EXTENT if roof_fixture else (WIDTH, HEIGHT)
    position, target = ((0, 1.675, 8), (0, 1.675, 0)) if roof_fixture else (POSITION, TARGET)
    if depth_roofs or mode in SHADOW_PLAN_MODES:
        position, target = (0, .45, 8), (0, .45, 0)
    temporal = ["--taa", "--taa-history-weight", ".98"] if mode == "lit-occlusion" else ["--no-taa"]
    ui = [] if gui_reload else ["--no-ui"]
    lighting = [] if gui_reload else ["--environment-intensity", "0", "--directional-intensity", "2",
                                      "--directional-direction", "-.3", "-.2", "-1", "--bounce-intensity", "0"]
    models = ["--model", str(primary_model or model), "--import-scale", "1"]
    if primary_model is not None:
        models.extend(["--bim-model", str(model), "--bim-import-scale", "1"])
    command = [str(renderer), *models, "--hidden", *ui, "--validation",
               "--width", str(width), "--height", str(height), "--msaa", str(msaa_samples), *temporal, "--no-bloom",
               "--render-technique", technique, "--display-mode", display_mode, "--exposure", "1",
               "--camera-position", *map(str, position), "--camera-target", *map(str, target), "--camera-fov", str(FOV),
               "--sky", "plain", "--sky-horizon", "0", "0", "0", *lighting,
               "--path-spp", "4", "--path-samples", "13", "--path-bounces", "1", "--path-seed", "23",
               "--fixed-dt", ".016666667", "--screenshot-viewport", "--capture-sequence", str(sequence),
               "--screenshot", str(screenshot)]
    if roof_fixture or gui_reload:
        command.extend(["--no-ddgi", "--no-ray-query", "--tone-map", "neutral"])
    if mode in SSR_FLOOR_PLAN_MODES:
        command.extend(["--screen-reflections", SSR_FLOOR_PLAN_MODES[mode], "--no-screen-reflections-history"])
    log = screenshot.with_suffix(".log")
    row = {"technique": technique, "mode": mode, "command": command, "log": str(log), "captures": []}
    report["runs"].append(row)
    if generate_only:
        return []
    with log.open("w", encoding="utf-8") as stream:
        result = subprocess.run(command, cwd=renderer.parent, env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output)),
                                stdout=stream, stderr=subprocess.STDOUT, timeout=150,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    row["exitCode"] = result.returncode
    text = log.read_text(encoding="utf-8", errors="replace")
    require(result.returncode == 0 and not validation_log_error(text), f"Vulkan capture failed: {log}")
    if os.environ.get("VK_LOADER_DEBUG") == "layer":
        require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in text, f"Validation layer was not loaded: {log}")
    samples = []
    for frame in frames:
        image = screenshot if frame == frames[-1] else output / f"{name}.frame-{frame:04}.{extension}"
        active_technique = next((event["technique"] for event in reversed(events)
                                 if event["frame"] <= frame and "technique" in event), technique)
        sample = read_capture(image, frame, active_technique, extent=(width, height))
        state = sample["state"]
        expected_model = replacement if gui_reload and frame > GUI_RELOAD_FRAME else model
        require(Path(state["scene"]["auxiliary"]).resolve() == expected_model,
                f"The authored BIM fixture was not loaded at frame {frame}: expected {expected_model}")
        if primary_model is not None:
            require(Path(state["scene"]["primary"]).resolve() == primary_model,
                    f"The transmitting glTF fixture was not loaded at frame {frame}: expected {primary_model}")
        if check_telemetry:
            style = next((event["bimFloorPlan"] for event in reversed(events)
                          if event["frame"] <= frame and "bimFloorPlan" in event), None)
            check_floor_plan_telemetry(sample, style)
        row["captures"].append({key: sample[key] for key in ("frame", "image", "metadata", "decodedSha256")}
                               | {"technique": state["technique"], "referencePath": state.get("referencePath"),
                                  "revision": state["build"]["revision"]})
        samples.append(sample)
    return samples


def analytic_line_row(y):
    view_angle = math.atan2(POSITION[1] - TARGET[1], POSITION[2])
    dy, dz = y - POSITION[1], -POSITION[2]
    camera_y = math.cos(view_angle) * dy - math.sin(view_angle) * dz
    distance = -math.sin(view_angle) * dy - math.cos(view_angle) * dz
    return HEIGHT * (1 - camera_y / (distance * math.tan(math.radians(FOV) / 2))) / 2


def line_mask(pixels, *, channel=0):
    import numpy as np

    rgb = pixels.astype(np.int16)
    return (rgb[:, :, channel] > 60) & (rgb[:, :, channel] > np.max(np.delete(rgb, channel, axis=2), axis=2) + 25)


def check_band(mask, y):
    import numpy as np

    rows, cols = np.where(mask)
    require(len(cols) > 100 and abs(float(np.median(rows)) - analytic_line_row(y)) <= 2,
            f"Expected a line at projected world height {y}, observed {len(cols)} pixels")
    return len(cols), [int(cols.min()), int(rows.min()), int(cols.max()), int(rows.max())]


def fixed_camera(samples):
    first = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require(all(s["state"]["camera"]["unjitteredViewProjColumns"] == first for s in samples),
            "The fixed camera changed while exercising floor-plan settings")


def check_gui_reload(samples):
    import numpy as np

    first = samples[0]["state"]
    first_reload = first["geometryStreaming"]["reload"]
    expected_projection = np.asarray(first["camera"]["unjitteredViewProjColumns"])[:, (0, 1, 3)]
    masks, receipts = {}, {}
    for sample, (frame, label, technique, enabled) in zip(samples, GUI_RELOAD_CASES, strict=True):
        state, metadata = sample["state"], sample["metadata"]
        replaced = frame > GUI_RELOAD_FRAME
        require(sample["frame"] == frame and state["technique"] == technique
                and metadata["displayMode"] == 0 and state["build"] == metadata["build"] == first["build"],
                f"{label}: unexpected capture frame, technique, display mode, or revision")
        reload = state["geometryStreaming"]["reload"]
        expected_loads = 1 if replaced else 0
        require(reload["requestId"] == first_reload["requestId"] + expected_loads
                and reload["publications"] == first_reload["publications"] + expected_loads
                and reload["state"] == "idle", f"{label}: GUI load {reload}")
        camera = state["camera"]
        np.testing.assert_allclose(camera["position"], POSITION, atol=1e-5, rtol=0, err_msg=label)
        # A reframe may change near/far mapping. Require the same on-screen projection.
        columns = np.asarray(camera["unjitteredViewProjColumns"])
        np.testing.assert_allclose(columns[:, (0, 1, 3)], expected_projection, atol=1e-6, rtol=0, err_msg=label)
        require(abs(columns[2, 3]) > .5, f"{label}: expected perspective")

        mask = masks[label] = line_mask(sample["pixels"], channel=2)
        count, bounds = int(mask.sum()), None
        if enabled:
            visible_height, absent_height = GUI_RELOAD_HEIGHTS[::-1] if replaced else GUI_RELOAD_HEIGHTS
            _, bounds = check_band(mask, visible_height)
            other_row = round(analytic_line_row(absent_height))
            require(not np.any(mask[other_row - 4:other_row + 5]), f"{label}: ink at the other model's height")
        else:
            require(count == 0, f"{label}: disabling the plan left {count} blue pixels")
        receipts[label] = {"model": state["scene"]["auxiliary"], "guiRequestId": reload["requestId"],
                           "publications": reload["publications"], "pixels": count, "bounds": bounds}

    for label in ("replacement-reenabled", "retained-deferred", "retained-forward"):
        np.testing.assert_array_equal(masks[label], masks["replacement-on"], err_msg=f"{label}: replacement mask changed")
    require(not np.any(masks["original-on"] & masks["replacement-on"]), "The original and replacement masks overlap")
    return receipts


def run_gui_reload(renderer, model, output, report, *, generate_only):
    replacement = output / "replacement.bim"
    height = GUI_RELOAD_HEIGHTS[1]
    fixture(replacement, wall_y=(height, height + .9), wall_guid="replacement-wall")
    samples = record(renderer, model, output, "forward-raster", "gui-reload", report,
                     comparison="forward-raster", generate_only=generate_only, check_telemetry=True,
                     replacement=replacement)
    if not generate_only:
        report["checks"]["guiReload"] = check_gui_reload(samples)


def overview_panel_slice(left, top, right, bottom):
    width, height = OVERVIEW_EXTENT
    return slice(round(top * height), round(bottom * height)), slice(round(left * width), round(right * width))


def check_storey_filter(samples):
    import numpy as np

    fixed_camera(samples)
    counts = {}
    masks = {}
    for sample, (frame, label, technique, storey, elevation, enabled) in zip(samples, STOREY_CASES, strict=True):
        has_lines = not storey or any(storey == key for key, _, _ in STOREY_PANELS)
        check_floor_plan_telemetry(sample, settings(elevation=elevation, enabled=enabled, color=(0, 0, 1)),
                                   storey=storey, has_lines=has_lines)
        require(sample["frame"] == frame and sample["state"]["technique"] == technique, label)
        mask = line_mask(sample["pixels"], channel=2)
        masks[label] = mask
        counts[label] = {}
        for lane, (key, bounds, _) in zip(np.array_split(mask, 3, axis=1), STOREY_PANELS, strict=True):
            visible = enabled and (not storey or storey == key)
            rows, _ = np.where(lane)
            if visible:
                height = bounds[1] if elevation == SOURCE else 0
                require(len(rows) > 20 and abs(float(np.median(rows)) - analytic_line_row(height)) <= 2,
                        f"{label}: expected {key or 'unassigned'} linework at height {height}, observed {len(rows)} pixels")
            else:
                require(not len(rows), f"{label}: {key or 'unassigned'} leaked {len(rows)} pixels")
            counts[label][key or "unassigned"] = len(rows)
    for before, after in (("ground", "live-forward-ground"), ("upper-projected", "overlay-on"),
                          ("all-source", "back-to-deferred")):
        np.testing.assert_array_equal(masks[before], masks[after], err_msg=f"{before} vs. {after}")
    return counts


def check_terrain_plan(samples, *, edge_control):
    import numpy as np

    fixed_camera(samples)
    evidence = {}
    for sample, (frame, technique, elevation) in zip(samples, TERRAIN_PLAN_CASES, strict=True):
        require(sample["frame"] == frame and sample["state"]["technique"] == technique, sample["image"])
        pixels = sample["pixels"]
        blue_lanes = np.array_split(line_mask(pixels, channel=2), 3, axis=1)
        green_lanes = np.array_split(line_mask(pixels, channel=1), 3, axis=1)
        counts = evidence.setdefault(technique, {}).setdefault(elevation or "off", {})
        for (kind, bounds), blue, green in zip(TERRAIN_PLAN_PANELS, blue_lanes, green_lanes, strict=True):
            rows, _ = np.where(blue)
            if elevation is not None and (kind == "IfcWall" or edge_control):
                expected_row = analytic_line_row(bounds[1] if elevation == SOURCE else 0)
                require(len(rows) > 20 and abs(float(np.median(rows)) - expected_row) <= 4,
                        f"{sample['image']}: expected {kind} control edges at row {expected_row:.1f}, got {len(rows)}")
            else:
                require(not len(rows), f"{sample['image']}: {kind} contributed {len(rows)} floor-plan pixels")
            counts[kind] = {"planPixels": len(rows)}
            if elevation is None and kind != "IfcWall":
                terrain_pixels = int(np.count_nonzero(green))
                require(terrain_pixels > 50, f"{sample['image']}: expected the {kind} surface to remain visible")
                counts[kind]["surfacePixels"] = terrain_pixels
    return evidence


def run_terrain_exclusion(renderer, model, output, report, *, generate_only):
    control = output / "terrain-floor-plan-edge-control.bim"
    checks = report["checks"].setdefault("terrainFloorPlan", {})
    for path, mode in zip((model, control), TERRAIN_PLAN_MODES, strict=True):
        edge_control = path == control
        terrain_plan_fixture(path, edge_control=edge_control)
        samples = record(renderer, path, output, "deferred-raster", mode, report, comparison="forward-raster",
                         generate_only=generate_only, check_telemetry=True)
        if not generate_only:
            checks[mode] = check_terrain_plan(samples, edge_control=edge_control)


def check_visibility_filter(samples, evidence, output):
    import numpy as np

    fixed_camera(samples)
    captures = {}
    for sample, (frame, technique, label, elevation, _, enabled, storey_id) in zip(samples, VISIBILITY_FILTER_CASES, strict=True):
        require(sample["frame"] == frame and sample["state"]["technique"] == technique, sample["image"])
        check_floor_plan_telemetry(sample, settings(enabled=enabled, elevation=elevation, color=(0, 0, 1)))
        overlay = sample["state"]["bim"]["floorPlan"]
        require(overlay["storeyFilter"] == "" and overlay["storeyIdFilter"] == storey_id,
                f"The exact authored storey ID was not applied: {sample['image']}: {overlay}")
        captures[technique, label] = sample
    errors = []
    for technique in ("deferred-raster", "forward-raster"):
        counts = evidence.setdefault(technique, {})
        masks = {}
        for label, elevation, hidden, enabled, storey_id in VISIBILITY_FILTER_PHASES:
            mask = line_mask(captures[technique, label]["pixels"], channel=2)
            masks[label] = mask
            left, right = np.array_split(mask, 2, axis=1)
            counts[label] = {"uniquePixels": int(left.sum()), "sharedPixels": int(right.sum())}
            if not enabled:
                require(not mask.any(), f"{technique}/{label}: disabled overlay emitted blue linework")
            else:
                shared_visible = not (storey_id and hidden == 1)
                if shared_visible:
                    require(right.sum() > 40, f"{technique}/{label}: the visible shared owner lost its linework")
                elif right.any():
                    errors.append(f"{technique}/{label}: a co-owner outside the selected storey leaked {int(right.sum())} pixels")
                if hidden == 0:
                    if left.any():
                        errors.append(f"{technique}/{label}: hidden occurrence leaked {int(left.sum())} plan pixels")
                else:
                    require(left.sum() > 40, f"{technique}/{label}: the visible unique owner lost its linework")
                rows, _ = np.where(right if shared_visible else left)
                expected_row = analytic_line_row(1.2 if elevation == SOURCE else 0)
                require(abs(float(np.median(rows)) - expected_row) <= 3,
                        f"{technique}/{label}: visible linework moved away from its authored elevation")
        # Establish separately that the recipe hides the actual occurrence's
        # mesh. A renderer ignoring the visibility request cannot pass this.
        before = captures[technique, "source-all-off"]["pixels"].astype(np.int16)
        hidden = captures[technique, "source-unique-off"]["pixels"].astype(np.int16)
        changed = np.max(np.abs(before - hidden), axis=2) > 5
        counts["meshControl"] = {"uniqueChangedPixels": int(changed[:, :WIDTH // 2].sum()),
                                 "sharedChangedPixels": int(changed[:, WIDTH // 2:].sum())}
        require(counts["meshControl"]["uniqueChangedPixels"] > 100
                and counts["meshControl"]["sharedChangedPixels"] == 0,
                f"{technique}: the hide-selection recipe did not hide only its authored wall: {counts['meshControl']}")
        for elevation in ("source", "ground"):
            original = masks[f"{elevation}-all-on"]
            for label in (f"{elevation}-shared-on", f"{elevation}-restored",
                          f"{elevation}-exact-storey", f"{elevation}-exact-storey-restored"):
                np.testing.assert_array_equal(masks[label], original,
                                              err_msg=f"{technique}/{label}: shared ownership or restored visibility changed")
            np.testing.assert_array_equal(masks[f"{elevation}-unique-on"][:, WIDTH // 2:],
                                          original[:, WIDTH // 2:],
                                          err_msg=f"{technique}: hiding the unique wall changed the unrelated shared edge")
            np.testing.assert_array_equal(masks[f"{elevation}-exact-storey-hidden"][:, :WIDTH // 2],
                                          original[:, :WIDTH // 2],
                                          err_msg=f"{technique}: storey plus hide changed the visible unique edge")
    check_visibility_filter_svgs(output, evidence.setdefault("svg", {}))
    require(not errors, "\n".join(errors))


def check_visibility_filter_svgs(output, evidence):
    import xml.etree.ElementTree as ET
    import numpy as np

    namespace = "{http://www.w3.org/2000/svg}"
    for technique in ("deferred-raster", "forward-raster"):
        for label, expected in VISIBILITY_SVG_LINES.items():
            path = output / f"{technique}-{label}.svg"
            root = ET.parse(path).getroot()
            require(root.tag == namespace + "svg" and root.attrib["width"] == "200.000mm"
                    and root.attrib["height"] == "100.000mm", f"Wrong plan SVG paper size: {path}")
            lines = []
            for line in root.iter(namespace + "line"):
                require(line.attrib["data-layer"] == "floor-plan-source-elevation"
                        and line.attrib["stroke"] == "rgb(0,0,255)", f"Wrong authored plan SVG style: {path}")
                points = tuple(sorted(((float(line.attrib["x1"]), float(line.attrib["y1"])),
                                       (float(line.attrib["x2"]), float(line.attrib["y2"])))))
                lines.append(points)
            require(len(lines) == len(expected), f"{path}: expected visible lines {expected}, got {lines}")
            np.testing.assert_allclose(sorted(lines), expected, atol=.002, rtol=0,
                                       err_msg=f"{path}: a hidden occurrence or excluded co-owner survived SVG export")
            evidence[f"{technique}/{label}"] = {"path": str(path), "lineCount": len(lines),
                                                 "paperLinesMm": sorted(lines),
                                                 "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def check_overview_transparency(samples):
    import numpy as np

    fixed_camera(samples)
    projection = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected a fixed orthographic camera")
    captures = {label: sample for sample, (_, label, technique, _) in zip(samples, OVERVIEW_CASES, strict=True)
                if sample["state"]["technique"] == technique and sample["metadata"]["displayMode"] == 8}
    require(len(captures) == len(OVERVIEW_CASES), "The Overview display mode or renderer changed unexpectedly")
    images = {name: capture["pixels"] for name, capture in captures.items()}
    width, height = OVERVIEW_EXTENT

    # Match the Overview panel interiors in post_process.slang. Exclude the
    # panel borders so the right half reflects only the unobscured scene.
    lit = overview_panel_slice(.026, .046, .334, .264)
    transparency = overview_panel_slice(.026, .506, .334, .724)
    revealage = overview_panel_slice(.346, .506, .654, .724)
    coverage = {}
    for label, baseline in (("deferred-on", "deferred-off"), ("forward-preserved", "forward-off"),
                            ("forward-on", "forward-off")):
        on = images[label][lit].astype(np.int16)
        off = images[baseline][lit].astype(np.int16)
        magenta = (on[:, :, 0] > on[:, :, 1] + 25) & (on[:, :, 2] > on[:, :, 1] + 25)
        changed = np.max(np.abs(on - off), axis=2) > 8
        covered, clear = (int(lane.sum()) for lane in np.array_split(magenta & changed, 2, axis=1))
        require(min(covered, clear) >= 10 and covered >= .4 * clear,
                f"{label}: Overview Lit tile lost visible plan linework under transparent BIM geometry "
                f"(covered={covered}, clear={clear})")
        coverage[label] = {"coveredPixels": covered, "clearPixels": clear}

    diagnostics = {}
    for label, region, threshold in (("transparency", transparency, 32), ("revealage", revealage, 223)):
        control = images["forward-off"][region]
        visible = control.max(axis=2) > threshold
        if label == "revealage":
            visible = ~visible
        covered, clear = (int(lane.sum()) for lane in np.array_split(visible, 2, axis=1))
        require(covered > 100 and covered > 10 * clear,
                f"Forward Overview {label} tile did not report the transparent roofs ({covered}, {clear})")
        for frame in ("forward-preserved", "forward-on"):
            np.testing.assert_array_equal(images[frame][region], control,
                                          err_msg=f"Floor plan changed the Overview {label} tile")
        diagnostics[label] = {"coveredPixels": covered, "clearPixels": clear}

    outside_lit = np.ones((height, width), dtype=bool)
    outside_lit[overview_panel_slice(.02, .04, .342, .272)] = False
    for label, baseline in (("deferred-on", "deferred-off"), ("forward-preserved", "forward-off"),
                            ("forward-on", "forward-off")):
        np.testing.assert_array_equal(images[label][outside_lit], images[baseline][outside_lit],
                                      err_msg=f"{label}: floor plan escaped the Overview Lit tile")
    for _, label, _, enabled in OVERVIEW_CASES:
        check_floor_plan_telemetry(captures[label], settings(enabled=enabled, elevation=SOURCE, color=(1, 0, 1)))
    return {"floorPlan": coverage, "transparencyDiagnostics": diagnostics}


def check_lit_occlusion(samples):
    import numpy as np

    fixed_camera(samples)
    projection = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected a fixed orthographic camera")
    coverage, masks, captures = {}, {}, {}
    for sample, (frame, label, technique, enabled, depth) in zip(samples, LIT_OCCLUSION_CASES, strict=True):
        require(sample["frame"] == frame and sample["state"]["technique"] == technique
                and sample["metadata"]["displayMode"] == 0 and sample["state"]["taa"]["enabled"],
                f"{label}: expected fullscreen Lit with TAA on {technique}")
        rgb = sample["pixels"].astype(np.int16)
        # A low threshold on the neutral-colored scene catches faded temporal ink on off frames.
        magenta_contrast = np.minimum(rgb[:, :, 0] - rgb[:, :, 1], rgb[:, :, 2] - rgb[:, :, 1])
        mask = magenta_contrast > (25 if enabled else 4)
        transparent, opaque, clear = (int(lane.sum()) for lane in np.array_split(mask, 3, axis=1))
        if not enabled:
            require(transparent == opaque == clear == 0,
                    f"{label}: floor-plan pixels persisted after disabling the overlay: {transparent}, {opaque}, {clear}")
        elif depth:
            require(opaque == 0 and clear >= 40,
                    f"{label}: depth testing must hide the covered plan and retain clear lines: {opaque}, {clear}")
        else:
            require(min(transparent, opaque, clear) >= 40,
                    f"{label}: depth-disabled plan lost Lit linework: transparent={transparent}, opaque={opaque}, clear={clear}")
        coverage[label] = {"transparentRoofPixels": transparent, "opaqueRoofPixels": opaque, "clearPixels": clear}
        masks[label] = mask
        captures[label] = sample
        check_floor_plan_telemetry(sample, settings(enabled=enabled, elevation=SOURCE, depth=depth,
                                                   color=LIT_OCCLUSION_COLOR),
                                   recorded_route="oit" if depth else None)

    require(any(any(sample["state"]["camera"]["jitterUv"]) for sample in samples),
            "The TAA case never applied projection jitter")
    for labels in (("deferred-off", "deferred-on", "deferred-exposure", "deferred-off-again"),
                   ("forward-preserved", "forward-off")):
        epochs = [captures[label]["state"]["taa"]["epoch"] for label in labels]
        require(len(set(epochs)) == 1, f"Floor-plan visibility or exposure changed the TAA epoch: {labels} {epochs}")

    normal, dim = captures["deferred-on"], captures["deferred-exposure"]
    require(normal["metadata"]["manualExposure"] == 1 and dim["metadata"]["manualExposure"] == .25,
            "The exposure sequence did not apply 1.0 and 0.25")
    ink = masks["deferred-on"]
    np.testing.assert_array_equal(ink, masks["deferred-exposure"], err_msg="Exposure or TAA moved the plan")
    np.testing.assert_array_equal(normal["pixels"][ink], dim["pixels"][ink], err_msg="Exposure changed plan ink")
    background_delta = np.abs(normal["pixels"][~ink].astype(np.int16) - dim["pixels"][~ink]).max(axis=1)
    changed_background = int((background_delta > 16).sum())
    require(changed_background >= 100, "Exposure did not visibly change the scene around the plan")
    for label in ("deferred-restored", "forward-preserved", "forward-restored", "deferred-return"):
        np.testing.assert_array_equal(ink, masks[label], err_msg=f"{label}: depth-disabled plan moved after toggling or switching")
    return {"floorPlan": coverage, "exposureChangedBackgroundPixels": changed_background,
            "exposureChangedLinePixels": 0, "taaEpochPreservedOnToggle": True}


def check_ssr_glass(samples, evidence):
    fixed_camera(samples)
    required = {"ScreenReflections", "SceneRefractionSnapshot", "BimReflectionDisplayOverlays", "OitClear", "OitResolve"}
    contrast = {}
    for sample, (frame, technique, mode) in zip(samples, SSR_GLASS_CASES, strict=True):
        state = sample["state"]
        label = f"{technique}/{mode}"
        require(sample["frame"] == frame and state["technique"] == technique and sample["metadata"]["displayMode"] == 0
                and state["msaaSamples"] == 4 and not state["taa"]["enabled"], f"{label}: expected fixed 4× Lit raster")
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state["screenReflections"]
        require(required <= passes and reflection["active"] and reflection["recordedSamples"] == 4
                and not state["oit"]["overflowed"],
                f"{label}: missing {required - passes}, reflections={reflection}, OIT={state['oit']}")
        check_floor_plan_telemetry(sample, ssr_glass_style(mode),
                                   recorded_route="oit" if mode == "depth" else None, multisample_oit=True)
        contrast[technique, mode] = magenta_contrast(sample["pixels"])
    evidence["requiredActivePasses"] = sorted(required)
    check_ssr_floor_plan_visibility(contrast, evidence)


def magenta_contrast(pixels):
    import numpy as np

    red, green, blue = pixels.astype(np.int16).transpose(2, 0, 1)
    return np.minimum(red, blue) - green


def check_ssr_floor_plan_visibility(contrast, evidence):
    import numpy as np

    # The perspective fixture puts all three walls near the screen center.
    # Use the empty spaces between them to isolate covered and exposed lines.
    split = (OVERVIEW_EXTENT[0] // 2 - 25, OVERVIEW_EXTENT[0] // 2 + 25)
    regions = ("behindGlass", "behindOpaqueRoof", "exposed")
    masks = {}
    evidence["visibleFloorPlanPixels"] = {}
    for technique in ("deferred-raster", "forward-raster"):
        off = contrast[technique, "off"]
        depth, presentation = (contrast[technique, mode] - off > 14 for mode in ("depth", "presentation"))
        masks[technique] = {"depth": depth, "presentation": presentation}
        depth_counts, presentation_counts = (
            {name: int(zone.sum()) for name, zone in zip(regions, np.split(mask, split, axis=1), strict=True)}
            for mask in (depth, presentation))
        evidence["visibleFloorPlanPixels"][technique] = {"depth": depth_counts, "presentation": presentation_counts}
        require(min(presentation_counts.values()) >= 25 and depth_counts["exposed"] >= 25,
                f"{technique}: expected visible plan in all presentation regions and in the exposed depth region; "
                f"depth={depth_counts}, presentation={presentation_counts}")
        for covered in regions[:2]:
            require(depth_counts[covered] <= max(5, .15 * presentation_counts[covered]),
                    f"{technique}: depth-tested plan is visible through {covered}")

    agreement = evidence["crossEngineMaskAgreement"] = {}
    for mode in ("depth", "presentation"):
        a = masks["deferred-raster"][mode]
        b = masks["forward-raster"][mode]
        agreement[mode] = float(np.count_nonzero(a & b) / np.count_nonzero(a | b))
        require(agreement[mode] >= .8, f"{mode}: Forward and Deferred floor-plan masks disagree: {agreement[mode]}")


def check_ssr_diagnostic(samples, evidence, *, reflection_mode, linear, multisample=False):
    import numpy as np

    fixed_camera(samples)
    cases = SSR_MSAA_DIAGNOSTIC_CASES if multisample else SSR_GLASS_CASES
    expected_samples = 4 if multisample else 1
    images = {}
    submitted = evidence["submittedFloorPlanRoutes"] = {}
    for sample, (frame, technique, style) in zip(samples, cases, strict=True):
        state = sample["state"]
        label = f"{technique}/{style}" if not multisample else f"{technique}/{style}/frame-{frame}"
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        reflection = state["screenReflections"]
        require(sample["frame"] == frame and state["technique"] == technique
                and sample["metadata"].get("displayMode", 0) == 0 and state["msaaSamples"] == expected_samples
                and not state["taa"]["enabled"], f"{label}: expected fixed {expected_samples}× Lit raster")
        require("ScreenReflections" in passes and "SceneRefractionSnapshot" not in passes
                and reflection["active"] and reflection["mode"] == reflection_mode
                and reflection["recordedSamples"] == expected_samples and not state["oit"]["overflowed"],
                f"{label}: expected a {expected_samples}-sample reflection diagnostic: {reflection}")
        route = state["bim"]["floorPlan"]["recordedRoute"]
        submitted[label] = {"route": route, "afterReflections": "BimReflectionDisplayOverlays" in passes}
        if style == "depth" and not linear:
            valid_routes = ("oit",) if multisample else ("scene-color", "oit")
            require(route in valid_routes, f"{label}: the depth-tested plan did not record on {valid_routes}: {route}")
            if route == "oit":
                require({"OitClear", "OitResolve"} <= passes, f"{label}: plan recorded without OIT composition")
        check_floor_plan_telemetry(sample, ssr_glass_style(style), recorded_route=route if style == "depth" else None,
                                   multisample_oit=multisample, require_legacy_fallback=False)
        key = (technique, style)
        if key in images:
            np.testing.assert_array_equal(sample["pixels"], images[key],
                                          err_msg=f"{label}: reflection diagnostic changed across a raster switch")
        else:
            images[key] = sample["pixels"]

    if multisample:
        evidence["firstFramesAfterEngineSwitch"] = list(SSR_MSAA_SWITCH_FRAMES)
    if not linear:
        contrast = {key: magenta_contrast(pixels) for key, pixels in images.items()}
        check_ssr_floor_plan_visibility(contrast, evidence)
        return
    raw_counts = evidence["nonzeroRawPixels"] = {}
    for technique in ("deferred-raster", "forward-raster"):
        off = images[technique, "off"]
        raw_counts[technique] = int(np.count_nonzero(np.any(off != 0, axis=-1)))
        if reflection_mode == SSR_MISS_REASON:  # Miss Reason stores the three reason bits directly in RGB.
            require(raw_counts[technique] > 100 and np.all((off == 0) | (off == 1)),
                    f"{technique}: invalid or empty raw reflection reason image")
        for style in ("depth", "presentation"):
            np.testing.assert_array_equal(off, images[technique, style],
                                          err_msg=f"{technique}/{style}: display floor plan changed the raw diagnostic")
    evidence["rawFramesExact"] = len(samples)


def check_occlusion_linear(samples):
    import numpy as np

    fixed_camera(samples)
    for off, on in (samples[:2], samples[2:][::-1]):
        technique = off["state"]["technique"]
        require(technique == on["state"]["technique"] and float(np.max(off["pixels"])) > .01,
                f"Invalid {technique} scene-linear comparison")
        np.testing.assert_array_equal(off["pixels"], on["pixels"], err_msg=f"{technique}: roof plan entered raw EXR")
    return {"rawFramesExact": len(samples), "coveredFixture": True}


def check_overview_depth_diagnostics(technique, images, *, dense):
    import numpy as np

    diagnostics = {}
    for label, region, threshold in (
            ("transparency", overview_panel_slice(.026, .506, .334, .724), 32),
            ("revealage", overview_panel_slice(.346, .506, .654, .724), 223)):
        baseline = images["off"][region]
        brightness = baseline.max(axis=2)
        roofs = brightness > threshold if label == "transparency" else brightness < threshold
        require(np.count_nonzero(roofs) > 100, f"{technique}: Overview {label} diagnostic lacks transparent roofs")
        for stage in ("depth", "no-depth"):
            np.testing.assert_array_equal(images[stage][region], baseline,
                                          err_msg=f"{technique}/{stage}: floor-plan ink changed Overview {label}")
        diagnostics[label] = {"roofPixels": int(np.count_nonzero(roofs)), "changedPixels": 0}
    if dense:
        # Interior sample of the narrow rear roof stack at the plan line.
        revealage = (1.0 - DENSE_REAR_ALPHA / 255.0) ** DENSE_REAR_LAYERS
        expected = 255.0 * (1.055 * revealage ** (1.0 / 2.4) - .055)
        rear = images["off"][251, 226:247]
        require(np.all(np.abs(rear - expected) < 1.0),
                f"{technique}: expected Revealage of all {DENSE_REAR_LAYERS} rear roofs ({expected:.2f}), "
                f"observed {rear.min()}–{rear.max()}")
        diagnostics["revealage"].update(denseRearExpectedSrgb=expected,
                                        denseRearMin=int(rear.min()), denseRearMax=int(rear.max()))
    return diagnostics


def check_depth_transparency(samples, evidence, *, mode="depth-transparency", dense=False, multisample_oit=False):
    import numpy as np

    fixed_camera(samples)
    projection = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected a fixed orthographic camera")
    overview = mode == "overview-depth-transparency"
    viewport = overview_panel_slice(.026, .046, .334, .264) if overview else np.s_[:, :]
    minimum_ink = 12 if overview else 24

    def color_signal(rgb):
        return np.minimum(rgb[:, :, 0] - rgb[:, :, 1], rgb[:, :, 2] - rgb[:, :, 1])

    by_technique = {}
    for sample, (frame, stage, technique) in zip(samples, depth_transparency_cases(mode, dense), strict=True):
        state = sample["state"]
        require(sample["frame"] == frame and state["technique"] == technique
                and sample["metadata"]["displayMode"] == (8 if overview else 0)
                and not state["taa"]["enabled"], sample["image"])
        if multisample_oit:
            require(state["msaaSamples"] == 4,
                    f"{technique}/{stage}: expected 4x MSAA, got {state['msaaSamples']}")
        require(state["scene"]["auxiliaryObjectCount"] >= 9, state["scene"])
        active_passes = {row["name"] for row in state["passes"] if row["active"]}
        require({"OitClear", "OitResolve"} <= active_passes and not state["oit"]["overflowed"],
                f"{technique}/{stage}: transparent roofs require active OIT without overflow")
        plan = state["bim"]["floorPlan"]
        require(plan["requested"] == plan["enabled"] == (stage != "off")
                and plan["depthTest"] == (stage != "no-depth") and plan["elevation"] == GROUND
                and plan["drawCount"] > 0 and plan["pipelineReady"], plan)
        recorded_route = "none" if stage == "off" else "presentation" if stage == "no-depth" else "oit"
        check_floor_plan_telemetry(sample, settings(enabled=stage != "off", depth=stage != "no-depth",
                                                   color=LIT_OCCLUSION_COLOR), recorded_route=recorded_route,
                                   multisample_oit=multisample_oit)
        by_technique.setdefault(technique, {})[stage] = sample["pixels"].astype(np.int16)

    for technique, images in by_technique.items():
        off = images["off"][viewport]
        depth = images["depth"][viewport]
        source_signal = color_signal(off)
        exposed_ink = color_signal(images["no-depth"][viewport]) - source_signal > 25
        depth_signal = np.maximum(color_signal(depth) - source_signal, 0)
        zones = evidence[technique] = {}
        for index, (label, _, _, _) in enumerate(DEPTH_TRANSPARENCY_ZONES):
            cols = slice(index * off.shape[1] // 4, (index + 1) * off.shape[1] // 4)
            mask = exposed_ink[:, cols]
            require(np.count_nonzero(mask) >= minimum_ink, f"{technique}/{label}: the no-depth control lost its line")
            rows, columns = np.nonzero(mask)
            # The scene-color and presentation draws can differ at a line end.
            # Keep a two-pixel margin around the control while checking leakage.
            expected = np.zeros(mask.shape, dtype=bool)
            expected[max(0, rows.min() - 2):rows.max() + 3,
                     max(0, columns.min() - 2):columns.max() + 3] = True
            if overview:
                # The Lit tile resamples scene color, while the no-depth
                # reference draws at tile resolution. Check each column's
                # peak within the band so a one-pixel shift cannot hide ink.
                signal = np.where(expected, depth_signal[:, cols], 0).max(axis=0)[np.any(mask, axis=0)]
            else:
                signal = depth_signal[:, cols][mask]
            delta = np.abs(depth[:, cols] - off[:, cols]).max(axis=2)
            zones[label] = {"controlPixels": int(np.count_nonzero(mask)),
                            "visibleDepthPixels": int(np.count_nonzero(signal > 8)),
                            "lineSignal": float(signal.mean()),
                            "backgroundLevel": float(off[:, cols][mask].mean()),
                            "maxDepthDelta": int(delta.max()),
                            "changedOutsideLinePixels": int(np.count_nonzero(delta[~expected]))}
        print(f"{technique}/{mode}: depth-tested transparent ordering {zones}", flush=True)

    for technique, zones in evidence.items():
        clear, behind, front, opaque = (zones[label] for label, _, _, _ in DEPTH_TRANSPARENCY_ZONES)
        require(clear["lineSignal"] >= 25 and clear["visibleDepthPixels"] >= minimum_ink,
                f"{technique}: exposed line missing with depth enabled: {zones}")
        require(min(behind["backgroundLevel"], front["backgroundLevel"], opaque["backgroundLevel"])
                > clear["backgroundLevel"] + 5, f"{technique}: missing roof in the line measurement: {zones}")
        require(behind["lineSignal"] >= .80 * clear["lineSignal"],
                f"{technique}: farther transparent surfaces attenuated the line: {zones}")
        require(4 < front["lineSignal"] < .70 * clear["lineSignal"],
                f"{technique}: nearer transparent surfaces must partially attenuate the line: {zones}")
        require(opaque["maxDepthDelta"] == 0, f"{technique}: depth-tested line leaked through the opaque roof: {zones}")
        require(all(zone["changedOutsideLinePixels"] == 0 for zone in zones.values()),
                f"{technique}: depth-tested plan changed pixels outside the line: {zones}")

    if dense:
        forward = by_technique["forward-raster"]
        np.testing.assert_array_equal(forward["retained-depth"], forward["depth"],
                                      err_msg="Forward lost or changed the depth-tested plan on the live switch")
        evidence["liveForwardRetainedDepth"] = {"matchesReenabled": True}

    if overview:
        evidence["diagnostics"] = {technique: check_overview_depth_diagnostics(technique, images, dense=dense)
                                   for technique, images in by_technique.items()}


def check_depth_transparency_linear(samples):
    fixed_camera(samples)
    for sample, (frame, stage, technique) in zip(samples, DEPTH_TRANSPARENCY_RUNS["linear-depth-transparency"], strict=True):
        metadata = sample["metadata"]
        plan = sample["state"]["bim"]["floorPlan"]
        require(sample["frame"] == frame and sample["state"]["technique"] == technique
                and plan["requested"] == (stage == "depth") and plan["depthTest"]
                and metadata["bimFloorPlanImageRoute"] == "excluded-from-scene-linear", metadata)
        check_floor_plan_recording(sample, "none")
    for off, depth in zip(samples[::2], samples[1::2], strict=True):
        technique = off["state"]["technique"]
        require(technique == depth["state"]["technique"] and float(off["pixels"].max()) > .01,
                f"Invalid {technique} depth-transparency EXR control")
        require(off["decodedSha256"] == depth["decodedSha256"],
                f"Depth-tested floor-plan ink entered the {technique} scene-linear image")
    return {"rawFramesExact": len(samples)}


def run_depth_transparency(renderer, model, output, report, *, generate_only, dense=False, multisample_oit=False):
    captures = {}
    modes = ("depth-transparency",) if multisample_oit else DEPTH_TRANSPARENCY_RUNS
    for mode in modes:
        cases = DEPTH_TRANSPARENCY_RUNS[mode]
        captures[mode] = record(renderer, model, output, cases[0][2], mode, report,
                                 comparison="forward-raster", generate_only=generate_only, check_telemetry=False,
                                 dense=dense, msaa_samples=4 if multisample_oit else 1)
    if generate_only:
        return
    checks = report["checks"].setdefault("depthTransparency", {})
    if dense:
        for samples in captures.values():
            for sample in samples:
                state = sample["state"]
                oit = state["oit"]
                require(oit["growCount"] == 0 and not oit["overflowed"]
                        and state["scene"]["auxiliaryObjectCount"] >= DENSE_REAR_LAYERS + 7,
                        f"Dense roof fixture did not fit its original OIT pool: {sample['image']}, {oit}")
        checks["denseRearLayerCount"] = DENSE_REAR_LAYERS
    if "linear-depth-transparency" in captures:
        checks["sceneLinear"] = check_depth_transparency_linear(captures["linear-depth-transparency"])
    for mode, samples in captures.items():
        if mode != "linear-depth-transparency":
            check_depth_transparency(samples, checks.setdefault(mode, {}), mode=mode, dense=dense,
                                     multisample_oit=multisample_oit)
    if multisample_oit:
        checks["msaaSamples"] = 4


def run_oit_diagnostics(renderer, model, output, report, *, generate_only):
    checks = report["checks"].setdefault("oitDiagnostics", {})
    for mode, display_mode in OIT_DIAGNOSTIC_MODES.items():
        samples = record(renderer, model, output, "deferred-raster", mode, report,
                         comparison="forward-raster", generate_only=generate_only, check_telemetry=False,
                         msaa_samples=4)
        if not generate_only:
            check_oit_diagnostics(samples, mode, display_mode, checks.setdefault(mode, {}))


def check_oit_diagnostics(samples, mode, display_mode, evidence):
    import numpy as np

    fixed_camera(samples)
    projection = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected a fixed orthographic camera")
    baselines = {}
    for sample, (_, stage, technique) in zip(samples, DEPTH_TRANSPARENCY_CASES, strict=True):
        state, metadata = sample["state"], sample["metadata"]
        require(state["technique"] == technique and metadata["displayMode"] == display_mode
                and state["msaaSamples"] == 4 and not state["taa"]["enabled"], sample["image"])
        require(state["scene"]["auxiliaryObjectCount"] >= 9, state["scene"])
        active_passes = {row["name"] for row in state["passes"] if row["active"]}
        require({"OitClear", "OitResolve"} <= active_passes and not state["oit"]["overflowed"],
                f"{technique}/{mode}: transparent roofs require active OIT without overflow")
        plan = state["bim"]["floorPlan"]
        require(plan["requested"] == plan["enabled"] == (stage != "off")
                and plan["depthTest"] == (stage != "no-depth") and plan["elevation"] == GROUND
                and plan["drawCount"] > 0 and plan["pipelineReady"], plan)
        require(plan["viewportRoute"] == metadata["bimFloorPlanImageRoute"] == "excluded-by-display-mode", metadata)
        if stage == "off":
            baselines[technique] = sample["pixels"]
            # Capture Coverage and Occlusion can be empty without a registered scan.
            if mode in ("transparency", "revealage", "capture-overlap"):
                require(np.any(sample["pixels"] != sample["pixels"][0, 0]),
                        f"{technique}/{mode}: diagnostic control lacks visible transparent geometry")
        changed = int(np.count_nonzero(np.any(sample["pixels"] != baselines[technique], axis=2)))
        evidence.setdefault(technique, {})[stage] = {
            "changedPixels": changed, "recordedRoute": plan["recordedRoute"],
            "recordedPipeline": plan["recordedPipeline"], "drawCount": plan["drawCount"],
        }
    for sample, (_, stage, technique) in zip(samples, DEPTH_TRANSPARENCY_CASES, strict=True):
        require(evidence[technique][stage]["changedPixels"] == 0,
                f"{technique}/{mode}/{stage}: floor plan changed the transparency diagnostic pixels")
        check_floor_plan_recording(sample, "none")
    print(f"{mode}: both raster engines excluded floor-plan submissions and preserved diagnostic pixels", flush=True)


def check_shadow_cascades_plan(samples, evidence, *, lit):
    import numpy as np

    fixed_camera(samples)
    projection = samples[0]["state"]["camera"]["unjitteredViewProjColumns"]
    require([column[3] for column in projection] == [0, 0, 0, 1], "Expected a fixed orthographic camera")
    images, passes = {}, {}
    for sample, (frame, label, technique, enabled) in zip(samples, SHADOW_PLAN_CASES, strict=True):
        state = sample["state"]
        require(sample["frame"] == frame and state["technique"] == technique
                and sample["metadata"]["displayMode"] == (0 if lit else 11)
                and state["msaaSamples"] == 1 and not state["taa"]["enabled"], sample["image"])
        require(state["scene"]["auxiliaryObjectCount"] >= 7 and not state["oit"]["overflowed"],
                f"Expected the authored BIM glass and backing without OIT pool overflow: {sample['image']}")
        style = settings(enabled=enabled, elevation=SOURCE, color=SHADOW_PLAN_COLOR)
        check_floor_plan_telemetry(sample, style)
        images[label] = sample["pixels"].astype(np.int16)
        active = {entry["name"] for entry in state["passes"] if entry["active"]}
        passes[label] = {name: name in active for name in ("OitClear", "OitResolve")}
    evidence["oitPasses"] = passes

    np.testing.assert_array_equal(images["forward-retained"], images["forward-on"],
                                  err_msg="Forward changed the enabled plan during the live switch")
    np.testing.assert_array_equal(images["deferred-on"], images["deferred-return"],
                                  err_msg="Return to Deferred did not restore the original pixels")
    evidence["switchAndToggleMatch"] = True

    # At 512x384 this camera projects the plan at y=264. Probe the interiors
    # of the two line segments, away from the roof and line endpoints.
    regions = {"behindGlass": np.s_[260:270, 70:190], "exposed": np.s_[260:270, 322:442]}
    errors = []
    coverage = evidence["coverage"] = {}
    for technique in ("deferred", "forward"):
        before, after = images[f"{technique}-off"], images[f"{technique}-on"]
        delta = np.abs(after - before).max(axis=2)
        measurements = coverage[technique] = {
            name: {"changedPixels": int(np.count_nonzero(delta[region] > 3)),
                   "maximumChannelDelta": int(delta[region].max()),
                   "baselineMeanRgb": float(before[region].mean())}
            for name, region in regions.items()
        }
        behind, exposed = (measurements[name] for name in regions)
        if exposed["changedPixels"] < 40 or behind["changedPixels"] < max(40, .75 * exposed["changedPixels"]):
            errors.append(f"{technique}: expected visible floor-plan lines behind glass and exposed: {measurements}")
        if lit and behind["baselineMeanRgb"] - exposed["baselineMeanRgb"] < 30:
            errors.append(f"{technique}: the Lit control failed to show the foreground glass: {measurements}")
    for label, state in passes.items():
        if any(active != lit for active in state.values()):
            errors.append(f"{label}: expected OIT {'active in Lit' if lit else 'inactive in Shadow Cascades'}: {state}")
    return errors


def run_shadow_cascades_plan(renderer, model, output, report, *, generate_only):
    checks = report["checks"].setdefault("shadowCascades", {})
    errors = checks["errors"] = []
    for mode in SHADOW_PLAN_MODES:
        samples = record(renderer, model, output, "deferred-raster", mode, report, comparison="forward-raster",
                         generate_only=generate_only, check_telemetry=False)
        if not generate_only:
            evidence = checks.setdefault(mode, {})
            errors.extend(f"{mode}/{error}" for error in check_shadow_cascades_plan(
                samples, evidence, lit=mode == "shadow-cascades-lit-control"))
    require(not errors, "\n".join(errors))


def check_styled(samples, *, missing=False):
    import numpy as np

    fixed_camera(samples)
    images = {name: sample["pixels"] for name, sample in zip(FRAMES, samples, strict=True)}
    for name in ("off", "off-again"):
        require(not line_mask(images[name]).any() and not line_mask(images[name], channel=2).any(), name)
    np.testing.assert_array_equal(images["off"], images["off-again"])
    if missing:
        for name, image in images.items():
            np.testing.assert_array_equal(image, images["off"], err_msg=f"Expected baseline to omit {name}")
        return {"baselineOverlayMissing": True}
    ground = line_mask(images["ground"])
    source = line_mask(images["source"], channel=2)
    ground_count, ground_bounds = check_band(ground, 0)
    source_count, source_bounds = check_band(source, 1.2)
    require(not np.any(ground & source), "Both elevation modes occupy the same pixels")
    require(not line_mask(images["ground"], channel=2).any() and not line_mask(images["source"]).any(),
            "The authored overlay colors were not honored")
    ground_rgb = images["ground"].astype(np.int16)
    dim_rgb = images["dim"].astype(np.int16)
    off_rgb = images["off"].astype(np.int16)
    strong_delta = np.abs(ground_rgb - off_rgb)[ground].mean()
    dim_delta = np.abs(dim_rgb - off_rgb)[ground].mean()
    require(0 < dim_delta < strong_delta, "Opacity did not reduce visible line contribution")
    narrow = line_mask(images["narrow"])
    narrow_count = int(np.count_nonzero(narrow))
    require(0 < narrow_count <= ground_count and np.any(narrow & ground), "Line-width control lost its centerline")
    wide_lines = samples[0]["state"].get("wideLinesSupported")
    if wide_lines is not None:
        require((narrow_count < ground_count) == wide_lines,
                f"Unexpected line-width coverage for wideLinesSupported={wide_lines}")
    depth = line_mask(images["depth"])
    left, right = slice(0, WIDTH // 2 - 10), slice(WIDTH // 2 + 10, WIDTH)
    left_removed = int(np.count_nonzero(ground[:, left] & ~depth[:, left]))
    right_removed = int(np.count_nonzero(ground[:, right] & ~depth[:, right]))
    require(left_removed > 50 and right_removed == 0 and np.count_nonzero(depth[:, right]) > 50,
            f"Depth mode must hide the covered left segment and retain the right segment: {left_removed}, {right_removed}")
    return {"groundPixels": ground_count, "groundBounds": ground_bounds, "sourcePixels": source_count,
            "sourceBounds": source_bounds, "narrowPixels": narrow_count, "wideLinesSupported": wide_lines,
            "lineWidthChangedCoverage": narrow_count < ground_count,
            "fullOpacityMeanDelta": float(strong_delta), "quarterOpacityMeanDelta": float(dim_delta),
            "depthRemovedLeftPixels": left_removed, "depthRemovedRightPixels": right_removed}


def check_linear(samples, controls, *, path):
    import numpy as np

    fixed_camera([*samples, *controls])
    require(float(np.max(samples[0]["pixels"])) > .01, "Scene-linear comparison is entirely dark")
    for sample, control in zip(samples, controls, strict=True):
        np.testing.assert_array_equal(sample["pixels"], control["pixels"], err_msg=f"Overlay changed raw frame {sample['frame']}")
    resets = []
    attempted = []
    if path:
        for sample, control, count in zip(samples, controls, (4, 8, 12, 13, 13), strict=True):
            for capture in (sample, control):
                ref = capture["state"]["referencePath"]
                metadata = capture["metadata"]["referencePath"]
                require(ref["active"] and ref["attemptedSamples"] == metadata["attemptedSamplesPerPixel"] == count
                        and ref["historyResets"] == metadata["historyResets"] == 1
                        and ref["unsupportedSamples"] == ref["rejectedSamples"] == 0, ref)
            attempted.append(count)
            resets.append(sample["state"]["referencePath"]["historyResets"])
    return {"rawFramesExact": len(samples), "attemptedSamples": attempted, "historyResets": resets}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--comparison", choices=COMPARISONS, default="path-tracing",
                        help="compare this technique with Deferred raster")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--storey-filter-only", action="store_true",
                         help="check storey selection and clearing in one live Deferred/Forward sequence")
    focused.add_argument("--depth-transparency-only", action="store_true",
                         help="check depth-tested line ordering in one live Deferred/Forward sequence")
    focused.add_argument("--dense-depth-transparency-only", action="store_true",
                         help="check depth-tested plan visibility and diagnostic isolation over 64 rear roofs")
    focused.add_argument("--msaa-depth-transparency-only", action="store_true",
                         help="check depth-tested plan ordering across both raster engines at 4x MSAA")
    focused.add_argument("--oit-diagnostics-only", action="store_true",
                         help="check floor-plan submission and pixel exclusion in standalone OIT diagnostics")
    focused.add_argument("--ssr-glass-only", action="store_true",
                         help="check depth-tested floor plans with reflections and optical transmission at 4x MSAA")
    focused.add_argument("--ssr-diagnostic-only", action="store_true",
                         help="check floor plans in raster reflection diagnostics and their raw EXR exclusion")
    focused.add_argument("--ssr-msaa-diagnostic-only", action="store_true",
                         help="check the 4× Confidence PNG and EXR while switching raster engines")
    focused.add_argument("--shadow-cascades-only", action="store_true",
                         help="check source-elevation plan visibility in Shadow Cascades and Lit")
    focused.add_argument("--gui-reload-only", action="store_true",
                         help="reload a BIM model in Forward and verify its plan across raster switches")
    focused.add_argument("--terrain-exclusion-only", action="store_true",
                         help="verify terrain stays visible without adding BIM plan lines in Deferred and Forward")
    focused.add_argument("--visibility-filter-only", action="store_true",
                         help="verify hidden occurrences lose plan lines while visible shared edges remain")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true", help="write to a new run directory under --output")
    baseline = parser.add_mutually_exclusive_group()
    baseline.add_argument("--expect-missing-path-overlay", action="store_true",
                          help="expect the pre-fix Path tracing behavior on a build with capture controls")
    baseline.add_argument("--expect-missing-forward-overlay", action="store_true",
                          help="expect the pre-fix Forward raster behavior on a build with capture controls")
    args = parser.parse_args()
    if ((args.expect_missing_path_overlay and args.comparison != "path-tracing") or
            (args.expect_missing_forward_overlay and args.comparison != "forward-raster")):
        parser.error("The baseline option must match --comparison")
    expect_missing = args.expect_missing_path_overlay or args.expect_missing_forward_overlay
    depth_only = (args.depth_transparency_only or args.dense_depth_transparency_only
                  or args.msaa_depth_transparency_only or args.oit_diagnostics_only)
    ssr_only = args.ssr_glass_only or args.ssr_diagnostic_only or args.ssr_msaa_diagnostic_only
    if expect_missing and (args.storey_filter_only or args.shadow_cascades_only or args.gui_reload_only or ssr_only
                           or args.terrain_exclusion_only or args.visibility_filter_only or depth_only):
        parser.error("Focused raster checks require working overlays")
    if not args.generate_only and os.environ.get("CONTAINER_RUN_GPU_BIM_FLOOR_PLAN") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1 to run GPU captures")
        return 77
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    renderer, output = args.renderer.resolve(), args.output.resolve()
    if args.managed_output:
        output.mkdir(parents=True, exist_ok=True)
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
        print(f"Captures: {output}", flush=True)
    else:
        output.mkdir(parents=True)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    model = output / "floor-plan.bim"
    if ssr_only:
        lit_occlusion_fixture(model)
        glass = output / "glass.gltf"
        transmission_glass_fixture(glass)
    elif depth_only:
        depth_transparency_fixture(model, dense=args.dense_depth_transparency_only)
    elif args.shadow_cascades_only:
        shadow_cascades_fixture(model)
    elif args.visibility_filter_only:
        visibility_filter_fixture(model)
    elif not args.terrain_exclusion_only:
        (storey_fixture if args.storey_filter_only else fixture)(model)
    comparison = ("forward-raster" if args.storey_filter_only or args.shadow_cascades_only or args.gui_reload_only
                  or ssr_only or depth_only or args.terrain_exclusion_only or args.visibility_filter_only
                  else args.comparison)
    report = {"fixture": str(model), "comparison": comparison,
              "expectedMissingPathOverlay": args.expect_missing_path_overlay,
              "expectedMissingForwardOverlay": args.expect_missing_forward_overlay,
              "passed": False, "runs": [], "checks": {}}
    if not args.generate_only:
        report["executableSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    try:
        if args.visibility_filter_only:
            samples = record(renderer, model, output, "deferred-raster", "visibility-filter", report,
                             comparison=comparison, generate_only=args.generate_only, check_telemetry=True)
            if not args.generate_only:
                check_visibility_filter(samples, report["checks"].setdefault("visibilityFilter", {}), output)
                require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["executableSha256"],
                        "Renderer executable changed during capture")
                report["passed"] = True
            return 0
        if depth_only or args.shadow_cascades_only or args.gui_reload_only or ssr_only or args.terrain_exclusion_only:
            if args.ssr_glass_only:
                samples = record(renderer, model, output, "deferred-raster", "ssr-glass", report,
                                 comparison=comparison, generate_only=args.generate_only, check_telemetry=False,
                                 msaa_samples=4, primary_model=glass)
                if not args.generate_only:
                    check_ssr_glass(samples, report["checks"].setdefault("ssrGlass", {}))
            elif args.ssr_diagnostic_only or args.ssr_msaa_diagnostic_only:
                multisample = args.ssr_msaa_diagnostic_only
                modes = (SSR_MSAA_DIAGNOSTIC_MODES if multisample else
                         ("linear-ssr-diagnostic", "linear-ssr-miss-reason", "ssr-diagnostic"))
                for mode in modes:
                    reflection_mode = SSR_MISS_REASON if mode == "linear-ssr-miss-reason" else SSR_CONFIDENCE
                    samples = record(renderer, model, output, "deferred-raster", mode, report,
                                     comparison=comparison, generate_only=args.generate_only, check_telemetry=False,
                                     msaa_samples=4 if multisample else 1, primary_model=glass)
                    if not args.generate_only:
                        check_ssr_diagnostic(samples, report["checks"].setdefault(mode, {}),
                                             reflection_mode=reflection_mode, linear=mode.startswith("linear"),
                                             multisample=multisample)
            elif args.gui_reload_only:
                run_gui_reload(renderer, model, output, report, generate_only=args.generate_only)
            elif args.shadow_cascades_only:
                run_shadow_cascades_plan(renderer, model, output, report, generate_only=args.generate_only)
            elif args.terrain_exclusion_only:
                run_terrain_exclusion(renderer, model, output, report, generate_only=args.generate_only)
            elif args.oit_diagnostics_only:
                run_oit_diagnostics(renderer, model, output, report, generate_only=args.generate_only)
            else:
                run_depth_transparency(renderer, model, output, report, generate_only=args.generate_only,
                                       dense=args.dense_depth_transparency_only,
                                       multisample_oit=args.msaa_depth_transparency_only)
            if not args.generate_only:
                require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["executableSha256"],
                        "Renderer executable changed during capture")
                report["passed"] = True
            return 0
        if args.storey_filter_only:
            samples = record(renderer, model, output, "deferred-raster", "storey-filter", report,
                             comparison=comparison, generate_only=args.generate_only, check_telemetry=False)
            if not args.generate_only:
                report["checks"]["storeyFilter"] = check_storey_filter(samples)
                require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["executableSha256"],
                        "Renderer executable changed during capture")
                report["passed"] = True
            return 0
        for technique in ("deferred-raster", args.comparison):
            styled, linear, controls = (record(renderer, model, output, technique, mode, report,
                                               comparison=args.comparison, generate_only=args.generate_only,
                                               check_telemetry=not expect_missing)
                                        for mode in ("styled", "linear", "linear-control"))
            if args.generate_only:
                continue
            path = technique == "path-tracing"
            missing = technique == args.comparison and expect_missing
            report["checks"][technique] = {"viewport": check_styled(styled, missing=missing),
                                           "sceneLinear": check_linear(linear, controls, path=path)}
            print(technique, report["checks"][technique], flush=True)
        switched = record(renderer, model, output, "deferred-raster", "switch", report,
                          comparison=args.comparison, generate_only=args.generate_only,
                          check_telemetry=not expect_missing)
        depth_view = []
        overview = []
        lit_occlusion = []
        linear_occlusion = []
        if args.comparison == "forward-raster" and not expect_missing:
            depth_view = record(renderer, model, output, "deferred-raster", "depth-view", report,
                                comparison=args.comparison, generate_only=args.generate_only, check_telemetry=True)
            overview_model = output / "overview-transparent-bim.bim"
            overview_transparency_fixture(overview_model)
            overview = record(renderer, overview_model, output, "deferred-raster", "overview-transparency", report,
                              comparison=args.comparison, generate_only=args.generate_only, check_telemetry=False)
            roofs = output / "lit-occlusion.bim"
            lit_occlusion_fixture(roofs)
            lit_occlusion = record(renderer, roofs, output, "deferred-raster", "lit-occlusion", report,
                                   comparison=args.comparison, generate_only=args.generate_only, check_telemetry=False)
            linear_occlusion = record(renderer, roofs, output, "deferred-raster", "linear-occlusion", report,
                                      comparison=args.comparison, generate_only=args.generate_only, check_telemetry=True)
            depth_roofs = output / "depth-transparent-bim.bim"
            depth_transparency_fixture(depth_roofs)
            run_depth_transparency(renderer, depth_roofs, output, report, generate_only=args.generate_only)
            run_gui_reload(renderer, model, output, report, generate_only=args.generate_only)
            run_terrain_exclusion(renderer, output / "terrain-floor-plan.bim", output, report,
                                  generate_only=args.generate_only)
        if args.generate_only:
            return 0
        import numpy as np

        fixed_camera(switched)
        np.testing.assert_array_equal(switched[0]["pixels"], switched[2]["pixels"])
        blue = [int(np.count_nonzero(line_mask(sample["pixels"], channel=2))) for sample in switched]
        require(blue[0] == blue[2] and blue[0] > 100 and (blue[1] == 0 if expect_missing else blue[1] > 100),
                f"Unexpected source-elevation overlay after switching renderers: {blue}")
        report["checks"]["liveTechniqueSwitchSourcePixels"] = blue
        if depth_view:
            fixed_camera(depth_view)
            for before, after in (depth_view[:2], depth_view[2:]):
                require(before["metadata"]["displayMode"] == after["metadata"]["displayMode"] == 4,
                        "The depth view changed during the floor-plan toggle")
                require(np.ptp(before["pixels"][:, :, 0]) > 0, "The depth control is a flat image")
                np.testing.assert_array_equal(before["pixels"], after["pixels"])
            report["checks"]["depthViewExcludesFloorPlan"] = True
        if overview:
            report["checks"]["overviewTransparency"] = check_overview_transparency(overview)
        if lit_occlusion:
            report["checks"]["litOcclusion"] = check_lit_occlusion(lit_occlusion)
            report["checks"]["litOcclusionSceneLinear"] = check_occlusion_linear(linear_occlusion)
        require(hashlib.sha256(renderer.read_bytes()).hexdigest() == report["executableSha256"],
                "Renderer executable changed during capture")
        report["passed"] = True
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
