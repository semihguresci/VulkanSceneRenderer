"""Verify shipping Dataset Review and its rendered COCO overlays."""

import json
from pathlib import Path
import struct

from bop_sensor_dataset_windows_runtime_regression import read_png
from ltc_package_smoke import require, safe_relative, sha256


CAPTURE_SIZE = (1600, 1200)
CHECKPOINTS = (60, 180, 420)
OUTLINE_COLORS = ((121, 232, 223), (183, 245, 240))


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def rgb_rows(path, size):
    with path.open("rb") as stream:
        header = stream.read(29)
    require(len(header) == 29 and header[:8] == b"\x89PNG\r\n\x1a\n", f"Invalid RGB PNG: {path}")
    width, height, bits, color = struct.unpack_from(">IIBB", header, 16)
    require((width, height) == size and bits == 8 and color in (2, 6), f"Unexpected RGB PNG format: {path}")
    rows = read_png(path, color, bits, width=width, height=height)
    if color == 6:
        return [bytes(value for column, value in enumerate(row) if column % 4 != 3) for row in rows]
    return [bytes(row) for row in rows]


def pixel(rows, x, y):
    return tuple(rows[y][3 * x:3 * x + 3])


def difference(a, b):
    return max(abs(left - right) for left, right in zip(a, b, strict=True))


def review_canvas(screen, background, source_size):
    """Find the viewport of the recorded image using its clear border."""
    width = len(screen[0]) // 3
    min_run = width // 9
    source_width, source_height = source_size
    for offset in (0, -1, 1, -2, 2):
        shade = bytes(max(0, min(255, v + offset)) for v in background)
        probe = shade * min_run
        spans = {}
        for y, row in enumerate(screen):
            start = row.find(probe, 3 * (width // 2))
            if start < 0:
                continue
            start = (start + 2) // 3
            end = start + min_run - 1
            while start > width // 2 and row[3 * (start - 1):3 * start] == shade:
                start -= 1
            while end < width and row[3 * end:3 * end + 3] == shade:
                end += 1
            spans.setdefault((start, end), []).append(y)

        # The source background spans the full canvas above and below both boxes.
        matches = [(left, lines[0], right, lines[-1] + 1) for (left, right), lines in spans.items()
                   if len(lines) >= 8 and abs((right - left) * source_height / source_width - (lines[-1] + 1 - lines[0])) <= 4]
        if matches:
            return max(matches, key=lambda canvas: (canvas[2] - canvas[0]) * (canvas[3] - canvas[1]))
    raise AssertionError("The complete recorded image canvas is missing from the shipping window PNG")


def mask_interior(annotation, size):
    width, height = size
    extent = width * height
    run_lengths = annotation["segmentation"]["counts"]
    require(annotation["segmentation"]["size"] == [height, width] and sum(run_lengths) == extent,
            "COCO mask does not match the recorded image extent")
    mask = bytearray(extent)
    cursor = 0
    for index, count in enumerate(run_lengths):
        if index % 2:
            mask[cursor:cursor + count] = b"\x01" * count
        cursor += count
    x, y, w, h = annotation["bbox"]
    candidates = ((i, j) for i in range(x + 2, x + w - 2) for j in range(y + 2, y + h - 2)
                  if all(mask[(i + dx) * height + j + dy] for dx in (-2, 0, 2) for dy in (-2, 0, 2)))
    point = min(candidates, key=lambda pos: (pos[0] - x - w / 2) ** 2 + (pos[1] - y - h / 2) ** 2, default=None)
    require(point is not None, f"No reliable interior witness for COCO instance {annotation['instance_id']}")
    return point


def verify_pixels(path, reference, size, annotations):
    screen = rgb_rows(path, CAPTURE_SIZE)
    left, top, right, bottom = review_canvas(screen, pixel(reference, 4, 4), size)
    width, height = size
    sx, sy = (right - left) / width, (bottom - top) / height

    def coordinate(x, y):
        return round(left + x * sx), round(top + y * sy)

    def outline_at(x, y, horizontal):
        px, py = coordinate(x, y)
        for offset in range(-4, 5):
            observed = pixel(screen, px + (0 if horizontal else offset), py + (offset if horizontal else 0))
            if any(difference(observed, expected) <= 23 for expected in OUTLINE_COLORS):
                return True
        return False

    overlays = []
    for annotation in annotations:
        x, y, w, h = annotation["bbox"]
        offsets = (.25, .5, .75)
        edges = [sum(outline_at(x + w * offset, line, True) for offset in offsets) for line in (y, y + h)]
        edges += [sum(outline_at(line, y + h * offset, False) for offset in offsets) for line in (x, x + w)]
        require(min(edges) >= 2, f"COCO box outline is not drawn on all four expected edges: {annotation['bbox']} ({edges})")
        mask_x, mask_y = mask_interior(annotation, size)
        point = coordinate(mask_x + .5, mask_y + .5)
        base = pixel(reference, mask_x, mask_y)
        tinted = pixel(screen, *point)
        require(difference(tinted, base) >= 25, f"Instance mask did not tint the rendered RGB image at {point}")
        overlays.append({"instanceId": annotation["instance_id"], "boxXywh": annotation["bbox"], "edgeWitnesses": edges,
                         "maskPixel": [mask_x, mask_y], "untintedRgb": base, "renderedRgb": tinted})

    controls = []
    for name, (x, y) in (("background", (4, 4)), ("unlabelled occluder", (60, 48))):
        base = pixel(reference, x, y)
        observed = pixel(screen, *coordinate(x + .5, y + .5))
        require(difference(base, observed) <= 7, f"Annotation overlay tinted the {name}: {base} → {observed}")
        controls.append({"name": name, "sourcePixel": [x, y], "untintedRgb": base, "renderedRgb": observed})
    return {"canvasXywh": [left, top, right - left, bottom - top], "instances": overlays, "unlabelledControls": controls}


def verify_shipping_review(run, renderer, sample, annotations, *, label="review-editor"):
    """Open a captured sample and its exported labels with the distributed editor."""
    sample, annotations = sample.resolve(strict=True), annotations.resolve(strict=True)
    capture = read_json(sample / "dataset.json")
    frame = read_json(sample / "frame-00000000.json")
    size = frame["intrinsics"]["width"], frame["intrinsics"]["height"]
    require(capture["frameCount"] == 1 and frame["sampleIndex"] == 0 and size == (128, 96),
            "Shipping review requires the one-frame packaged assembly fixture")
    export = read_json(annotations / "export.json")
    coco = read_json(annotations / safe_relative(export["splits"]["val"]["coco"]))
    exported_image, = coco["images"]
    boxes = coco["annotations"]
    require(exported_image["sample_index"] == 0 and (exported_image["width"], exported_image["height"]) == size
            and len(boxes) == 2 and all(row["image_id"] == exported_image["id"] for row in boxes),
            "Annotation export does not describe the packaged frame and its two labelled objects")
    reference = rgb_rows(annotations / safe_relative(exported_image["file_name"]), size)

    sequence = run.directory / f"{label}.sequence.json"
    screenshot = run.directory / f"{label}.png"
    layout = run.directory / f"{label}.ini"
    sequence.write_text(json.dumps({"schemaVersion": 1, "frames": CHECKPOINTS[-1],
                                    "sampleFrames": list(CHECKPOINTS), "events": []}) + "\n", encoding="utf-8")
    run.run(label, renderer, "--model", "", "--hidden", "--no-validation", "--width", CAPTURE_SIZE[0], "--height", CAPTURE_SIZE[1],
            "--render-technique", "deferred-raster", "--msaa", 1, "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query",
            "--no-native-ray-cache", "--sky", "plain", "--background-color", .18, .27, .38, "--editor-layout", layout,
            "--asset-cache-dir", run.directory / f"{label}-cache", "--review-recovery-dir", run.directory / f"{label}-recovery",
            "--review-dataset", sample, "--review-annotations", annotations, "--capture-sequence", sequence, "--screenshot", screenshot)

    package_info = renderer.parent / "build-info.json"
    revision = read_json(package_info)["source_commit"] if package_info.is_file() else None
    observations = []
    # Dataset import is asynchronous. Prefer the latest same-frame receipt, then accept an earlier verified checkpoint.
    for checkpoint in reversed(CHECKPOINTS):
        image = screenshot if checkpoint == CHECKPOINTS[-1] else screenshot.with_name(f"{label}.frame-{checkpoint:04}.png")
        timing = image.with_suffix(".telemetry.json")
        receipt = image.with_suffix(".png.capture.json")
        try:
            telemetry, metadata = read_json(timing), read_json(receipt)
            review = telemetry["datasetReview"]
            require(Path(review["directory"]).resolve() == sample and Path(review["annotationsDirectory"]).resolve() == annotations,
                    "Shipping editor opened an unexpected dataset or annotation export")
            require(not review["status"] and not review["annotationsStatus"] and review["frameCount"] == 1
                    and review["selectedFrame"] == 0 and review["frame"] == {"index": 0, "sourceKind": "gltf", "resolution": list(size)}
                    and review["imageAvailable"] and review["maskAvailable"] and review["annotationBoxes"] == len(boxes),
                    f"Dataset Review did not finish loading both textures and annotation boxes: {review}")
            require(metadata["source"] == "window" and metadata["includesUi"] is True
                    and (metadata["width"], metadata["height"]) == CAPTURE_SIZE
                    and telemetry["build"] == metadata["build"] and (revision is None or telemetry["build"]["revision"] == revision),
                    "The native window capture and review telemetry do not identify the same installed renderer")
            pixels = verify_pixels(image, reference, size, boxes)
        except (OSError, ValueError, KeyError, TypeError, AssertionError, RuntimeError) as error:
            observations.append(f"frame {checkpoint}: {error}")
            continue
        return {"image": str(image), "imageSha256": sha256(image), "captureMetadata": str(receipt), "telemetry": str(timing),
                "checkpoint": checkpoint, "reviewedBuild": telemetry["build"], "recordedBuild": capture["build"],
                "datasetReview": review, "pixels": pixels}
    raise AssertionError("Shipping Dataset Review had no verified capture checkpoint: " + "; ".join(observations))
