"""Compare direct point-light ReSTIR modes against converged linear references."""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
from pathlib import Path
import random
import subprocess

os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
import cv2
import numpy as np

from gltf_extended_materials_runtime_regression import validation_log_error
from reference_scene_convergence_fixtures import Builder


MODES = ("off", "candidates", "temporal", "spatiotemporal")
PHASES = ("initial", "blocker-moved", "light-rig-moved")
SCENES = ("workshop", "gallery")
LIGHT_EXTENSION = "KHR_lights_punctual"
FOV = 46.0
REFERENCE_SEEDS = (104729, 130363)
CAPTURE_SEED = 23


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def group(builder, first, label):
    graph = builder.model
    children = list(range(first, len(graph["nodes"])))
    roots = graph["scenes"][0]["nodes"]
    roots[:] = [node for node in roots if node not in children]
    root = len(graph["nodes"])
    roots.append(root)
    graph["nodes"].append(dict(name=label, children=children))
    return root


def original_room(name):
    gallery = name == "gallery"
    width, height, depth = (4.6, 2.2, 5.2) if gallery else (4.0, 2.3, 5.0)
    builder = Builder(f"ReSTIR {name}")
    model = builder.model
    plaster = builder.material("matte plaster", (.66, .64, .59), roughness=.87)
    flank = builder.material("side finish", (.48, .57, .63) if gallery else (.55, .28, .17), roughness=.72)
    floor = builder.material("floor concrete", (.44, .48, .50), roughness=.74)
    fixture = builder.material("display surface", (.41, .18, .16) if gallery else (.18, .37, .45), roughness=.69)
    blocker = builder.material("precisely tracked screen", (.26, .27, .25), roughness=.86)
    builder.room((width, height, depth), plaster, flank, plaster)
    builder.quad("raised-floor", (0, -height + .015, 0), (width, 0, 0), (0, 0, -depth), floor)
    if gallery:
        for i, x in enumerate((-3.05, 2.95)):
            builder.box(f"alcove-divider-{i}", (x, -.2, -3.2), (.22, 1.98, 1.25), plaster)
        builder.box("long-display", (.65, -1.88, -3.9), (1.25, .30, .65), fixture)
        builder.box("shadow-stop", (-1.9, 1.42, -4.18), (.72, .19, .45), blocker)
    else:
        for i, x in enumerate((-2.45, 2.27)):
            builder.box(f"solid-bench-{i}", (x, -1.65, -2.35), (.86, .65, .71), fixture, .19 * (-1 if i else 1))
        builder.box("cabinet", (-3.15, -.95, -4.35), (.48, 1.35, .57), fixture)
    centre = (0.06, -.23, -.28) if gallery else (-.18, -.35, -.48)
    half = (.57, 1.25, .26) if gallery else (.61, 1.16, .25)
    translation = (2.12, 0., 0.) if gallery else (2.05, 0., 0.)
    first = len(model["nodes"])
    builder.box("movable-screen-face", centre, half, blocker)
    occluder = group(builder, first, "Movable opaque occluder")

    lights = model["extensions"][LIGHT_EXTENSION]["lights"]
    colours = ((1., .77, .57), (.65, .83, 1.), (.75, 1., .84), (1., .96, .88))
    rng = random.Random(499 if gallery else 485)
    rows, cols = (9, 11) if gallery else (8, 9)

    def light(label, position, intensity, radius, colour):
        lights.append(dict(name=label, type="point", color=colour, intensity=intensity, range=radius))
        node = len(model["nodes"])
        model["nodes"].append(dict(name=label, translation=list(position),
                                   extensions={LIGHT_EXTENSION: dict(light=len(lights) - 1)}))
        model["scenes"][0]["nodes"].append(node)

    for row in range(rows):
        z = -depth * .83 + (2 * depth * .80 * row) / (rows - 1)
        for col in range(cols):
            x = -width * .84 + (2 * width * .84 * col) / (cols - 1)
            jitter = rng.uniform(-.17, .17)
            power = rng.uniform(.26, 2.7) if gallery else rng.uniform(1.0, 5.0)
            if gallery and (row * cols + col) % 17 == 0:
                power *= 19.0
            light(f"Punctual cell {row:02d}-{col:02d}",
                  (x + jitter, height - rng.uniform(.2, 1.55), z - jitter), power,
                  rng.uniform(3.2, 5.9), colours[(row + col) % len(colours)])

    first = len(model["nodes"])
    for index in range(8):
        light(f"Moving rig point {index}", (-1.52 + .42 * index, height - .64, -.75),
              (4.0 if gallery else 6.7) + .42 * index, 5.1, colours[index % len(colours)])
    rig = group(builder, first, "Moving point-light rig")
    rig_move = (1.31, -.34, -.53) if gallery else (-1.36, -.23, -1.22)
    model["asset"]["generator"] = "Container direct-light benchmark fixture"
    model["extras"] = dict(restirBenchmark=name)
    return builder, dict(pointLights=len(lights), movedLights=8, occluderIndex=occluder, rigIndex=rig,
                         rigLightNodes=model["nodes"][rig]["children"],
                         occluderCentre=centre, occluderHalfExtent=half, occluderTranslation=translation,
                         lightRigTranslation=rig_move, cameraPosition=(0., .14, depth - .16),
                         cameraTarget=(0., -.32, -2.6))


def generate_fixtures(root):
    fixtures = {}
    for name in SCENES:
        location = root / name
        location.mkdir()
        builder, inputs = original_room(name)
        initial = location / "initial.gltf"
        builder.asset.write(initial)
        original = read_json(initial)
        assets = {PHASES[0]: initial}
        for phase in PHASES[1:]:
            variant = copy.deepcopy(original)
            variant["nodes"][inputs["occluderIndex"]]["translation"] = inputs["occluderTranslation"]
            if phase == "light-rig-moved":
                variant["nodes"][inputs["rigIndex"]]["translation"] = inputs["lightRigTranslation"]
            path = location / f"{phase}.gltf"
            write_json(path, variant)
            assets[phase] = path
        inputs["assets"] = {phase: dict(path=str(asset), sha256=sha256(asset)) for phase, asset in assets.items()}
        fixtures[name] = inputs
    return fixtures


def affine_translation(offset):
    return [1., 0., 0., 0., 0., 1., 0., 0., 0., 0., 1., 0., *offset, 1.]


def timeline(fixture, phase_length):
    def move(frame, node, offset):
        return dict(frame=frame, nodeTransform=dict(node=dict(sourceNode=node), matrix=affine_translation(offset)))

    last = len(PHASES) * phase_length
    cut = last + 5
    position, target = fixture["cameraPosition"], fixture["cameraTarget"]
    cut_position = (position[0] + 1.4, *position[1:])
    cut_target = (target[0] + 1.4, *target[1:])
    return dict(schemaVersion=1, frames=cut + 3, sampleFrames=list(range(1, last + 1)),
                telemetryFrames=list(range(1, cut + 4)),
                camera=[dict(frame=1, position=position, target=target),
                        dict(frame=cut - 1, position=position, target=target),
                        dict(frame=cut, position=cut_position, target=cut_target)],
                events=[move(phase_length + 1, fixture["occluderIndex"], fixture["occluderTranslation"]),
                        move(2 * phase_length + 1, fixture["rigIndex"], fixture["lightRigTranslation"])])


def artifact(directory, *, frame=None, total=None, sample=None):
    if sample is not None:
        stem = f"result.samples-{sample:08d}"
    elif frame == total:
        stem = "result"
    else:
        stem = f"result.frame-{frame:04d}"
    return directory / stem


def validate_run(log, result):
    contents = log.read_text(encoding="utf-8", errors="replace")
    require(result.returncode == 0 and not validation_log_error(contents), f"Vulkan capture failed: {log}")
    require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in contents and
            'Inserted device layer "VK_LAYER_KHRONOS_validation"' in contents,
            f"No active native validation layer: {log}")


def run_capture(args, work, fixture, model, mode, seed, *, schedule=None, sample_target=None):
    work.mkdir(parents=True)
    command = [str(args.renderer), "--hidden", "--validation", "--no-ui", "--no-taa", "--no-bloom",
               "--screenshot-viewport", "--width", str(args.width), "--height", str(args.height), "--msaa", "1",
               "--fixed-dt", ".016666667", "--model", model, "--import-scale", "1",
               "--render-technique", "path-tracing", "--camera-fov", str(FOV),
               "--camera-position", *map(str, fixture["cameraPosition"]),
               "--camera-target", *map(str, fixture["cameraTarget"]),
               "--environment-intensity", "0", "--directional-intensity", "0",
               "--display-mode", "lit", "--path-bounces", "1", "--path-seed", str(seed),
               "--path-restir", mode, "--screenshot", str(work / "result.exr")]
    if schedule is None:
        command.extend(("--path-spp", str(min(32, sample_target)), "--path-sample-series", str(sample_target)))
    else:
        sequence = work / "sequence.json"
        write_json(sequence, schedule)
        command.extend(("--path-spp", "1", "--path-samples", "65536", "--capture-sequence", str(sequence)))
    write_json(work / "invocation.json", command)
    log = work / "renderer.log"
    with log.open("w", encoding="utf-8") as stream:
        result = subprocess.run(command, cwd=args.renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                                timeout=args.timeout, env=args.environment,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    validate_run(log, result)


def read_capture(base, args):
    state = read_json(Path(f"{base}.telemetry.json"))
    require(state.get("technique") == "path-tracing" and state.get("validationEnabled") is True,
            f"Inline reference capture lacks requested native validation: {base}")
    path = state["referencePath"]
    require(path.get("backend") == "inline-ray-query" and path.get("maxBounces") == 1 and
            path["unsupportedSamples"] == path["rejectedSamples"] == path["fireflyClamp"] == 0 and
            path["display"] == "beauty" and path["oidn"]["quality"] == "off" and
            not path["optix"]["requested"] and not path["dlss"]["active"],
            f"Wrong backend, bounce budget, or path diagnostics: {base}")
    if args.expected_revision:
        require(state["build"]["revision"] == args.expected_revision, f"Unexpected renderer revision: {base}")
    return state


def read_image(base, args):
    file = Path(f"{base}.exr")
    meta = read_json(Path(f"{file}.capture.json"))
    require(meta["colorSpace"] == "linear-sRGB" and not meta["includesUi"]
            and meta["referencePath"]["fireflyClamp"] == 0,
            f"Capture did not use unclamped scene-linear radiance: {file}")
    pixels = cv2.imdecode(np.frombuffer(file.read_bytes(), np.uint8), cv2.IMREAD_UNCHANGED)
    require(pixels is not None and pixels.dtype == np.float32 and pixels.shape == (args.height, args.width, 3) and
            np.isfinite(pixels).all() and (pixels >= 0).all(), f"Invalid scene-linear radiance: {file}")
    return pixels[:, :, ::-1].copy()


def reference_images(args, output, name, fixture):
    references, proof, lights = {}, {}, {}
    for phase in PHASES:
        seeds = []
        for seed in args.reference_seeds:
            path = output / f"{name}-{phase}-{seed}"
            run_capture(args, path, fixture, fixture["assets"][phase]["path"], "off", seed,
                        sample_target=args.reference_samples)
            base = artifact(path, sample=args.reference_samples)
            state = read_capture(base, args)
            meta = read_json(Path(f"{base}.exr.capture.json"))["referencePath"]
            require(state["referencePath"]["attemptedSamples"] == args.reference_samples and
                    state["referencePath"]["seed"] == meta["seed"] == seed and
                    meta["restir"]["requestedMode"] == meta["restir"]["activeMode"] == "off" and
                    meta["acceptedSamplesPerPixel"] == meta["requestedSamplesPerPixel"] == args.reference_samples and
                    not meta["hasDiagnostics"], f"Missing exact independent reference: {base}")
            positions = light_positions(state, fixture)
            require(phase not in lights or lights[phase] == positions,
                    f"Static reference light positions differ between seeds: {name}/{phase}")
            lights[phase] = positions
            seeds.append(read_image(base, args))
        mean = (seeds[0].astype(np.float64) + seeds[1]) * .5
        noise = rmse((seeds[0].astype(np.float64) - seeds[1]) * .5)
        require(float(mean.max()) > 1e-4, f"Unlit benchmark reference: {name}/{phase}")
        references[phase] = mean
        proof[phase] = dict(seeds=list(args.reference_seeds), samplesPerSeed=args.reference_samples,
                            rmsRadiance=rmse(mean), estimatedMeanNoiseRmse=noise)
    return references, proof, lights


def rmse(array):
    return math.sqrt(float(np.square(np.asarray(array, dtype=np.float64)).mean()))


def box_mask(args, fixture, offset):
    forward = np.asarray(fixture["cameraTarget"]) - fixture["cameraPosition"]
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, (0., 1., 0.))
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    rows, columns = np.indices((args.height, args.width))
    slope = math.tan(math.radians(FOV) * .5) * 2. / args.height
    x = (columns + .5 - args.width * .5) * slope
    y = (args.height * .5 - (rows + .5)) * slope
    rays = forward + x[:, :, None] * right + y[:, :, None] * up
    centre = np.asarray(fixture["occluderCentre"]) + offset
    origin = np.asarray(fixture["cameraPosition"])
    lower = centre - fixture["occluderHalfExtent"] - origin
    upper = centre + fixture["occluderHalfExtent"] - origin
    with np.errstate(divide="ignore", invalid="ignore"):
        first, second = lower / rays, upper / rays
    return (np.minimum(first, second).max(axis=2) <= np.maximum(first, second).min(axis=2)) & (
        np.maximum(first, second).min(axis=2) > 0)


def erode(mask):
    padded = np.pad(mask, 1, constant_values=False)
    return np.logical_and.reduce([padded[y:y + mask.shape[0], x:x + mask.shape[1]]
                                  for y in range(3) for x in range(3)])


def native_timing(states, phase_frames):
    graphics, lighting, wire = {}, {}, {}
    for state in states:
        serial = state.get("gpuProfiler", {}).get("recordingSerial")
        for joined in state["frameHistory"]:
            number, epoch = joined["gpuFrameIndex"], joined["gpuRecordingSerial"]
            ms = joined["gpuGraphicsMs"]
            if number is not None and epoch is not None and ms and math.isfinite(ms) and ms > 0:
                graphics[number + 1] = ms
                wire[epoch] = number + 1
        # Match the pass telemetry to the retired recording serial. The image
        # written beside this sidecar may be one or more submit frames later.
        if serial in wire:
            active = next((p for p in state["passes"] if p["name"] == "Lighting" and p["active"] and p["gpuTimed"]), None)
            if active and active["gpuMs"] > 0. and math.isfinite(active["gpuMs"]):
                lighting[wire[serial]] = active["gpuMs"]
    expected = range(1, len(PHASES) * phase_frames + 1)
    for label, recorded in (("graphics", graphics), ("Lighting", lighting)):
        require(all(i in recorded for i in expected),
                f"Incomplete retired {label} timings at {sorted(set(expected) - recorded.keys())}")
    return graphics, lighting


def percentiles(values):
    values = list(values)
    return dict(witnessFrames=len(values), samplesMs=values, p50Ms=float(np.percentile(values, 50)),
                p95Ms=float(np.percentile(values, 95))) if values else None


def light_positions(state, fixture):
    observed = {row["sourceNode"]: row["position"] for row in state["lightEdits"]["lights"]
                if row["type"] == 1 and "sourceNode" in row}
    require(len(observed) == fixture["pointLights"] and set(fixture["rigLightNodes"]).issubset(observed),
            "Imported point light positions are missing from native telemetry")
    return observed


def verify_light_motion(states, fixture, reference_lights, length):
    initial = reference_lights["initial"]
    moved = reference_lights["light-rig-moved"]
    rig_nodes = set(fixture["rigLightNodes"])
    changed = {node for node, position in initial.items() if not np.allclose(position, moved[node], atol=1e-5)}
    require(changed == rig_nodes, "The static reference variants do not move exactly the authored point-light rig")
    for phase in PHASES:
        expected = reference_lights[phase]
        for frame in phase_frames(phase, length):
            actual = light_positions(states[frame - 1], fixture)
            require(all(np.allclose(actual[node], expected[node], atol=1e-5) for node in expected),
                    f"Runtime point lights differ from the static reference at frame {frame}")
    return dict(movedPointLights=len(changed), maxPointLightTranslation=max(
        math.dist(initial[node], moved[node]) for node in rig_nodes))


def run_mode(args, output, name, fixture, mode, reference_lights):
    work = output / f"{name}-{mode}"
    schedule = timeline(fixture, args.phase_frames)
    run_capture(args, work, fixture, fixture["assets"]["initial"]["path"], mode, CAPTURE_SEED, schedule=schedule)
    uses_history = mode in ("temporal", "spatiotemporal")
    states, images = [], {}
    for frame in schedule["telemetryFrames"]:
        base = artifact(work, frame=frame, total=schedule["frames"])
        state = read_capture(base, args)
        restir = state["referencePath"]["restir"]
        require(restir["requestedMode"] == restir["activeMode"] == mode,
                f"Requested ReSTIR mode unavailable for benchmark: {name}/{mode}: {restir}")
        memory_matches = restir["historyBytes"] > 0 if uses_history else restir["historyBytes"] == 0
        require(memory_matches,
                f"Unexpected ReSTIR history allocation for {name}/{mode}: {restir}")
        require(state["lighting"]["pointLightCount"] == fixture["pointLights"]
                and state["lighting"]["directionalIntensity"] == state["lighting"]["environmentIntensity"] == 0,
                f"Native light count differs from the fixture in {name}/{mode}")
        states.append(state)
        if frame in schedule["sampleFrames"]:
            images[frame] = read_image(base, args)
    timings, lighting = native_timing(states, args.phase_frames)
    witness = validate_reuse(states, mode, args.phase_frames, f"{name}/{mode}")
    witness.update(verify_light_motion(states, fixture, reference_lights, args.phase_frames))
    return dict(images=images, states=states, graphics=timings, lighting=lighting, witness=witness)


def validate_reuse(states, mode, length, label):
    history = [state["referencePath"]["restir"] for state in states]
    samples = [state["referencePath"]["attemptedSamples"] for state in states]
    expected = list(range(1, length + 1))
    require(samples[:len(PHASES) * length] == expected * len(PHASES),
            f"The moving scene did not accumulate exactly one sample per pixel between cuts: {label}: {samples}")
    resets = [int(h["historyResets"]) for h in history]
    peaks = {name: max(h["diagnostics"][name] for h in history[:length])
             for name in ("freshCandidates", "temporalAccepted", "temporalRejected", "spatialAccepted",
                          "spatialRejected", "shadowRays", "fallbackSamples", "eligibleSamples")}
    if mode != "off":
        require(peaks["freshCandidates"] > 0 and peaks["shadowRays"] > 0 and peaks["eligibleSamples"] > 0,
                f"No direct-light sampling witnessed: {label}")
    cut = len(PHASES) * length + 5
    require(samples[cut - 1] < samples[cut - 2], f"Camera cut did not reset accumulated radiance: {label}")
    if mode in ("temporal", "spatiotemporal"):
        require(peaks["temporalAccepted"] > 0 and resets[length - 1] == resets[2 * length - 1],
                f"Stable reuse or history across occluder motion failed: {label}")
        require(resets[3 * length - 1] > resets[2 * length - 1],
                f"Moving point lights did not reset reservoirs: {label}")
        require(resets[cut - 1] > resets[cut - 2], f"Camera cut did not reset reservoirs: {label}")
    if mode == "spatiotemporal":
        require(peaks["spatialAccepted"] > 0, f"No spatial reuse witnessed: {label}")
    return dict(initialPeakDiagnostics=peaks, historyResetsAtPhaseEnds=[resets[length * i - 1] for i in (1, 2, 3)],
                firstLightMotionResetFrame=next((i + 1 for i in range(2 * length, 3 * length)
                                                if resets[i] > resets[2 * length - 1]), None),
                cameraCutFrame=cut, cameraCutResetIncrement=resets[cut - 1] - resets[cut - 2],
                firstOccluderFrame=length + 1, firstMovedLightsFrame=2 * length + 1)


def phase_frames(phase, length):
    start = PHASES.index(phase) * length + 1
    return range(start, start + length)


def evaluate_phase(args, phase, captures, reference, stable, revealed):
    frames = list(phase_frames(phase, args.phase_frames))
    elapsed = {mode: np.cumsum([run["lighting"][i] for i in frames]) for mode, run in captures.items()}
    common_start = max(float(times[0]) for times in elapsed.values())
    shared = min(float(times[-1]) for times in elapsed.values())
    require(common_start < shared, f"No shared cumulative Lighting budget for {phase}; increase --phase-frames")
    budgets = args.budgets_ms or [common_start + (shared - common_start) * ratio for ratio in (.35, .70, .95)]
    decisions = {}
    for budget in budgets:
        require(common_start <= budget <= shared, f"GPU budget {budget:.3g} ms is outside the shared Lighting range "
                f"[{common_start:.3g}, {shared:.3g}] for {phase}; increase --phase-frames or adjust --budgets-ms")
    baseline_bytes = captures["off"]["states"][frames[-1] - 1]["referencePath"]["allocatedBytes"]
    for mode, run in captures.items():
        scale = max(rmse(reference), 1e-5)
        residuals = [run["images"][i].astype(np.float64) - reference for i in frames]
        stable_flicker = [rmse((right - left)[stable]) for left, right in zip(residuals[:-1], residuals[1:], strict=True)]
        if phase == "blocker-moved":
            recovery_errors = [rmse(delta[revealed]) / max(rmse(reference[revealed]), 1e-5) for delta in residuals]
            recovered = next((i + 1 for i in range(len(recovery_errors) - 1)
                              if max(recovery_errors[i:i + 2]) <= .15), None)
            recovery = dict(newlyVisiblePixels=int(revealed.sum()), normalizedRmsByFrame=recovery_errors,
                            firstTwoFramesWithin15Percent=recovered)
        else:
            recovery = None
        comparisons = []
        for budget in budgets:
            index = int(np.searchsorted(elapsed[mode], budget, side="right")) - 1
            delta = residuals[index]
            comparisons.append(dict(budgetMs=budget, measuredLightingGpuMs=float(elapsed[mode][index]),
                                    unusedLightingGpuMs=budget - float(elapsed[mode][index]), frame=frames[index],
                                    attemptedSamples=run["states"][frames[index] - 1]["referencePath"]["attemptedSamples"],
                                    rmsRgb=rmse(delta), normalizedRms=rmse(delta) / scale,
                                    signedMeanRgbError=float(delta.mean())))
        last_path = run["states"][frames[-1] - 1]["referencePath"]
        decisions[mode] = dict(frameRange=[frames[0], frames[-1]],
                               graphics=percentiles(run["graphics"][i] for i in frames),
                               lighting=percentiles(run["lighting"][i] for i in frames if i in run["lighting"]),
                               stableFlickerRms=rmse(stable_flicker), stableFlickerNormalized=rmse(stable_flicker) / scale,
                               stablePixels=int(stable.sum()), disocclusionRecovery=recovery, comparisons=comparisons,
                               historyBytes=int(last_path["restir"]["historyBytes"]),
                               referencePathBytes=int(last_path["allocatedBytes"]),
                               referencePathExtraBytes=int(last_path["allocatedBytes"] - baseline_bytes),
                               restirFirst=run["states"][frames[0] - 1]["referencePath"]["restir"],
                               restirLast=run["states"][frames[-1] - 1]["referencePath"]["restir"])
    return decisions


def report_counterexamples(scenes):
    failures = []
    for name, result in scenes.items():
        for phase, modes in result["phases"].items():
            for mode in MODES[1:]:
                ours, baseline = modes[mode], modes["off"]
                for a, b in zip(ours["comparisons"], baseline["comparisons"], strict=True):
                    if a["normalizedRms"] > b["normalizedRms"] * 1.05:
                        failures.append(dict(scene=name, phase=phase, mode=mode, budgetMs=a["budgetMs"],
                                             reuseNormalizedRms=a["normalizedRms"],
                                             baselineNormalizedRms=b["normalizedRms"]))
    return failures


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--validation-layer", type=Path, help="directory with the native Vulkan validation layer manifest")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--width", type=int, default=192, help="native capture width in pixels (at least 192)")
    parser.add_argument("--height", type=int, default=96, help="native capture height in pixels (at least 48)")
    parser.add_argument("--phase-frames", type=int, default=20)
    parser.add_argument("--reference-samples", type=int, default=16384,
                        help="samples per pixel in each reference capture (default 16384)")
    parser.add_argument("--reference-seeds", type=int, nargs=2, default=REFERENCE_SEEDS, metavar=("A", "B"),
                        help="distinct seeds for the two independent reference renders")
    parser.add_argument("--budgets-ms", type=float, nargs="+")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args(argv)
    require(args.width >= 192 and args.height >= 48 and args.phase_frames >= 8 and
            1 <= args.reference_samples <= 16_777_216, "Invalid benchmark dimensions or sample/phase count")
    require(len(set(args.reference_seeds)) == 2 and all(0 <= seed <= 0xFFFFFFFF for seed in args.reference_seeds),
            "Reference seeds must be distinct unsigned 32-bit integers")
    require(all(math.isfinite(b) and b > 0 for b in (args.budgets_ms or [])), "GPU budgets must be positive finite ms")
    output = args.output.resolve()
    output.mkdir(parents=True)
    print(f"ReSTIR benchmark artifacts: {output}", flush=True)
    fixtures = generate_fixtures(output)
    write_json(output / "fixtures.json", fixtures)
    if args.generate_only:
        return 0
    require(args.renderer is not None, "--renderer is required for native measurements")
    args.renderer = args.renderer.resolve(strict=True)
    (output / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    args.environment = dict(os.environ, VK_LAYER_SETTINGS_PATH=str(output), VK_LOADER_DEBUG="layer",
                            VK_LOADER_LAYERS_DISABLE="~implicit~")
    if args.validation_layer:
        args.environment["VK_LAYER_PATH"] = str(args.validation_layer.resolve(strict=True))
    scenes = {}
    for name, fixture in fixtures.items():
        print(f"Measuring {name} with {fixture['pointLights']} point lights", flush=True)
        references, proof, reference_lights = reference_images(args, output, name, fixture)
        captures = {mode: run_mode(args, output, name, fixture, mode, reference_lights) for mode in MODES}
        before = box_mask(args, fixture, (0., 0., 0.))
        after = box_mask(args, fixture, fixture["occluderTranslation"])
        stable, revealed = erode(~(before | after)), erode(before & ~after)
        require(stable.sum() > 0 and revealed.sum() > 0, "Degenerate stable or independently disoccluded mask")
        phases = {phase: evaluate_phase(args, phase, captures, references[phase], stable, revealed) for phase in PHASES}
        native = captures["off"]["states"][-1]
        hardware = {key: native[key] for key in ("vendorId", "deviceId", "driverVersion", "vulkanApiVersion")}
        scenes[name] = dict(device=native["gpu"], hardware=hardware, build=native["build"], reference=proof, phases=phases,
                            reuseWitnesses={mode: run["witness"] for mode, run in captures.items()})
    report = dict(passed=True, executableSha256=sha256(args.renderer), width=args.width, height=args.height,
                  bounces=1, samplesPerFrame=1, phaseFrames=args.phase_frames,
                  timing="Retired Vulkan timestamps. Comparisons use the last whole-frame capture within each shared cumulative Lighting budget.",
                  temporalError="RMS of successive raw linear RGB residual differences within the unchanged phase, outside the two occluder footprints.",
                  scenes=scenes, counterexamples=report_counterexamples(scenes), recommendedDefault="off")
    write_json(output / "results.json", report)
    print(f"Verified both ReSTIR scenes and four sampler modes: {output / 'results.json'}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
