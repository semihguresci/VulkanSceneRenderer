"""Repeat the qualified BIM reload, overlay, technique and resize operations in one editor."""

import ctypes
import json
import math
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "validation"))
sys.path.insert(0, str(ROOT / "tools"))
from bim_robotics_benchmark_memory import ProcessMemory, WindowsProcessMemory
from candidate_rendering import DEFERRED, FORWARD, OFF, START, STYLES, WIDE, check_viewport, plan
from ltc_package_smoke import require


INITIAL = ("startup", 12, 0, DEFERRED, START, OFF)
# One event at the start of each interval. The requested checkpoint comes
# after N submitted frames. The last interval has no event and drains work.
INTERVALS = (
    ("reload", 4, 1, DEFERRED, START, OFF),
    ("ground", 8, 1, DEFERRED, START, plan.GROUND),
    ("switch", 8, 1, FORWARD, START, plan.GROUND),
    ("elevation", 8, 1, FORWARD, START, plan.SOURCE),
    ("resize", 8, 1, FORWARD, WIDE, plan.SOURCE),
    ("resize", 8, 1, FORWARD, START, plan.SOURCE),
    ("switch", 8, 1, DEFERRED, START, plan.SOURCE),
    ("reload", 8, 0, DEFERRED, START, plan.SOURCE),
    ("off", 12, 0, DEFERRED, START, OFF),
    ("idle", 12, 0, DEFERRED, START, OFF),
)
FRAMES = sum(row[1] for row in INTERVALS)
POLL_MS = 5


def sequence(models, cycles):
    events = [{"frame": 1, "bimFloorPlan": STYLES[OFF]}]
    samples = [INITIAL[1]]
    for action, frames, source, technique, extent, style in INTERVALS * (cycles + 1):
        event = {"frame": samples[-1] + 1}
        if action == "reload":
            event.update(guiReload=str(models[source]), guiWaitForLoad=True)
        elif action == "switch":
            event["technique"] = technique
        elif action == "resize":
            event["resize"] = extent
        elif action != "idle":
            event["bimFloorPlan"] = STYLES[style]
        if len(event) > 1:
            events.append(event)
        samples.append(samples[-1] + frames)
    # GUI load auto-frames new geometry. Restore the witness camera each frame.
    camera = [dict(frame=f, position=plan.POSITION, target=plan.TARGET) for f in (1, samples[-1])]
    return dict(schemaVersion=1, frames=samples[-1], events=events, sampleFrames=samples, camera=camera)


def launch(renderer, models, work, recipe):
    log = work / "renderer.log"
    command = [
        str(renderer), "--model", str(models[0]), "--import-scale", "1", "--hidden", "--no-validation",
        "--editor-layout", str(work / "editor.ini"), "--review-recovery-dir", str(work / "recovery"),
        "--width", str(START[0]), "--height", str(START[1]), "--msaa", "1", "--no-taa", "--no-bloom",
        "--no-ddgi", "--no-ray-query", "--ray-shadows", "raster", "--render-technique", DEFERRED,
        "--display-mode", "lit", "--exposure", "1", "--camera-position", *map(str, plan.POSITION),
        "--camera-target", *map(str, plan.TARGET), "--camera-fov", str(plan.FOV), "--sky", "plain",
        "--sky-horizon", "0", "0", "0", "--environment-intensity", "0", "--directional-intensity", "2",
        "--directional-direction", "-.3", "-.2", "-1", "--bounce-intensity", "0", "--fixed-dt", ".016666667",
        "--screenshot-viewport", "--capture-sequence", str(recipe), "--screenshot", str(work / "viewport.png"),
    ]
    samples = []
    with log.open("wb") as stream:
        start = time.monotonic()
        with subprocess.Popen(command, cwd=renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW) as child, ProcessMemory(child.pid) as memory:
            try:
                counters = WindowsProcessMemory(length=ctypes.sizeof(WindowsProcessMemory))
                while child.poll() is None:
                    if time.monotonic() - start > 240:
                        raise TimeoutError(f"Editor did not complete the transition sequence, see {log}")
                    if memory.handle and memory.get_memory(memory.handle, ctypes.byref(counters), counters.length):
                        samples.append({"timeNs": time.time_ns(), "residentBytes": counters.workingSet,
                                        "privateBytes": counters.privateUsage})
                    memory.sample()
                    time.sleep(POLL_MS / 1000)
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()
            memory.sample()
    elapsed = time.monotonic() - start
    require(child.returncode == 0 and "VK_LAYER_KHRONOS_validation" not in log.read_text(errors="replace"),
            f"Editor failed or validation was active during timing, see {log}")
    (work / "process-memory.json").write_text(json.dumps(samples), encoding="utf-8")
    return dict(command=command, elapsedMs=1000 * elapsed, memory=memory.metrics(), log=log.name), samples


def checkpoint(candidate, path, frame, interval, models, requests):
    import numpy as np
    from PIL import Image

    action, _, source, technique, extent, style = interval
    state = json.loads(path.read_bytes())
    image = path.with_name(path.name.replace(".telemetry.json", ".png"))
    metadata = json.loads(Path(f"{image}.capture.json").read_bytes())
    require(not state["validationEnabled"] and state["technique"] == technique and
            all(state[k] == value for k, value in candidate.device.items()) and metadata["build"] == state["build"]
            and state["frameHistory"][-1]["frameIndex"] == frame - 1, f"Unexpected build, device or frame at {path}")
    require(Path(state["scene"]["auxiliary"]).resolve() == models[source] and state["resolution"] == list(extent)
            and state["camera"]["position"] == plan.POSITION and not state["assetCache"]["enabled"]
            and state["msaaSamples"] == 1 and not state["taa"]["enabled"] and not metadata["includesUi"]
            and metadata["source"] == "viewport", f"Unexpected scene, camera or capture in {path}")
    plan.check_floor_plan_telemetry(dict(state=state, metadata=metadata, image=str(image)), STYLES[style])
    with Image.open(image) as png:
        require(png.size == extent, f"Incorrect resize at {image}")
        pixels = np.asarray(png.convert("RGB"))
    if source and style == plan.SOURCE:
        plan.check_band(plan.line_mask(pixels, channel=2), plan.GUI_RELOAD_HEIGHTS[1])
    else:
        check_viewport(pixels, style, image)

    gui, reload = state["gui"]["modelLoading"], state["geometryStreaming"]["reload"]
    resources, assets = state["shaderReload"], state["assetResidency"]
    require(requests == gui["requests"] == gui["completed"] == reload["requestId"] == reload["publications"]
            and reload["submittedBytes"] == reload["completedBytes"] == reload["totalBytes"]
            and not gui["cancelled"] and not assets["rejectedReservations"], f"Unpublished reload in {path}")
    busy = {"model": gui["pending"], "upload": reload["state"] != "idle", "assets": assets["preparing"],
            "textures": state["textureStreaming"]["pending"], "clash": state["bimClash"]["status"] != "idle",
            "sun": state["bimSunHours"]["status"] != "idle",
            "environment": state["environment"]["generating"] or state["environment"]["loading"]}
    require(not any(busy.values()) and not assets["used"]["uploadBytes"], f"Unfinished jobs in {path}: {busy}")
    retained = {k: resources[k] for k in ("vmaAllocations", "vmaBytes", "vmaDeviceLocalBytes", "ownedObjects")}
    retained.update(assets["used"])
    require(0 < retained["vmaDeviceLocalBytes"] <= retained["vmaBytes"] and retained["vmaAllocations"] > 0
            and retained["ownedObjects"]["pipelines"] > 0, f"Invalid renderer memory counters in {path}")
    return state, dict(frame=frame, action=action, telemetry=path.name, timeNs=path.stat().st_mtime_ns,
                       resources=retained, pending=busy, requests=requests, reload=reload,
                       screenshotMs=state["cpuPhasesMs"]["Screenshot"])


def measure(candidate, work, models, recipe, raw, memory):
    metrics, idle, unavailable = {}, [], []
    frame = requests = 0
    previous = baseline = None
    for index, interval in enumerate((INITIAL,) + INTERVALS * ((recipe["frames"] - INITIAL[1]) // FRAMES)):
        action, length = interval[:2]
        frame += length
        requests += int(action == "reload")
        name = "viewport" if frame == recipe["frames"] else f"viewport.frame-{frame:04d}"
        path = work / f"{name}.telemetry.json"
        state, row = checkpoint(candidate, path, frame, interval, models, requests)
        if not index:
            raw.update(startup=state["assetStartup"], initial=row, cycles=[])
            for key in ("firstSubmittedMs", "initialSceneMs"):
                metrics[key] = [state["assetStartup"][key]]
            previous = row["timeNs"]
            continue
        cycle, offset = divmod(index - 1, len(INTERVALS))
        if not offset:
            observations = []
            raw["cycles"].append({"cycle": cycle, "warmup": cycle == 0, "observations": observations})
        require(previous < row["timeNs"], f"Non-monotonic telemetry timestamps at {path}")
        row["intervalMs"] = (row["timeNs"] - previous) / 1e6
        previous = row["timeNs"]
        observations.append(row)
        if action != "idle":
            continue

        # Compare actual retired state with the first full cycle. IDs and
        # cumulative counters change with each reload and are kept in raw data.
        if baseline is None:
            baseline = row["resources"]
        require(row["resources"] == observations[-2]["resources"] == baseline,
                f"Resources failed to return to warm-up levels at {path}: {baseline} vs {row['resources']}")
        if cycle == 0:
            continue
        duration = sum(s["intervalMs"] for s in observations)
        before = observations[-2]["timeNs"]
        host = next((p for p in reversed(memory) if before < p["timeNs"] <= row["timeNs"]), None)
        idle.append(dict(cycle=cycle, frame=frame, requests=requests, pending=row["pending"],
                         resources=row["resources"], host=host, telemetry=path.name))
        metrics.setdefault("cycleMs", []).append(duration)
        metrics.setdefault("framesPerSecond", []).append(1000 * FRAMES / duration)
        metrics.setdefault("idleResidentBytes", []).append(host["residentBytes"] if host else None)
        metrics.setdefault("idlePrivateBytes", []).append(host["privateBytes"] if host else None)
        metrics.setdefault("idleAssetResidentBytes", []).append(row["resources"]["residentBytes"])
        metrics.setdefault("idleAllocationCount", []).append(row["resources"]["vmaAllocations"])
        metrics.setdefault("idlePipelineCount", []).append(row["resources"]["ownedObjects"]["pipelines"])
        metrics.setdefault("idleDeviceLocalBytes", []).append(row["resources"]["vmaDeviceLocalBytes"])
        for sample in observations:
            metrics.setdefault("deviceLocalBytes", []).append(sample["resources"]["vmaDeviceLocalBytes"])
            metrics.setdefault("screenshotMs", []).append(sample["screenshotMs"])
            if sample["action"] == "reload":
                metrics.setdefault("reloadMaxServiceMs", []).append(sample["reload"]["maxServiceMs"])
            if sample["action"] in ("resize", "switch"):
                metrics.setdefault(sample["action"] + "CheckpointMs", []).append(sample["intervalMs"])

        # The final telemetry file includes the preceding uncaptured frames.
        # GPU timestamps may arrive later, so join by submitted frame identity.
        history = state["frameHistory"]
        timings = {f["gpuFrameIndex"]: f["gpuGraphicsMs"] for f in history}
        steady = history[-length:-1]
        require([f["frameIndex"] for f in steady] == list(range(frame - length, frame - 1))
                and all(f["cpuPhasesMs"]["Screenshot"] == 0 for f in steady), f"Invalid steady window at {path}")
        metrics.setdefault("warmFrameMs", []).extend(f["cpuPhasesMs"]["Frame"] for f in steady)
        metrics.setdefault("warmGraphicsMs", []).extend(timings.get(f["frameIndex"]) for f in steady)
    metrics["peakResidentBytes"] = [raw["memory"]["peakResidentBytes"]]
    for key, values in list(metrics.items()):
        if None in values:
            unavailable.append(f"{key} lacks complete native samples.")
            del metrics[key]
        else:
            require(all(math.isfinite(x) and x >= 0 for x in values), f"Invalid {key} samples")
    return metrics, idle, unavailable


def run(candidate, work, cycles):
    require(cycles > 0 and candidate.revision == candidate.device["build"]["revision"]
            and candidate.device["build"]["configuration"] == "Release", "Expected a qualified Release renderer")
    models = (work / "wall-and-roof.bim", work / "replacement.bim")
    plan.fixture(models[0])
    height = plan.GUI_RELOAD_HEIGHTS[1]
    plan.fixture(models[1], wall_y=(height, height + .9), wall_guid="replacement-wall")
    # Hash a portable recipe. Expand only its model references for the native run.
    canonical = work / "sequence.json"
    canonical.write_text(json.dumps(sequence([p.name for p in models], cycles)), encoding="utf-8")
    recipe = sequence(models, cycles)
    expanded = work / "native.json"
    expanded.write_text(json.dumps(recipe), encoding="utf-8")
    workload = {
        "cycles": cycles, "warmupCycles": 1, "framesPerCycle": FRAMES, "warmFramesPerCycle": INTERVALS[-1][1] - 1,
        "fixtureSha256": {p.name: candidate.fixture(p) for p in (*models, canonical)},
        "width": START[0], "height": START[1], "resizedWidth": WIDE[0], "memoryPollMs": POLL_MS,
        "camera": {"position": plan.POSITION, "target": plan.TARGET, "fov": plan.FOV},
        "techniques": [DEFERRED, FORWARD], "msaa": 1, "taa": False, "validation": False,
        "cachePolicy": "One new editor process. Asset cache disabled. OS and driver caches persist.",
        "scope": "Checkpoint and cycle times use telemetry file modification deltas including PNG and file output. "
                 "Warm frames omit events and screenshots. OS memory is sampled just before idle receipts.",
    }
    raw, samples = launch(candidate.renderer, models, work, expanded)
    metrics, quiescence, unavailable = measure(candidate, work, models, recipe, raw, samples)
    unavailable.extend([
        "Initial scene time includes decode and upload. Driver compilation within startup has no independent timer.",
        "Reload service maximum measures the longest owner-thread tick, excluding asynchronous worker execution.",
        "The native screenshot phase combines fence wait, readback, encoding and output.",
        "VMA device-local allocations and logical asset budgets do not expose physical GPU residency.",
    ])
    return dict(workload=workload, raw=raw, metrics=metrics, quiescence=quiescence, unavailable=unavailable)
