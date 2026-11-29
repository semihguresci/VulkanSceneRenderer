"""Compare raster glass against a closed parallel slab and its analytic ray offset."""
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
from frame_resource_initialization_runtime_regression import TECHNIQUES, capture_command, require
from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_environment, layer_files, verify_layers


WIDTH, HEIGHT = 512, 448
YMAG = 2.4
XMAG = YMAG * WIDTH / HEIGHT
PIXELS_PER_UNIT = HEIGHT / (2 * YMAG)
ANGLE = math.radians(43)
GRAZING = math.radians(72)
IOR = 1.5
THICKNESS = 1.05
SHORT_THICKNESS = .24
BACK = -3.4
EDGE_OFFSET = .40
EDGE_MARKER = -XMAG + .22
BLUE = .42
ABSORPTION_COLOR = (.9, .75, .5)
ROW = dict(smooth=1.92, thin=1.28, short=.64, long=0., rough=-.64, foreground=-1.28, legacy=-1.92)
REFERENCE_SAMPLES = 64
GPU_OPT_IN = "CONTAINER_RUN_GPU_RASTER_SCENE_REFRACTION"


def projected_offset(thickness=THICKNESS, incidence=ANGLE):
    inside = math.asin(math.sin(incidence) / IOR)
    return math.cos(incidence) * thickness * (math.tan(incidence) - math.tan(inside))


def write_fixture(output):
    asset = Asset()
    root = asset.model
    root["nodes"] = []
    root["scenes"][0]["nodes"] = []

    def material(**fields):
        root["materials"].append(fields)
        return len(root["materials"]) - 1

    def emitter(color):
        return material(emissiveFactor=list(color),
                        pbrMetallicRoughness=dict(baseColorFactor=[0, 0, 0, 1], metallicFactor=0),
                        extensions={"KHR_materials_specular": dict(specularFactor=0)})

    def glass(thickness, *, roughness=0, attenuation=(1, 1, 1)):
        extensions = {
            "KHR_materials_transmission": dict(transmissionFactor=1),
            "KHR_materials_ior": dict(ior=IOR),
        }
        if thickness > 0:
            extensions["KHR_materials_volume"] = dict(
                thicknessFactor=thickness, attenuationDistance=1., attenuationColor=list(attenuation))
        return material(pbrMetallicRoughness=dict(baseColorFactor=[1, 1, 1, 1],
                                                 metallicFactor=0, roughnessFactor=roughness),
                        extensions=extensions)

    def quad(a, b, c, d, normal, mat):
        return dict(
            attributes=dict(POSITION=asset.accessor("VEC3", [a, b, c, d]),
                            NORMAL=asset.accessor("VEC3", [normal] * 4)),
            indices=asset.accessor("SCALAR", [0, 1, 2, 0, 2, 3], 5123, indices=True),
            material=mat)

    def front_quad(x0, x1, y0, y1, z, mat):
        return quad((x0, y0, z), (x1, y0, z), (x1, y1, z), (x0, y1, z), (0, 0, 1), mat)

    def mesh(name, primitives, *, scene_root=True):
        root["meshes"].append(dict(primitives=primitives))
        root["nodes"].append(dict(name=name, mesh=len(root["meshes"]) - 1))
        result = len(root["nodes"]) - 1
        if scene_root:
            root["scenes"][0]["nodes"].append(result)
        return result

    def solid(name, y, thickness, mat):
        x0, x1, y0, y1, f, b = -9., 9., y - .27, y + .27, 0., -thickness
        # Separate face normals, shared geometric corners, outward CCW winding.
        # Rear and side walls are present even though raster sees the front face.
        faces = [front_quad(x0, x1, y0, y1, f, mat),
                 quad((x1, y0, b), (x0, y0, b), (x0, y1, b), (x1, y1, b), (0, 0, -1), mat),
                 quad((x1, y0, f), (x1, y0, b), (x1, y1, b), (x1, y1, f), (1, 0, 0), mat),
                 quad((x0, y0, b), (x0, y0, f), (x0, y1, f), (x0, y1, b), (-1, 0, 0), mat),
                 quad((x0, y1, f), (x1, y1, f), (x1, y1, b), (x0, y1, b), (0, 1, 0), mat),
                 quad((x0, y0, b), (x1, y0, b), (x1, y0, f), (x0, y0, f), (0, -1, 0), mat)]
        return mesh(name, faces, scene_root=False)

    def camera(name, angle, pan=0.):
        c, s = math.cos(angle), math.sin(angle)
        root.setdefault("cameras", []).append(dict(type="orthographic", orthographic=dict(
            xmag=XMAG, ymag=YMAG, znear=.1, zfar=100)))
        # glTF stores matrices column-major. Local -Z faces the slab at z=0.
        matrix = [c, 0, s, 0, 0, 1, 0, 0, -s, 0, c, 0,
                  -12 * s + pan * c, 0, 12 * c + pan * s, 1]
        result = len(root["nodes"])
        root["nodes"].append(dict(name=name, camera=len(root["cameras"]) - 1, matrix=matrix))
        root["scenes"][0]["nodes"].append(result)
        return result

    cameras = dict(main=camera("Main orthographic", ANGLE),
                   edge=camera("Pan past source edge", ANGLE, EDGE_OFFSET),
                   normal=camera("Normal incidence", 0.),
                   grazing=camera("Grazing incidence", GRAZING))

    # The blue channel is constant for Beer and Fresnel measurements. Red
    # locates isolated markers, green provides a high-frequency blur witness.
    c, s = math.cos(ANGLE), math.sin(ANGLE)
    backing_materials = {(red, green): emitter((red, green, BLUE))
                         for red in (.025, .92) for green in (.05, .75)}
    marker_centers = (0., EDGE_MARKER, XMAG - .19)
    marker_half_width = .066
    boundaries = {-20., 20.}
    boundaries.update(i * .080 for i in range(-58, 59))
    for center in marker_centers:
        boundaries.update((center - marker_half_width, center + marker_half_width))
    boundaries = sorted(boundaries)
    backing = []
    for a, b in zip(boundaries, boundaries[1:]):
        u = (a + b) / 2
        red = .92 if any(abs(u - center) < marker_half_width for center in marker_centers) else .025
        green = .75 if abs(u) < 4.65 and math.floor(u / .080) % 2 else .05
        backing.append(front_quad((a - s * BACK) / c, (b - s * BACK) / c,
                                  -2.6, 2.6, BACK, backing_materials[red, green]))
    mesh("Opaque scene-linear backing radiance", backing)

    alpha_color = (.12, .8, .23)
    alpha = material(alphaMode="BLEND",
                     pbrMetallicRoughness=dict(baseColorFactor=[*alpha_color, .36]),
                     extensions={"KHR_materials_unlit": {}})
    diag_y = ROW["smooth"]
    z = .3
    # Same front alpha surface as the later overlay. Its source is inserted
    # before the slab and is single-sided; the alternate uses the final
    # no-cull draw route. Visibility selects exactly one submission order.
    alpha_before = mesh("Front alpha submitted before glass", [
        front_quad((-.6 - s * z) / c, (.6 - s * z) / c, diag_y - .19, diag_y + .19, z, alpha)])

    smooth = glass(THICKNESS)
    panels = [solid("Closed smooth slab", ROW["smooth"], THICKNESS, smooth)]
    thin_y = ROW["thin"]
    panels.append(mesh("Thin glazing", [front_quad(-9, 9, thin_y - .27, thin_y + .27, 0, glass(0))],
                       scene_root=False))
    panels.append(solid("Closed short absorption path", ROW["short"], SHORT_THICKNESS,
                        glass(SHORT_THICKNESS, attenuation=ABSORPTION_COLOR)))
    panels.append(solid("Closed long absorption path", ROW["long"], THICKNESS,
                        glass(THICKNESS, attenuation=ABSORPTION_COLOR)))
    panels.append(solid("Closed rough slab", ROW["rough"], THICKNESS, glass(THICKNESS, roughness=.20)))
    panels.append(solid("Closed foreground rejection slab", ROW["foreground"], THICKNESS, smooth))
    panel_root = len(root["nodes"])
    root["nodes"].append(dict(name="Dielectric test slabs", children=panels))
    root["scenes"][0]["nodes"].append(panel_root)

    near = emitter((1., .02, .02))
    y = ROW["foreground"]
    # In the main camera this lies over u=0 in front of the glass. A through
    # ray near u=offset seeks the white-backed red marker hidden by this strip.
    z = .8
    foreground = mesh("Near occluder blocks the looked-up pixel", [
        front_quad((-.080 - s * z) / c, (.080 - s * z) / c, y - .22, y + .22, z, near)])

    diagonal_material = emitter((1., .08, .04))
    # Large color contrast and a diagonal produce partial native sample coverage.
    diag = quad((-.50, diag_y - .20, z), (-.03, diag_y - .20, z),
                (-.03, diag_y + .19, z), (-.03, diag_y + .19, z), (0, 0, 1), diagonal_material)
    diag["indices"] = asset.accessor("SCALAR", [0, 1, 2], 5123, indices=True)
    # Position the diagonal at a stable projected location away from marker ROIs.
    coverage = mesh("Near opaque MSAA diagonal", [diag])
    root["nodes"][coverage]["translation"] = [1.25, 0, 0]

    zero_alpha = material(alphaMode="BLEND",
                          pbrMetallicRoughness=dict(baseColorFactor=[*alpha_color, .36]),
                          extensions={"KHR_materials_unlit": {}, "KHR_materials_transmission": dict(transmissionFactor=0)})
    zero_opaque = emitter((.17, .77, .13))
    root["materials"][zero_opaque]["extensions"]["KHR_materials_transmission"] = dict(transmissionFactor=0)
    z = .3
    y = ROW["legacy"]
    ranges = [(-1.65, -1.05, alpha), (-.35, .25, zero_alpha), (.95, 1.55, zero_opaque)]
    mesh("Legacy alpha and zero optical transmission", [
        front_quad((lo - s * z) / c, (hi - s * z) / c, y - .23, y + .23, z, mat)
        for lo, hi, mat in ranges])
    # The same alpha pane can be layered over the refracted opaque scene.
    alpha_after = material(**root["materials"][alpha], doubleSided=True)
    alpha_overlay = mesh("Legacy alpha overlay in front of solid glass", [
        front_quad((-.6 - s * z) / c, (.6 - s * z) / c, diag_y - .19, diag_y + .19, z, alpha_after)])

    black = material(pbrMetallicRoughness=dict(baseColorFactor=[0, 0, 0, 1]),
                     extensions={"KHR_materials_unlit": {}})
    dark_backing = mesh("Opaque black reflection control", [
        front_quad(-25, 25, diag_y - .27, diag_y + .27, BACK + .05, black)])

    root["extensionsUsed"] = sorted({key for mat in root["materials"] for key in mat.get("extensions", {})})
    model = output / "parallel-glass.gltf"
    asset.write(model)
    # Flat RGBE scanlines are used for widths below eight. Every texel is
    # linear RGB (1, 1, 1) so rotating the view introduces no lighting change.
    (output / "constant-environment.hdr").write_bytes(
        b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 4\n" + bytes([128, 128, 128, 129]) * 8)
    return model, dict(cameras=cameras, glass=panel_root, foreground=foreground,
                       coverage=coverage, alpha=alpha_overlay, alphaBefore=alpha_before, darkBacking=dark_backing)


def write_sequence(output, nodes, reference=False):
    frames, events = {}, []
    frame = 1

    def event(**changes):
        nonlocal frame
        events.append(dict(frame=frame, **changes))
        frame += 1

    def camera(name):
        event(cameraSelection=dict(sourceNode=nodes["cameras"][name]))

    def visible(name, state):
        event(nodeFlags=dict(sourceNode=nodes[name], visible=state))

    def sample(name, settle=1):
        nonlocal frame
        frame += settle
        frames[name] = frame
        frame += 1

    camera("main")
    visible("alpha", False)
    visible("alphaBefore", False)
    visible("coverage", False)
    visible("foreground", False)
    visible("darkBacking", False)
    if reference:
        sample("reference", settle=6)
    else:
        for samples in (1, 4):
            suffix = str(samples)
            if samples == 4:
                event(samples=4)
            # The new swapchain's initial OIT pool may grow after it receives
            # the first completed 4× frames. Do not sample during this feedback.
            sample("clear-glass" + suffix, settle=8 if samples == 4 else 1)
            visible("glass", False)
            sample("no-glass" + suffix)
            visible("coverage", True)
            sample("coverage-only" + suffix)
            visible("glass", True)
            sample("coverage-glass" + suffix)
            visible("coverage", False)
            visible("alpha", True)
            sample("alpha-glass" + suffix)
            visible("alpha", False)
            visible("alphaBefore", True)
            sample("alpha-reordered" + suffix)
            visible("alphaBefore", False)
            visible("alpha", True)
            visible("glass", False)
            sample("alpha-only" + suffix)
            visible("alpha", False)
            visible("glass", True)
            visible("foreground", True)
            sample("foreground" + suffix)
            visible("foreground", False)
        camera("edge")
        sample("edge4")
        camera("normal")
        sample("normal4")
        camera("grazing")
        sample("grazing4")
        event(environment=str(output / "constant-environment.hdr"), environmentAsync=False)
        visible("darkBacking", True)
        sample("reflected-grazing4", settle=4)
        camera("normal")
        sample("reflected-normal4")
        visible("glass", False)
        sample("dark-control4")
    sequence = output / ("reference.sequence.json" if reference else "raster.sequence.json")
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()),
                                        sampleFrames=list(frames.values()), events=events), indent=2),
                        encoding="utf-8")
    return sequence, frames


def file_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def launch(renderer, model, sequence, base, technique, env, row):
    command = capture_command(renderer, model, sequence, base.with_suffix(".exr"), technique)
    for option, value in (("--width", WIDTH), ("--height", HEIGHT), ("--directional-intensity", 0)):
        command[command.index(option) + 1] = str(value)
    if technique == "path-tracing":
        command.remove("--no-ray-query")
        command.extend(("--path-spp", "16", "--path-samples", str(REFERENCE_SAMPLES), "--path-bounces", "12"))
    else:
        # The initial procedural sky is black; the last three captures switch
        # to the known constant HDR without opening a second Vulkan app.
        command[command.index("--environment-intensity") + 1] = "1"
    log = base.with_suffix(".log")
    row.update(command=command, log=str(log))
    with log.open("w", encoding="utf-8") as stream:
        child = subprocess.run(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=360, env=env, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log_text = log.read_text(encoding="utf-8", errors="replace")
    require(child.returncode == 0 and not validation_log_error(log_text), f"{technique} capture failed: {log}")
    return log_text


def read_captures(base, frames, technique, row, *, legacy=False):
    import cv2
    import numpy as np

    captures = {}
    row["captures"] = {}
    for label, frame in frames.items():
        stem = base if frame == max(frames.values()) else Path(f"{base}.frame-{frame:04d}")
        image = Path(f"{stem}.exr")
        state = json.loads(Path(f"{stem}.telemetry.json").read_bytes())
        receipt = json.loads(Path(f"{image}.capture.json").read_bytes())
        rgb = cv2.imdecode(np.frombuffer(image.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
        require(rgb is not None and rgb.dtype == np.float32 and rgb.shape == (HEIGHT, WIDTH, 3)
                and np.isfinite(rgb).all(), f"Invalid EXR for {technique} {label}: {image}")
        passes = {entry["name"] for entry in state["passes"] if entry["active"]}
        projection = state["camera"]["unjitteredViewProjColumns"]
        require(state["technique"] == technique and state["validationEnabled"]
                and [column[3] for column in projection] == [0, 0, 0, 1],
                f"Wrong technique or orthographic camera in {technique} {label}: {projection}")
        require((receipt["width"], receipt["height"], receipt["colorSpace"], receipt["includesUi"])
                == (WIDTH, HEIGHT, "linear-sRGB", False) and not receipt["exposureApplied"]
                and not receipt["toneMappingApplied"], f"Not raw scene-linear radiance: {image}")
        if technique == "path-tracing":
            path = state["referencePath"]
            require(path["active"] and path["attemptedSamples"] == REFERENCE_SAMPLES
                    and path["rejectedSamples"] == 0 and path["unsupportedSamples"] == 0,
                    f"Closed-slab path reference failed: {path}")
            require(receipt["referencePath"]["attemptedSamplesPerPixel"] == REFERENCE_SAMPLES,
                    f"Wrong path sample count: {image}")
        else:
            samples = int(label[-1])
            require(state["msaaSamples"] == samples and not state["taa"]["enabled"]
                    and {"OitClear", "OitResolve"} <= passes and not state["oit"]["overflowed"],
                    f"Invalid {technique} {label} sample/OIT state: {state['oit']}")
            require(receipt["source"] == "raster-scene-composite", f"Wrong raster EXR source: {image}")
            refraction = {"SceneRefractionSnapshot", "BimReflectionDisplayOverlays"}
            if legacy:
                require(not passes.intersection(refraction), f"Legacy capture unexpectedly ran refraction: {image}")
            elif not label.startswith(("no-glass", "coverage-only", "alpha-only", "dark-control")):
                require(refraction <= passes, f"{technique} {label} did not run both refraction and post-snapshot transparency")
            if label.startswith(("reflected-", "dark-control")):
                require(Path(state["environment"]["hdrPath"]).name == "constant-environment.hdr"
                        and not state["environment"]["loading"] and not state["environment"]["generating"],
                        f"{technique} {label} did not finish loading the constant environment")
        row["captures"][label] = dict(image=str(image), frame=frame, activePasses=sorted(passes),
                                      projection=projection, samples=state["msaaSamples"],
                                      revision=state["build"]["revision"], sha256=file_hash(image))
        captures[label] = rgb[:, :, ::-1]
    return captures


def pixel_x(u):
    return WIDTH / 2 + u * PIXELS_PER_UNIT


def pixel_y(y):
    return HEIGHT / 2 - y * PIXELS_PER_UNIT


def window(image, panel, u0, u1, half_rows=8):
    y = round(pixel_y(ROW[panel]))
    a = max(0, round(pixel_x(u0)))
    b = min(WIDTH, round(pixel_x(u1)))
    return image[y - half_rows:y + half_rows, a:b]


def marker_x(image, panel):
    import numpy as np

    a, b = round(pixel_x(-.32)), round(pixel_x(.74))
    profile = window(image, panel, -.32, .74)[:, :, 0].mean(axis=0)
    low, high = float(np.quantile(profile, .2)), float(profile.max())
    require(high - low > .16, f"{panel} marker has too little contrast: peak {high}, background {low}")
    weights = np.maximum(profile - (low + .35 * (high - low)), 0)
    return float(np.average(np.arange(a, b) + .5, weights=weights))


def analyze_reference(captures, result):
    image = captures["reference"]
    offset = marker_x(image, "smooth") - marker_x(image, "thin")
    expected = projected_offset() * PIXELS_PER_UNIT
    absorption = float(window(image, "long", -.35, .35)[:, :, 2].mean()
                       / window(image, "short", -.35, .35)[:, :, 2].mean())
    inside_cosine = math.cos(math.asin(math.sin(ANGLE) / IOR))
    beer = ABSORPTION_COLOR[2] ** ((THICKNESS - SHORT_THICKNESS) / inside_cosine)
    result.update(markerOffsetPixels=offset, expectedOffsetPixels=expected,
                  longToShortBlue=absorption, expectedBeerBlue=beer)
    require(abs(offset - expected) <= 2.2 and abs(absorption - beer) <= .05,
            f"Path tracer did not reproduce the authored parallel slab: {result}")
    return offset


def analyze_raster(captures, result, technique, reference_offset, legacy):
    import numpy as np

    expected_shift = projected_offset()
    expected_pixels = expected_shift * PIXELS_PER_UNIT
    inside_cosine = math.cos(math.asin(math.sin(ANGLE) / IOR))
    expected_beer = ABSORPTION_COLOR[2] ** ((THICKNESS - SHORT_THICKNESS) / inside_cosine)
    sample_results = result["sampleCounts"] = {}
    for samples in (1, 4):
        sample = sample_results[str(samples)] = {}
        clear, control, only_coverage, covered, layered, only_alpha, foreground = (
            captures[name + str(samples)] for name in
            ("clear-glass", "no-glass", "coverage-only", "coverage-glass", "alpha-glass", "alpha-only", "foreground"))
        base = marker_x(control, "smooth")
        shift = marker_x(clear, "smooth") - base
        thin_shift = marker_x(clear, "thin") - marker_x(control, "thin")
        long_blue = float(window(clear, "long", -.35, .35)[:, :, 2].mean())
        short_blue = float(window(clear, "short", -.35, .35)[:, :, 2].mean())
        transmission = float(window(clear, "thin", -.35, .35)[:, :, 2].mean()) / BLUE
        require(short_blue > .10, f"{technique} {samples}× absorption control has no transmitted radiance")

        def contrast(panel):
            values = window(clear, panel, -.60, .60).mean(axis=0)
            return float(values[:, 1].std() / max(float(values[:, 2].mean()), 1e-6))

        smooth_contrast, rough_contrast = contrast("smooth"), contrast("rough")
        require(smooth_contrast > .25, f"{technique} {samples}× smooth pane lost the green stripe control")
        sample.update(opaqueMarkerX=base, thickOffsetPixels=shift, thinOffsetPixels=thin_shift,
                      longToShortBlue=long_blue / short_blue, thinTransmission=transmission,
                      smoothGreenContrast=smooth_contrast, roughGreenContrast=rough_contrast)

        # Alpha-only/zero optical transmission must continue to blend with the
        # original scene. A front alpha node also blends over the refracted ray.
        alpha = .36
        for low, high in ((-1.60, -1.10), (-.30, .20)):
            alpha_region = window(only_alpha, "legacy", low, high)
            uncomposited = np.array([.12, .8, .23]) * alpha
            # The backing has only two possible green levels. Blue is constant
            # and exactly known, independent of subpixel stripe coverage.
            expected_blue = uncomposited[2] + (1 - alpha) * BLUE
            np.testing.assert_allclose(alpha_region[:, :, 2], expected_blue, atol=.004, rtol=0,
                                       err_msg=f"{technique} {samples}× legacy alpha/zero transmission")
        zero = window(clear, "legacy", 1., 1.5)
        np.testing.assert_allclose(zero, np.broadcast_to((.17, .77, .13), zero.shape), atol=.004, rtol=0,
                                   err_msg=f"{technique} {samples}× opaque zero optical transmission")
        expected_layered = window(only_alpha, "smooth", -.50, .54) + (1. - alpha) * (
            window(clear, "smooth", -.50, .54) - window(control, "smooth", -.50, .54))
        actual_layered = window(layered, "smooth", -.50, .54)
        # Red and blue are flat outside the marker; the green pattern can jump
        # at raster sample positions, so exclude green from this order oracle.
        layer_error = float(np.max(np.abs((actual_layered - expected_layered)[:, :, [0, 2]])))
        sample["alphaOverGlassMaxRedBlueError"] = layer_error
        require(layer_error < .025, f"{technique} {samples}× alpha did not compose over transmitted HDR: {sample}")
        reordered = window(captures["alpha-reordered" + str(samples)], "smooth", -.50, .54)
        order_error = float(np.max(np.abs(reordered - actual_layered)))
        sample["reversedAlphaDrawOrderMaxError"] = order_error
        require(order_error < .002, f"{technique} {samples}× refraction changed with transparent draw order: {sample}")

        near = window(foreground, "foreground", -.038, .038)
        require(float(near[:, :, 0].mean()) > .95 and float(near[:, :, 2].mean()) < .04,
                f"{technique} {samples}× foreground occluder does not cover the traced source location")
        a, b = expected_shift - .03, expected_shift + .03
        unobstructed = window(clear, "foreground", a, b)
        occluded = window(foreground, "foreground", a, b)
        leak_count = int(np.count_nonzero((occluded[:, :, 0] > .78) & (occluded[:, :, 2] < .08)))
        sample.update(occludedRed=float(occluded[:, :, 0].mean()), openRed=float(unobstructed[:, :, 0].mean()),
                      foregroundLeakPixels=leak_count)

        if samples == 4:
            # Inspect the leading half of the foreground triangle, where the
            # horizontally displaced ray cannot hit the triangle itself.
            region = (slice(33, 59), slice(356, 371))
            incoming = control[region][:, :, 0]
            coverage = (only_coverage[region][:, :, 0] - incoming) / (1 - incoming)
            mixed = (coverage > .10) & (coverage < .90)
            count = int(np.count_nonzero(mixed))
            require(count >= 9, f"{technique} 4× opaque edge did not cover a mixture of native samples")
            expected = coverage[mixed] * .04 + (1 - coverage[mixed]) * clear[region][:, :, 2][mixed]
            actual = covered[region][:, :, 2][mixed]
            error = float(np.max(np.abs(actual - expected)))
            sample.update(mixedOpaquePixels=count, maxMsaaBlueCompositeError=error)
            require(error < .025, f"{technique} opaque edge lost glass on uncovered samples: {sample}")

        if legacy:
            require(abs(shift) < 2.0 and abs(shift - reference_offset) > 15.,
                    f"{technique} {samples}× did not reproduce the known no-refraction baseline: {sample}")
        else:
            require(abs(shift - expected_pixels) < 3.5 and abs(shift - reference_offset) < 3.8,
                    f"{technique} {samples}× failed to bend the opaque marker like the closed path-traced slab: {sample}")
            require(abs(thin_shift) < 2.0 and transmission > .80,
                    f"{technique} {samples}× thin glazing incorrectly refracted or darkened the scene: {sample}")
            require(abs(long_blue / short_blue - expected_beer) <= .12,
                    f"{technique} {samples}× Beer absorption did not grow with actual thickness: {sample}")
            require(rough_contrast < smooth_contrast * .87 and
                    float(window(clear, "rough", -.45, .45)[:, :, 2].mean()) > .55 * BLUE,
                    f"{technique} {samples}× rough glass lost radiance instead of blurring it: {sample}")
            require(leak_count == 0 and sample["openRed"] - sample["occludedRed"] > .15,
                    f"{technique} {samples}× leaked foreground color through the refracted ray: {sample}")

    main = captures["clear-glass4"]
    edge = captures["edge4"]
    u = EDGE_MARKER + expected_shift
    before = window(main, "smooth", u - .04, u + .04).mean(axis=(0, 1))
    after = window(edge, "smooth", u - EDGE_OFFSET - .04, u - EDGE_OFFSET + .04).mean(axis=(0, 1))
    normal = float(window(captures["normal4"], "smooth", -.30, .30)[:, :, 2].mean())
    grazing = float(window(captures["grazing4"], "smooth", -.30, .30)[:, :, 2].mean())
    result.update(edgeBefore=before.tolist(), edgeAfter=after.tolist(), normalBlue=normal, grazingBlue=grazing)
    if not legacy:
        require(float(before[0]) > .52 and float(after[0]) < .32 and float(after[2]) < .8 * float(before[2]),
                f"{technique} camera pan did not switch the offscreen source to its environment fallback: {result}")
        require(normal > .34 and grazing < .91 * normal,
                f"{technique} grazing glass did not reflect more and transmit less: {result}")
    dark = float(window(captures["dark-control4"], "smooth", -.3, .3).mean())
    reflected_normal = float(window(captures["reflected-normal4"], "smooth", -.3, .3).mean()) - dark
    reflected_grazing = float(window(captures["reflected-grazing4"], "smooth", -.3, .3).mean()) - dark
    result.update(darkBacking=dark, reflectedNormal=reflected_normal, reflectedGrazing=reflected_grazing)
    require(dark < .004, f"{technique} reflection control did not have an opaque black backing: {result}")
    if not legacy:
        require(reflected_normal > .008 and reflected_grazing > reflected_normal + .015,
                f"{technique} constant environment did not produce brighter reflection at grazing incidence: {result}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--validation-layer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--managed-output", action="store_true",
                        help="Write to a fresh run directory under the output path.")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--expect-legacy", action="store_true",
                        help="Verify the known no-displacement baseline rather than the fixed renderer.")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix="run-", dir=output))
    model, nodes = write_fixture(output)
    raster = write_sequence(output, nodes)
    reference = write_sequence(output, nodes, reference=True)
    report = dict(passed=False, fixture=str(model), nodes=nodes, expectedOffsetPixels=projected_offset() * PIXELS_PER_UNIT,
                  expectLegacy=args.expect_legacy, runs={})
    if args.generate_only:
        (output / "results.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(model)
        return
    require(os.environ.get(GPU_OPT_IN) == "1", f"Set {GPU_OPT_IN}=1 to run the native Vulkan regression")
    require(args.renderer is not None and args.validation_layer is not None,
            "--renderer and --validation-layer are required for GPU captures")
    renderer, validation = args.renderer.resolve(), args.validation_layer.resolve()
    report["executableSha256"] = file_hash(renderer)
    library, report["validationLayer"] = layer_files(validation, VALIDATION)
    env = layer_environment(output, {}, validation, None)
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    try:
        reference_offset = None
        for technique in ("path-tracing", *TECHNIQUES):
            sequence, frames = reference if technique == "path-tracing" else raster
            base = output / technique
            row = report["runs"][technique] = {}
            log_text = launch(renderer, model, sequence, base, technique, env, row)
            verify_layers(log_text, library, None)
            captures = read_captures(base, frames, technique, row, legacy=args.expect_legacy)
            results = row["comparison"] = {}
            if technique == "path-tracing":
                reference_offset = analyze_reference(captures, results)
            else:
                analyze_raster(captures, results, technique, reference_offset, args.expect_legacy)
        require(file_hash(renderer) == report["executableSha256"], "Renderer changed during GPU captures")
        report["passed"] = True
        print(f"PASS raster scene refraction ({output})")
    finally:
        (output / "results.json").write_text(json.dumps(report, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
