"""Exercise the packaged assembly, capture CLI, exporter and Dataset Review together."""

import json
import math
import os
import shutil
import sys

from display_capture_test_support import require_validation
from gltf_sensor_camera_runtime_regression import pose_matrix
from installed_capture_api_regression import capture_files, checkpoint, expect_error, invoke, run_capture
from ltc_package_smoke import require
from packaged_dataset_review_smoke import rgb_rows, verify_shipping_review
from sensor_capture_batch_regression import sample_log, sample_relative, verify_result
from sensor_capture_recipe_regression import expected_seed
from windows_dataset_package_smoke import (
    FIXTURE_FILES, FRAME, PROBES, SIZE, Runner, file_snapshot, fingerprint, read_json,
    verify_annotations, verify_pixels, write_json,
)


SAMPLES = ("assembly:0", "assembly:1")
CAPTURE = "offscreen sensor camera"
SOURCE = "examples/dataset/assembly.gltf"


def prepare(candidate, work, cli):
    recipe = work / "recipe" / "capture.json"
    recipe.parent.mkdir()
    for name in FIXTURE_FILES:
        source = candidate.root / "examples/dataset" / name
        candidate.fixture(source)
        shutil.copyfile(source, recipe.parent / name)
    # Keep the packaged calibration, materials and labels. Two lateral camera
    # positions let us interrupt publication at a real one-sample checkpoint.
    spec = read_json(recipe)
    source, = spec["sources"]
    require((source["id"], source["asset"], source["labels"], spec["classMap"]) ==
            ("assembly", "assembly.gltf", "assembly.labels.json", "classes.json"), "Unexpected assembly fixture")
    source["sampleCount"] = len(SAMPLES)
    spec["camera"]["worldFromBase"]["xyz"][1] = [-.3, .3]
    write_json(recipe, spec)
    candidate.fixture(recipe)
    plan = json.loads(invoke(work, "plan", (*cli, "validate", recipe)).stdout)
    require((plan["schema"], plan["version"], plan["captureTarget"], plan["sampleCount"]) ==
            ("container.sensor-capture-batch", 1, "offscreen", len(SAMPLES)), "Unexpected batch plan")
    require(plan["recipe"]["sha256"] == fingerprint(recipe)["sha256"] and
            plan["renderer"]["executable"] == fingerprint(candidate.renderer), "Wrong recipe or renderer")
    stages = [{"path": p.relative_to(candidate.root).as_posix(), **fingerprint(p)}
              for p in sorted((candidate.root / "spv_shaders").glob("*.spv"), key=lambda p: p.name)]
    require(stages and stages == plan["renderer"]["shaderFiles"], "Capture planned against different shaders")
    return recipe, plan


def completed(work, name, cli, batch, plan, candidate):
    progress = checkpoint(work, name, cli, batch, ("complete", "complete"), "complete", len(SAMPLES), samples=SAMPLES)
    require(read_json(batch / "batch.json") == plan and progress["rendererBuild"]["revision"] == candidate.revision,
            f"{batch} does not match the candidate")
    for index, (sample, receipt) in enumerate(verify_result(batch, SAMPLES, candidate.renderer)):
        reopened = invoke(work, f"{name}-sample-{index}", (*cli, "sample", batch, sample))
        require(json.loads(reopened.stdout) == receipt and receipt["sampleIndex"] == index and
                receipt["recipe"] == plan["recipe"] and receipt["renderer"]["build"] == progress["rendererBuild"] and
                receipt["captureTarget"] == "offscreen", f"{batch} has inconsistent receipt for {sample}")
        require_validation(sample_log(batch, sample))
    return capture_files(batch)


def check_frame(sample, spec, labels):
    receipt = read_json(sample / "sample.json")
    dataset = read_json(sample / "dataset.json")
    frame = read_json(sample / f"{FRAME}.json")
    actual_labels = read_json(sample / "labels.json")
    require(dataset["build"] == receipt["renderer"]["build"] and dataset["captureTarget"] == "offscreen" and
            dataset["sceneSource"] == labels["source"] == actual_labels["source"] and
            dataset["frameCount"] == 1 and dataset["splits"] == {"val": [0]} and dataset["depthUnits"] == "metres",
            f"Wrong source, units or frame split in {sample}")
    for field, key in (("classes", "semanticId"), ("instances", "instanceId")):
        require(sorted(labels[field], key=lambda row: row[key]) == sorted(actual_labels[field], key=lambda row: row[key]),
                f"Changed {field} in {sample}")
    # Each batch item owns a distinct one-frame sequence starting at tick 0.
    sample_id = receipt["sampleId"]
    seed = expected_seed(b"sample", int(spec["seed"]), sample_id)
    low, high = spec["camera"]["worldFromBase"]["xyz"][1]
    y = low + (high - low) * ((expected_seed(b"range", seed, "camera.xyz.1") >> 11) * 2.0**-53)
    expected = pose_matrix(((0, y, 0), 0))
    require((frame["sampleIndex"], frame["tick"], frame["seconds"]) == (0, 0, 0.0) and
            frame["intrinsics"] == receipt["camera"]["intrinsics"] == spec["camera"]["intrinsics"] and
            receipt["sampleSeed"] == str(seed) and frame["worldFrame"] == "REP-103 metres" and
            all(math.isclose(a, b, abs_tol=1e-10) for column, ref in zip(frame["worldFromCamera"], expected, strict=True)
                for a, b in zip(column, ref, strict=True)), f"Wrong timing or calibrated camera in {sample}")
    planes, probes = verify_pixels(sample)
    # All surfaces in this fixture are constant emissive colors. Check the
    # whole image, including borders and the valid but unlabelled occluder.
    palette = {(ids, depth > 0): (depth, rgb) for _, _, ids, depth, rgb, _ in PROBES}
    for j in range(SIZE[1]):
        for i in range(SIZE[0]):
            ids = planes["InstanceID"][j][i], planes["ClassID"][j][i]
            z = planes["Z"][j][i]
            surface = palette.get((ids, z > 0))
            require(surface and abs(z - surface[0]) <= .0003 and all(
                abs(planes[channel][j][i] - value) <= .003 for channel, value in zip("RGB", surface[1], strict=True)),
                f"Unexpected sensor color, depth or label at {(i, j)} in {sample}")
    return planes, {"sampleId": sample_id, "frame": frame["sampleIndex"], "tick": frame["tick"],
                    "seconds": frame["seconds"], "cameraY": y, "probes": probes,
                    "outputs": receipt["outputs"], "receipt": str(sample / "sample.json")}


def check_export(export, planes):
    annotations = verify_annotations(export, planes)
    # Compare YOLO class indices and normalized boxes with the visible-pixel
    # masks checked by the packaged dataset regression.
    classes = sorted(row["classId"] for row in annotations["reviewOverlays"])
    rows = (export / f"labels/val/{FRAME}.txt").read_text(encoding="utf-8").splitlines()
    for line, overlay in zip(rows, annotations["reviewOverlays"], strict=True):
        category, *bounds = line.split()
        x, y, w, h = overlay["boxXywh"]
        expected = ((x + w / 2) / SIZE[0], (y + h / 2) / SIZE[1], w / SIZE[0], h / SIZE[1])
        require(int(category) == classes.index(overlay["classId"]) and
                all(math.isclose(float(a), b) for a, b in zip(bounds, expected, strict=True)),
                f"YOLO class or box mismatch in {export}")
    # Visible masks belong in the viewer only. The exported PNG must
    # reproduce the raw, unannotated linear EXR after sRGB encoding.
    image = rgb_rows(export / f"images/val/{FRAME}.png", SIZE)
    for j, row in enumerate(image):
        for k, byte in enumerate(row):
            value = planes["RGB"[k % 3]][j][k // 3]
            srgb = 12.92 * value if value <= .0031308 else 1.055 * value ** (1 / 2.4) - .055
            require(abs(byte - 255 * srgb) <= 1, f"Annotation or color mismatch in {export} at {(k // 3, j)}")
    return annotations


def run(candidate, work):
    work = work.resolve()
    cli = (candidate.capture,)
    baseline, batch = work / "baseline", work / "resumed"
    with candidate.step("capture-plan", SOURCE, CAPTURE):
        (work / "logs").mkdir()
        (work / "foreign cwd").mkdir()
        recipe, plan = prepare(candidate, work, cli)

    with candidate.step("capture-baseline", SOURCE, CAPTURE):
        run_capture(work, "uninterrupted", cli, "run", recipe, baseline, SAMPLES, extra=("--validation",))
        expected = completed(work, "baseline", cli, baseline, plan, candidate)

    with candidate.step("capture-cancel", SOURCE, CAPTURE):
        run_capture(work, "cancel", cli, "run", recipe, batch, SAMPLES[:1],
                    status=130, extra=("--validation", "--cancel-after", "1"))
        checkpoint(work, "cancelled", cli, batch, ("complete", "pending"), "cancelled", 1, samples=SAMPLES)
        expect_error(work, "cli-pending", cli, ("sample", batch, SAMPLES[1]), "invalid-result", "not committed")
        first = batch / sample_relative(SAMPLES[0]) / "sample.json"
        saved = first.stat().st_mtime_ns, fingerprint(first)

    with candidate.step("capture-resume", SOURCE, CAPTURE):
        moved = shutil.copytree(recipe.parent, work / "moved") / recipe.name
        run_capture(work, "resume", cli, "resume", moved, batch, SAMPLES[1:], extra=("--validation",))
        require(saved == (first.stat().st_mtime_ns, fingerprint(first)), f"Resume rewrote {first}")
        actual = completed(work, "reopened", cli, batch, plan, candidate)
        require(actual == expected, "Resumed samples or checkpoints differ from uninterrupted capture")
        write_json(work / "published.json", actual)

    with candidate.step("capture-export", SOURCE, "packaged COCO and YOLO exporter"):
        spec = read_json(recipe)
        labels = read_json(recipe.parent / "assembly.labels.json")
        frames = []
        for i, sample_id in enumerate(SAMPLES):
            sample = batch / sample_relative(sample_id)
            planes, evidence = check_frame(sample, spec, labels)
            export = work / f"export-{i}"
            invoke(work, f"export-{i}", (sys.executable, "-B", "-s", candidate.root / "tools/export_sensor_annotations.py",
                                        "--dataset", sample, "--output", export))
            frames.append({**evidence, "annotations": check_export(export, planes)})
        require(frames[0]["outputs"][f"{FRAME}.exr"] != frames[1]["outputs"][f"{FRAME}.exr"],
                "Calibrated camera changes produced identical frames")

    with candidate.step("capture-review", SAMPLES[1], "deferred-raster Dataset Review"):
        sample, export = batch / sample_relative(SAMPLES[1]), work / "export-1"
        runner = Runner(work / "logs", work / "foreign cwd", os.environ.copy(), 240)
        before = file_snapshot(export)
        review = verify_shipping_review(runner, candidate.renderer, sample, export)
        require(review["reviewedBuild"] == review["recordedBuild"] and capture_files(batch) == expected
                and file_snapshot(export) == before, "Review changed the committed recording, export or build identity")

    with candidate.step("capture-tamper", SAMPLES[1], "packaged capture CLI"):
        tampered = shutil.copytree(batch, work / "tampered")
        frame = tampered / sample_relative(SAMPLES[1]) / f"{FRAME}.exr"
        data = bytearray(frame.read_bytes())
        data[-1] ^= 1
        frame.write_bytes(data)
        expect_error(work, "cli-tampered", cli, ("sample", tampered, SAMPLES[1]), "invalid-result", "fingerprint mismatch")

    return {"capabilities": {"offscreen": "supported", "datasetReview": "supported",
                             "editorOverlaysInSensorRgb": "excluded-by-design"},
            "cancelled": "logs/cancelled.stdout", "resumed": "logs/reopened.stdout",
            "published": "published.json", "tamperRejected": "logs/cli-tampered.stderr",
            "frames": frames, "review": review, "overlayFreeSensorPixels": len(frames) * math.prod(SIZE)}
