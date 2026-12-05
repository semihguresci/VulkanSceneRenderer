"""Exercise authored IFC service routes, projected plans, and route selection."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from bim_native_transparency_runtime_regression import HEIGHT, WIDTH, require, sample_path, save
from display_capture_test_support import Asset, validation_log_error
from ifc_area_profiles_runtime_regression import StepFixture


OPT_IN = "CONTAINER_RUN_GPU_BIM_SERVICE_ROUTES"
SOURCE, PROJECTED = "source-elevation", "projected-plan"
WATER = ((-2.8, 1.18, 1.45), (2.6, 2.14, -1.35))
# This integer-pixel station stays outside the overlapping projected upper route.
WATER_PICK_FRACTION = 23. / 144.
CABLE = ((-2.25, 3., -1.12), (2.35, 3., 1.20))
UPPER = ((-1.45, 4.25, 1.15), (.5, 4.55, -.50))
NO_AXIS = ((3., 1.10, .50), (3.55, 1.10, .50))
GUIDS = {name: f"{index:022d}" for index, name in enumerate(
    ("water", "cable", "upper", "missing", "wall", "project", "building", "lower-storey", "upper-storey",
     "project-relation", "storey-relation", "lower-containment", "upper-containment"), start=1)}
FLOOR_PLAN = {"enabled": True, "elevation": "projected-ground", "depthTest": False,
              "color": [1., 0., 1.], "opacity": 1., "lineWidth": 3.}
OVERVIEW_ENGINES = ("forward-raster", "deferred-raster")
# The inner Lit tile in post_process.slang. Diagnostic columns are .32 apart.
OVERVIEW_LIT = (.026, .046, .334, .264)


def ifc_point(world_point):
    x, y, z = world_point
    return x, -z, y


def tube_vertices(points, radius):
    start, end = points
    vector = [b - a for a, b in zip(start, end, strict=True)]
    # Form a right-handed basis in the plane perpendicular to each tube axis.
    x, _, z = vector
    transverse = (z / math.hypot(x, z), 0., -x / math.hypot(x, z))
    along = [value / math.hypot(*vector) for value in vector]
    up = (along[1] * transverse[2], along[2] * transverse[0] - along[0] * transverse[2],
          -along[1] * transverse[0])
    circle = [(math.cos(index * math.tau / 8), math.sin(index * math.tau / 8)) for index in range(8)]
    return [tuple(center + radius * (cosine * u + sine * v)
                  for center, u, v in zip(point, transverse, up, strict=True))
            for point in points for cosine, sine in circle]


def write_ifc(path):
    step = StepFixture()
    unit = step.add("IFCSIUNIT", "*", ".LENGTHUNIT.", "$", ".METRE.")
    units = step.add("IFCUNITASSIGNMENT", f"({unit})")

    def point_placement(position):
        return step.add("IFCAXIS2PLACEMENT3D", step.point(*ifc_point(position)), "$", "$")

    def local_placement(parent="$", position=(0., 0., 0.)):
        return step.add("IFCLOCALPLACEMENT", parent, point_placement(position))

    context = step.add("IFCGEOMETRICREPRESENTATIONCONTEXT", "$", "'Model'", 3, 1e-6,
                       point_placement((0., 0., 0.)), "$")
    axis_context = step.add("IFCGEOMETRICREPRESENTATIONSUBCONTEXT", "'Axis'", "'Model'", "*", "*", "*", "*",
                            context, "$", ".GRAPH_VIEW.", "$")
    project = step.add("IFCPROJECT", f"'{GUIDS['project']}'", "$", "'Service route check'", "$", "$", "$", "$",
                       f"({context})", units)
    building_placement = local_placement()
    building = step.add("IFCBUILDING", f"'{GUIDS['building']}'", "$", "'Building'", "$", "$", building_placement,
                        "$", "$", ".ELEMENT.", "$", "$", "$")
    step.add("IFCRELAGGREGATES", f"'{GUIDS['project-relation']}'", "$", "$", "$", project, f"({building})")
    storeys, locations = [], []
    for name, height in (("Lower", 0.), ("Upper", 4.)):
        locations.append(local_placement(building_placement, (0., height, 0.)))
        storeys.append(step.add("IFCBUILDINGSTOREY", f"'{GUIDS[name.lower() + '-storey']}'", "$", f"'{name}'", "$",
                                "$", locations[-1], "$", "$", ".ELEMENT.", height))
    step.add("IFCRELAGGREGATES", f"'{GUIDS['storey-relation']}'", "$", "$", "$", building,
             f"({','.join(storeys)})")

    shade = step.add("IFCCOLOURRGB", "$", .48, .48, .48)
    surface = step.add("IFCSURFACESTYLESHADING", shade, 0.)
    style = step.add("IFCSURFACESTYLE", "'Neutral represented body'", ".BOTH.", f"({surface})")

    def tessellated_body(vertices, triangles):
        point_list = ",".join(f"({','.join(map(str, ifc_point(point)))})" for point in vertices)
        points = step.add("IFCCARTESIANPOINTLIST3D", f"({point_list})")
        coordinates = ",".join(f"({','.join(map(str, face))})" for face in triangles)
        mesh = step.add("IFCTRIANGULATEDFACESET", points, "$", ".T.", f"({coordinates})", "$")
        step.add("IFCSTYLEDITEM", mesh, f"({style})", "$")
        return step.add("IFCSHAPEREPRESENTATION", context, "'Body'", "'Tessellation'", f"({mesh})")

    tube_triangles = []
    for i in range(8):
        a, b = i + 1, (i + 1) % 8 + 1
        tube_triangles.extend(((a, b, b + 8), (a, b + 8, a + 8)))
    for i in range(2, 8):
        tube_triangles.extend(((1, i + 1, i), (9, i + 8, i + 9)))

    contained = [[], []]

    def product(key, type_name, predefined, reps, *, storey=0, offset=(0., 0., 0.)):
        local = local_placement(locations[storey], offset)
        shape = step.add("IFCPRODUCTDEFINITIONSHAPE", "$", "$", f"({','.join(reps)})")
        contained[storey].append(step.add(type_name, f"'{GUIDS[key]}'", "$", f"'{key}'", "$", "$", local, shape,
                                          "$", predefined))

    for key, points, family, predefined, storey, offset, has_body, has_axis in (
        ("water", WATER, "IFCPIPESEGMENT", ".RIGIDSEGMENT.", 0, (.25, .35, -.3), True, True),
        ("cable", CABLE, "IFCCABLECARRIERSEGMENT", ".CONDUITSEGMENT.", 0, (0., 0., 0.), False, True),
        ("upper", UPPER, "IFCPIPESEGMENT", ".RIGIDSEGMENT.", 1, (0., 0., 0.), False, True),
        ("missing", NO_AXIS, "IFCCABLECARRIERSEGMENT", ".CONDUITSEGMENT.", 0, (0., 0., 0.), True, False),
    ):
        translation = (offset[0], offset[1] + 4. * storey, offset[2])
        local_points = [tuple(value - shift for value, shift in zip(point, translation, strict=True))
                        for point in points]
        reps = [tessellated_body(tube_vertices(local_points, .08), tube_triangles)] if has_body else []
        if has_axis:
            references = [step.point(*ifc_point(point)) for point in local_points]
            line = step.add("IFCPOLYLINE", f"({','.join(references)})")
            reps.append(step.add("IFCSHAPEREPRESENTATION", axis_context, "'Axis'", "'Curve3D'", f"({line})"))
        product(key, family, predefined, reps, storey=storey, offset=offset)

    # The wall supplies an ordinary mesh-derived floor-plan line away from the routes.
    corners = [(x, y, z) for z in (-1.85, -1.65)
               for x, y in ((3., 0.), (3.65, 0.), (3.65, .8), (3., .8))]
    wall_faces = [(1, 3, 2), (1, 4, 3), (5, 6, 7), (5, 7, 8), (1, 2, 6), (1, 6, 5),
                  (2, 3, 7), (2, 7, 6), (3, 4, 8), (3, 8, 7), (4, 1, 5), (4, 5, 8)]
    product("wall", "IFCWALL", ".STANDARD.", [tessellated_body(corners, wall_faces)])
    for name, storey, elements in zip(("lower", "upper"), storeys, contained, strict=True):
        step.add("IFCRELCONTAINEDINSPATIALSTRUCTURE", f"'{GUIDS[name + '-containment']}'", "$", "$", "$",
                 f"({','.join(elements)})", storey)
    header = ("ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION(('Service route regression'),'2;1');\n"
              "FILE_NAME('service-routes.ifc','',(),(),'Container','Container','');\nFILE_SCHEMA(('IFC4'));\n"
              "ENDSEC;\nDATA;\n")
    path.write_text(header + "\n".join(step.elements) + "\nENDSEC;\nEND-ISO-10303-21;\n", encoding="utf-8")


def write_camera(path):
    asset = Asset()
    # The glTF scene owns the calibrated cameras. Its sole triangle is out of frame.
    positions = asset.accessor("VEC3", ((30., 30., 0.), (31., 30., 0.), (30., 31., 0.)))
    asset.model["meshes"] = [dict(primitives=[dict(attributes=dict(POSITION=positions))])]
    asset.model["cameras"] = [dict(type="orthographic", orthographic=dict(xmag=4., ymag=3., znear=.1, zfar=50.))]
    quarter_turn = math.sqrt(.5)
    asset.model["nodes"].extend([dict(name="Front", camera=0, translation=[0., 2., 8.]),
                                 dict(name="Right", camera=0, translation=[8., 2., 0.],
                                      rotation=[0., quarter_turn, 0., quarter_turn])])
    asset.model["scenes"][0]["nodes"].extend([1, 2])
    asset.write(path)


def routes(*, enabled=True, plumbing=True, electrical=True, projection=SOURCE):
    return dict(enabled=enabled, plumbing=plumbing, electrical=electrical, projection=projection)


def point_on_segment(segment, t):
    return tuple(a + t * (b - a) for a, b in zip(*segment, strict=True))


def front_pixel(point):
    x, y, _ = point
    return [math.floor(WIDTH / 2 + x * WIDTH / 8), math.floor(HEIGHT / 2 + (2. - y) * HEIGHT / 6)]


def write_sequence(path, *, full, viewpoint_only=False):
    off, both = routes(enabled=False), routes()
    plumbing, electrical = routes(electrical=False), routes(plumbing=False)
    plan_off = {**FLOOR_PLAN, "enabled": False}
    stages = [
        ("off", dict(bimServiceRoutes=off, bimFloorPlan=plan_off)),
        ("both", dict(bimServiceRoutes=both)),
        ("plumbing", dict(bimServiceRoutes=plumbing)),
        ("electrical", dict(bimServiceRoutes=electrical)),
    ]
    if full:
        box = dict(enabled=True, invert=False, min=[0., -.6, -4.], max=[4.5, 5.5, 4.])
        stages.extend([
            ("floor-plan", dict(bimServiceRoutes=off, bimFloorPlan=FLOOR_PLAN)),
            ("projected-plumbing", dict(bimServiceRoutes={**plumbing, "projection": PROJECTED}, bimFloorPlan=plan_off)),
            ("projected-electrical", dict(bimServiceRoutes={**electrical, "projection": PROJECTED})),
            ("upper", dict(bimServiceRoutes=both, bimStoreyFilter="Upper")),
            ("upper-off", dict(bimServiceRoutes=off)),
            ("clipped", dict(bimServiceRoutes=both, bimStoreyFilter="", sectionPlane=[1., 0., 0., 0.],
                             bimAnnotations={})),
            ("clipped-off", dict(bimServiceRoutes=off)),
            ("boxed", dict(bimServiceRoutes=both, sectionPlaneEnabled=False, bimBoxClip=box)),
            ("boxed-off", dict(bimServiceRoutes=off)),
            ("inverted-box", dict(bimServiceRoutes=both, bimBoxClip={**box, "invert": True})),
            ("inverted-box-off", dict(bimServiceRoutes=off)),
            ("floor-plan-restored", dict(bimBoxClip={**box, "enabled": False}, bimFloorPlan=FLOOR_PLAN)),
            ("source-pick", dict(bimServiceRoutes=both, bimFloorPlan=plan_off)),
            ("projected-pick", dict(bimServiceRoutes={**electrical, "projection": PROJECTED})),
            ("source-water-pick", dict(bimServiceRoutes=plumbing)),
            ("projected-water-pick", dict(bimServiceRoutes={**plumbing, "projection": PROJECTED})),
            ("mesh-pick", dict(bimServiceRoutes=both)),
            ("viewpoint-changed", dict(bimServiceRoutes=routes(plumbing=False, projection=PROJECTED))),
            ("viewpoint-disabled", dict(bimServiceRoutes=routes(enabled=False, plumbing=False, projection=PROJECTED))),
            ("viewpoint-restored", dict(bimViewpoint=dict(action="restore"))),
        ])
    if viewpoint_only:
        names = {"off", "plumbing", "viewpoint-changed", "viewpoint-disabled", "viewpoint-restored"}
        stages = [(name, fields) for name, fields in stages if name in names]
        saved_viewpoint = str(path.with_name("service-route-viewpoint.bcfv"))
        stages.extend([
            ("viewpoint-bcf-changed", dict(bimServiceRoutes=routes(plumbing=False, projection=PROJECTED))),
            ("viewpoint-imported", dict(bimViewpoint=dict(action="import", path=saved_viewpoint))),
            ("viewpoint-import-override", dict(bimViewpoint=dict(action="import", path=saved_viewpoint),
                                               bimServiceRoutes=routes(plumbing=False, projection=PROJECTED))),
        ])
    water_station = point_on_segment(WATER, WATER_PICK_FRACTION)
    picks = {"source-pick": front_pixel(point_on_segment(CABLE, .45)),
             "projected-pick": front_pixel((point_on_segment(CABLE, .75)[0], 0., 0.)),
             "source-water-pick": front_pixel(water_station),
             "projected-water-pick": front_pixel((water_station[0], 0., water_station[2])),
             "mesh-pick": front_pixel(point_on_segment(NO_AXIS, .5))}
    events, samples = [], {}
    for index, (name, settings) in enumerate(stages):
        frame = 1 + index * 5
        events.append(dict(frame=frame, **settings))
        if full and name == "plumbing":
            events.append(dict(frame=frame + 2, bimViewpoint=dict(action="capture")))
            if viewpoint_only:
                events.append(dict(frame=frame + 3, bimViewpoint=dict(action="export", path=saved_viewpoint)))
        if name in picks:
            events.append(dict(frame=frame + 2, viewportPointer=dict(action="select", pixel=picks[name])))
        samples[name] = frame + 4
    save(path, dict(schemaVersion=1, frames=max(samples.values()), sampleFrames=list(samples.values()), events=events))
    return samples


def overview_pixel(point, column=0):
    x, y, _ = point
    left, top, right, bottom = OVERVIEW_LIT
    return [math.floor((left + .32 * column + (right - left) * (.5 + x / 8)) * WIDTH),
            math.floor((top + (bottom - top) * (.5 + (2. - y) / 6)) * HEIGHT)]


def overview_picks():
    point = (point_on_segment(CABLE, .75)[0], 0., 0.)
    return {"full-viewport": front_pixel(point), "albedo-tile": overview_pixel(point, column=1),
            "lit-tile": overview_pixel(point)}


def write_overview_sequence(path):
    picks = overview_picks()
    off, both = routes(enabled=False), routes()
    projected = routes(plumbing=False, projection=PROJECTED)
    plan_off = {**FLOOR_PLAN, "enabled": False}
    stages = ("off", "both", *picks)
    events, samples = [], {}
    for engine_index, technique in enumerate(OVERVIEW_ENGINES):
        frame = 1 + engine_index * len(stages) * 5
        # Clear the previous engine's selection on an empty part of the Lit tile.
        events.extend([dict(frame=frame, technique=technique, bimServiceRoutes=off, bimFloorPlan=plan_off),
                       dict(frame=frame + 2, viewportPointer=dict(action="select", pixel=[23, 30])),
                       dict(frame=frame + 5, bimServiceRoutes=both),
                       dict(frame=frame + 10, bimServiceRoutes=projected)])
        for index, pixel in enumerate(picks.values(), start=2):
            events.append(dict(frame=frame + index * 5 + 2,
                               viewportPointer=dict(action="select", pixel=pixel)))
        for index, stage in enumerate(stages):
            samples[technique, stage] = frame + index * 5 + 4
    save(path, dict(schemaVersion=1, frames=max(samples.values()), sampleFrames=list(samples.values()), events=events))
    return samples


def read_capture(image, model, technique, side, *, overview=False):
    import numpy as np
    from PIL import Image

    state = json.loads(image.with_suffix(".telemetry.json").read_bytes())
    receipt = json.loads(Path(f"{image}.capture.json").read_bytes())
    scene = state["scene"]
    imported = scene["import"]
    require(state["technique"] == technique and state["validationEnabled"]
            and receipt["bim"]["technique"] == technique
            and Path(scene["auxiliary"]).resolve() == model and imported["importedProducts"] == 5,
            f"Unexpected fixture import or render state: {image}: {imported}")
    require((receipt["width"], receipt["height"], receipt["source"], receipt["displayMode"], receipt["includesUi"])
            == (WIDTH, HEIGHT, "viewport", 8 if overview else 0, False), f"Wrong capture route: {image}")
    camera = state["camera"]
    matrix = np.asarray(camera["unjitteredViewProjColumns"]).T
    np.testing.assert_allclose(matrix[3], [0., 0., 0., 1.], atol=1e-6, rtol=0., err_msg=str(image))
    np.testing.assert_allclose(matrix[:2], [[0., 0., -.25, 0.] if side else [.25, 0., 0., 0.],
                                           [0., 1. / 3., 0., -2. / 3.]],
                               atol=1e-6, rtol=0., err_msg=f"Fixture camera changed: {image}")
    with Image.open(image) as decoded:
        require(decoded.format == "PNG" and decoded.size == (WIDTH, HEIGHT), f"Invalid capture: {image}")
        pixels = np.asarray(decoded.convert("RGB"), dtype=np.int16)
    return pixels, matrix, receipt["bim"]


def stroke_mask(before, after, discipline):
    import numpy as np

    r, g, b = np.moveaxis(after, 2, 0)
    color = np.minimum(b - r, g - r) > 30 if discipline == "plumbing" else (
        (r - g > 22) & (r - b > 45))
    return color & (np.max(np.abs(after - before), axis=2) > 5)


def screen_point(matrix, world):
    clip = matrix @ [*world, 1.]
    x, y = clip[:2] / clip[3]
    return [math.floor((.5 + .5 * x) * WIDTH), math.floor((.5 - .5 * y) * HEIGHT)]


def check_stroke(name, mask, matrix, segment, *, present=True, stations=(0., .18, .4, .62, .82, 1.)):
    import numpy as np

    radius = 4
    measured = []
    for fraction in stations:
        world = point_on_segment(segment, fraction)
        column, row = screen_point(matrix, world)
        hits = np.argwhere(mask[row-radius:row+radius+1, column-radius:column+radius+1])
        require(bool(hits.size) == present, f"{name}: expected visible={present} near {world} at {[column, row]}")
        if present:
            nearest = hits[np.argmin(np.sum((hits - radius) ** 2, axis=1))]
            measured_row, measured_column = nearest + [row - radius, column - radius]
            measured.append(dict(world=world, pixel=[int(measured_column), int(measured_row)],
                                 measuredWorldY=round(2. - (measured_row + .5 - HEIGHT / 2) * 6 / HEIGHT, 4)))
    if present:
        # The endpoint pixels independently constrain the height change, not just the bounding box of the stroke.
        measured_rise = measured[-1]["measuredWorldY"] - measured[0]["measuredWorldY"]
        expected_rise = (stations[-1] - stations[0]) * (segment[1][1] - segment[0][1])
        require(abs(measured_rise - expected_rise) < .055,
                f"{name}: route rise {measured_rise} m differs from {expected_rise} m")
    return measured


def check_capture_set(captures, *, full, viewpoint_only=False):
    import numpy as np

    before, matrix, _ = captures["off"]
    for name, (_, other, _) in captures.items():
        if name in ("viewpoint-restored", "viewpoint-bcf-changed", "viewpoint-imported", "viewpoint-import-override"):
            # Restoring an authored glTF camera reconstructs it as the editable viewport camera.
            np.testing.assert_allclose(other, matrix, atol=1e-6, rtol=0., err_msg=f"{name}: the calibrated camera changed")
        else:
            require(np.array_equal(matrix, other), f"{name}: the calibrated camera changed")

    def check_state(name, settings):
        state = captures[name][2]["serviceRoutes"]
        require(all(state[key] == expected for key, expected in settings.items()), f"{name}: wrong route controls {state}")
        require(state["authoredOccurrences"] == [2, 1] and state["missingCenterlineOccurrences"] == [0, 1],
                f"{name}: authored and missing service axes were not distinguished: {state}")
        return state

    def masks(name, baseline="off"):
        return tuple(stroke_mask(captures[baseline][0], captures[name][0], discipline)
                     for discipline in ("plumbing", "electrical"))

    def flattened(points):
        return tuple((x, 0., z) for x, _, z in points)

    def check_restored_viewpoint(name):
        restored = check_state(name, routes(electrical=False))
        require((restored["plumbingSegments"], restored["electricalSegments"]) == (2, 0),
                f"{name}: wrong restored route draws: {restored}")
        restored_pipe, restored_cable = masks(name)
        require(not restored_cable.any(), f"{name}: the plumbing-only viewpoint drew the electrical route")
        check_stroke(f"{name} projected water", restored_pipe, matrix, flattened(WATER), present=False)
        return {"water": check_stroke(f"{name} water", restored_pipe, matrix, WATER),
                "upper": check_stroke(f"{name} upper route", restored_pipe, matrix, UPPER)}

    def check_viewpoint():
        captured = check_state("plumbing", routes(electrical=False))
        changed = check_state("viewpoint-changed", routes(plumbing=False, projection=PROJECTED))
        disabled = check_state("viewpoint-disabled", routes(enabled=False, plumbing=False, projection=PROJECTED))
        require((captured["plumbingSegments"], captured["electricalSegments"]) == (2, 0)
                and (changed["plumbingSegments"], changed["electricalSegments"]) == (0, 1)
                and (disabled["plumbingSegments"], disabled["electricalSegments"]) == (0, 0),
                f"Wrong route draws before viewpoint restore: {captured}, {changed}, {disabled}")
        return check_restored_viewpoint("viewpoint-restored")

    if viewpoint_only:
        restored = check_viewpoint()
        changed = check_state("viewpoint-bcf-changed", routes(plumbing=False, projection=PROJECTED))
        overridden = check_state("viewpoint-import-override", routes(plumbing=False, projection=PROJECTED))
        require((changed["plumbingSegments"], changed["electricalSegments"]) == (0, 1)
                and (overridden["plumbingSegments"], overridden["electricalSegments"]) == (0, 1),
                f"The explicit projected electrical settings did not apply: {changed}, {overridden}")
        return {"restoredViewpoint": restored, "importedViewpoint": check_restored_viewpoint("viewpoint-imported")}

    off = check_state("off", routes(enabled=False))
    both = check_state("both", routes())
    plumbing = check_state("plumbing", routes(electrical=False))
    electrical = check_state("electrical", routes(plumbing=False))
    require((off["plumbingSegments"], off["electricalSegments"]) == (0, 0)
            and (both["plumbingSegments"], both["electricalSegments"]) == (2, 1)
            and (plumbing["plumbingSegments"], plumbing["electricalSegments"]) == (2, 0)
            and (electrical["plumbingSegments"], electrical["electricalSegments"]) == (0, 1),
            f"Unexpected route segment counts: {off}, {both}, {plumbing}, {electrical}")
    all_plumbing, all_electrical = masks("both")
    pipe_only, hidden_cable = masks("plumbing")
    hidden_pipe, cable_only = masks("electrical")
    require(np.array_equal(all_plumbing, pipe_only) and np.array_equal(all_electrical, cable_only)
            and not hidden_cable.any() and not hidden_pipe.any(), "A discipline toggle affected an unrelated route")
    report = {name: check_stroke(name, mask, matrix, segment) for name, mask, segment in (
        ("water", all_plumbing, WATER), ("cable", all_electrical, CABLE), ("upper", all_plumbing, UPPER))}

    mesh_center = screen_point(matrix, point_on_segment(NO_AXIS, .5))
    x, y = mesh_center
    require(np.max(np.abs(before[y, x] - before[5, 5])) > 8, "The mesh-only electrical occurrence is not visible")
    require(np.array_equal(before[y-3:y+4, x-3:x+4], captures["both"][0][y-3:y+4, x-3:x+4]),
            "A route was invented for the represented mesh without an authored axis")
    if not full:
        return report

    check_state("projected-plumbing", routes(electrical=False, projection=PROJECTED))
    check_state("projected-electrical", routes(plumbing=False, projection=PROJECTED))
    for name, segment, index in (("projected-plumbing", WATER, 0), ("projected-electrical", CABLE, 1)):
        mask = masks(name)[index]
        report[name] = check_stroke(name, mask, matrix, flattened(segment))
        check_stroke(f"{name} at authored height", mask, matrix, segment, present=False)

    upper_state = check_state("upper", routes())
    require((upper_state["plumbingSegments"], upper_state["electricalSegments"]) == (1, 0),
            f"The upper storey admitted lower-storey routes: {upper_state}")
    upper_pipe, upper_electrical = masks("upper", "upper-off")
    check_stroke("upper storey route", upper_pipe, matrix, UPPER)
    check_stroke("water excluded by storey", upper_pipe, matrix, WATER, present=False)
    require(not upper_electrical.any(), "Electrical route leaked through the storey filter")

    for mode in ("clipped", "boxed", "inverted-box"):
        retained, hidden = (.65, .82, 1.), (0., .18, .37)
        if mode == "inverted-box":
            retained, hidden = hidden, retained
        for name, mask, segment in zip(("water", "cable"), masks(mode, f"{mode}-off"),
                                      (WATER, CABLE), strict=True):
            check_stroke(f"{mode} retained {name}", mask, matrix, segment, stations=retained)
            check_stroke(f"{mode} hid {name}", mask, matrix, segment, present=False, stations=hidden)

    floor_plan, _, floor_metadata = captures["floor-plan"]
    require(floor_metadata["floorPlan"]["recordedRoute"] != "none"
            and floor_metadata["floorPlan"]["elevation"] == "projected-ground", f"Ordinary plan was not drawn: {floor_metadata}")
    difference = np.max(np.abs(floor_plan - before), axis=2) > 5
    check_stroke("legacy ground-plan wall", difference, matrix, ((3., 0., -1.85), (3.65, 0., -1.85)))
    np.testing.assert_array_equal(floor_plan, captures["floor-plan-restored"][0],
                                  err_msg="Service route inspection changed the original floor-plan mode")

    picked = {}
    for name, key, discipline, centerline in (
            ("source-pick", "cable", "electrical", True), ("projected-pick", "cable", "electrical", True),
            ("source-water-pick", "water", "plumbing", True), ("projected-water-pick", "water", "plumbing", True),
            ("mesh-pick", "missing", "electrical", False)):
        selected = captures[name][2]["serviceRoutes"].get("selected")
        require(selected and selected["guid"] == GUIDS[key] and selected["sourceId"]
                and selected["discipline"] == discipline and selected["authoredCenterline"] is centerline,
                f"{name}: selection did not identify the source occurrence: {selected}")
        picked[name] = selected

    def identity(selected):
        return {key: selected[key] for key in ("objectIndex", "guid", "sourceId", "discipline", "authoredCenterline")}

    require(identity(picked["source-pick"]) == identity(picked["projected-pick"]),
            "Projection changed the selected cable identity")
    require(identity(picked["source-water-pick"]) == identity(picked["projected-water-pick"]),
            "Projection changed the selected water route identity")
    expected_position = point_on_segment(WATER, WATER_PICK_FRACTION)
    water_picks = {}
    for name, projection in (("source-water-pick", SOURCE), ("projected-water-pick", PROJECTED)):
        state = check_state(name, routes(electrical=False, projection=projection))
        require((state["plumbingSegments"], state["electricalSegments"]) == (2, 0),
                f"{name}: wrong route draws during sloped pick: {state}")
        position = picked[name].get("worldPosition")
        require(isinstance(position, list) and len(position) == 3
                and all(type(value) in (int, float) and math.isfinite(value) for value in position),
                f"{name}: the route pick did not publish a finite world anchor: {picked[name]}")
        np.testing.assert_allclose(position, expected_position, atol=2e-5, rtol=0.,
                                   err_msg=f"{name}: the pick lost the authored sloped route position")
        fraction = (position[0] - WATER[0][0]) / (WATER[1][0] - WATER[0][0])
        require(abs(fraction - WATER_PICK_FRACTION) < 4e-6,
                f"{name}: the route pick changed the selected interpolation: {fraction}")
        water_picks[name] = dict(worldPosition=position, fraction=fraction)
    report["pickedOccurrences"] = picked
    report["slopedWaterPick"] = dict(expectedWorldPosition=expected_position, fraction=WATER_PICK_FRACTION,
                                     picks=water_picks)

    report["restoredViewpoint"] = check_viewpoint()
    return report


def check_overview(captures):
    import numpy as np

    left, top, right, bottom = OVERVIEW_LIT
    x = (np.arange(WIDTH) + .5) / WIDTH
    y = (np.arange(HEIGHT) + .5) / HEIGHT
    tile = ((top <= y) & (y < bottom))[:, None] & ((left <= x) & (x < right))[None, :]
    matrix = captures[OVERVIEW_ENGINES[0], "off"][1]
    for label, (_, other, _) in captures.items():
        require(np.array_equal(matrix, other), f"{label}: the calibrated Overview camera changed")
    report = {}
    picks = overview_picks()
    for technique in OVERVIEW_ENGINES:
        before, _, off = captures[technique, "off"]
        after, _, on = captures[technique, "both"]
        require(not off["serviceRoutes"]["enabled"] and on["serviceRoutes"]["enabled"]
                and on["serviceRoutes"]["projection"] == SOURCE,
                f"{technique}: wrong Overview overlay state")
        require("selected" not in on["serviceRoutes"], f"{technique}: Overview visibility capture retained a selection")
        colors = {discipline: int(stroke_mask(before, after, discipline)[tile].sum())
                  for discipline in ("plumbing", "electrical")}
        require(min(colors.values()) >= 20, f"{technique}: Overview Lit tile lost service-route linework: {colors}")
        np.testing.assert_array_equal(after[~tile], before[~tile],
                                      err_msg=f"{technique}: service-route overlay changed pixels outside Overview Lit")
        require((on["serviceRoutes"]["plumbingSegments"], on["serviceRoutes"]["electricalSegments"]) == (2, 1),
                f"{technique}: Overview route draws did not include both disciplines")

        projected = captures[technique, "full-viewport"][0]
        projected_ink = stroke_mask(before, projected, "electrical")
        column, row = picks["lit-tile"]
        ink_near_pick = int(projected_ink[row-3:row+4, column-3:column+4].sum())
        require(ink_near_pick > 0, f"{technique}: {picks['lit-tile']} does not point to visible projected cable ink")

        selection = {}
        for label, pixel in picks.items():
            _, _, metadata = captures[technique, label]
            state = metadata["serviceRoutes"]
            require(state["enabled"] and state["projection"] == PROJECTED
                    and (state["plumbingSegments"], state["electricalSegments"]) == (0, 1),
                    f"{technique}/{label}: projected Overview cable was unavailable: {state}")
            selected = state.get("selected")
            if label == "lit-tile":
                require(selected and selected["guid"] == GUIDS["cable"] and selected["sourceId"]
                        and selected["discipline"] == "electrical" and selected["authoredCenterline"],
                        f"{technique}/{label}: {pixel} did not select the authored cable: {selected}")
            else:
                require(selected is None, f"{technique}/{label}: {pixel} picked a service outside Lit: {selected}")
            selection[label] = dict(pixel=pixel, selected=selected)
        report[technique] = dict(litTilePixels=colors, projectedPixelsNearPick=ink_near_pick, picks=selection)
    return report


def run_lane(renderer, output, model, camera, technique, side, report, *, layer_dir, generate_only, cache_dir,
             overview=False, viewpoint_only=False):
    reference = technique in ("path-tracing", "ray-tracing")
    full = not side and not reference
    name = "overview-front" if overview else technique + ("-right" if side else "-front")
    lane = output / name
    lane.mkdir()
    sequence, target, log = lane / "events.json", lane / "routes.png", lane / "renderer.log"
    samples = (write_overview_sequence(sequence) if overview else
               write_sequence(sequence, full=full, viewpoint_only=viewpoint_only))
    command = [str(renderer), "--model", str(camera), "--gltf-camera-node", "2" if side else "1",
               "--bim-model", str(model), "--import-scale", "1", "--hidden", "--validation",
               "--width", str(WIDTH), "--height", str(HEIGHT), "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi",
               "--render-technique", technique, "--display-mode", "overview" if overview else "lit",
               "--tone-map", "neutral", "--exposure", "1",
               "--sky", "plain", "--sky-horizon", ".15", ".15", ".15", "--directional-intensity", "4",
               "--directional-direction", "-.2", "-.25", "-1", "--environment-intensity", ".5",
               "--fixed-dt", ".016666667", "--capture-sequence", str(sequence), "--screenshot", str(target),
               "--screenshot-viewport"]
    if reference:
        command.extend(("--path-samples", "1", "--path-spp", "1", "--path-bounces", "3",
                        "--native-ray-cache-dir", str(cache_dir or output / "native-cache")))
    else:
        command.append("--no-ray-query")
    save(lane / "command.json", command)
    record = dict(command=command, log=str(log))
    report["lanes"][name] = record
    if generate_only:
        return
    environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer")
    if layer_dir:
        environment["VK_LAYER_PATH"] = str(layer_dir)
    with log.open("w", encoding="utf-8") as stream:
        process = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                                 timeout=420 if reference else 220,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), env=environment)
    record["exitCode"] = process.returncode
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(messages)
            and 'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Vulkan capture failed: {log}")
    if overview:
        captures = {label: read_capture(sample_path(target, frame, max(samples.values())), model, label[0], False,
                                        overview=True) for label, frame in samples.items()}
        record["measurements"] = check_overview(captures)
        print(f"{name}: both raster engines confined route pixels and picking to the Lit tile", flush=True)
    else:
        captures = {label: read_capture(sample_path(target, frame, max(samples.values())), model, technique, side)
                    for label, frame in samples.items()}
        record["measurements"] = check_capture_set(captures, full=full, viewpoint_only=viewpoint_only)
        print(f"{name}: authored elevations, slope, discipline controls, and represented mesh verified", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--managed-output", action="store_true")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--reference-only", choices=("path-tracing", "ray-tracing"))
    focused.add_argument("--overview-only", action="store_true", help="Run the live two-engine Overview lane")
    focused.add_argument("--viewpoint-only", action="store_true", help="Run only the Forward BIM viewpoint restore cases")
    parser.add_argument("--native-ray-cache-dir", type=Path)
    args = parser.parse_args()
    if not args.generate_only and os.environ.get(OPT_IN) != "1":
        print(f"SKIP: set {OPT_IN}=1 to run GPU captures")
        return 77
    renderer, output = args.renderer.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=args.managed_output)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output)).resolve()
    print(f"Captures: {output}", flush=True)
    model, camera = output / "service-routes.ifc", output / "calibrated-cameras.gltf"
    write_ifc(model)
    write_camera(camera)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="utf-8")
    report = dict(passed=False, generatedOnly=args.generate_only, lanes={})
    if not args.generate_only:
        report["rendererSha256"] = hashlib.sha256(renderer.read_bytes()).hexdigest()
    lanes = ((args.reference_only or "forward-raster", False),) if args.reference_only or args.viewpoint_only else (
        ("forward-raster", False), ("deferred-raster", False),
        ("deferred-raster", True), ("forward-raster", True))
    cache_dir = args.native_ray_cache_dir.resolve() if args.native_ray_cache_dir else None
    try:
        if not args.overview_only:
            for technique, side in lanes:
                run_lane(renderer, output, model, camera, technique, side, report,
                         layer_dir=args.layer_dir, generate_only=args.generate_only, cache_dir=cache_dir,
                         viewpoint_only=args.viewpoint_only)
        if not args.reference_only and not args.viewpoint_only:
            run_lane(renderer, output, model, camera, OVERVIEW_ENGINES[0], False, report,
                     layer_dir=args.layer_dir, generate_only=args.generate_only, cache_dir=cache_dir, overview=True)
        report["passed"] = not args.generate_only
    finally:
        save(output / "results.json", report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
