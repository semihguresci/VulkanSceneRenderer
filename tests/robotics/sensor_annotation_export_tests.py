"""Exercise the offline annotation CLI with independent raster and label checks."""

import argparse
import collections
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib


ROOT = Path(__file__).resolve().parents[2]
EXPORTER = ROOT / "tools" / "export_sensor_annotations.py"
WIDTH, HEIGHT = 13, 11
PART, PIN, HIDDEN = 4_027_724_801, 4_027_724_803, 4_027_724_805
CLASSES = {PART: 4_027_121_697, PIN: 29, HIDDEN: 103}
NAMES = {PART: "Case", PIN: "Pin", HIDDEN: "Hidden piece"}
BIM_NAMES = {PART: "IFCWALL", PIN: "IFCMECHANICALFASTENER", HIDDEN: "IFCBUILDINGELEMENTPROXY"}
CHANNEL_TYPES = {"B": 2, "ClassID": 0, "G": 2, "InstanceID": 0, "R": 2, "Z": 2}
OCCLUDER = {(x, y) for x in (1, 2) for y in (2, 3)}
PART_MASK = {(x, y) for x in range(5) for y in range(1, 6)} - OCCLUDER
TEST_MASKS = ({PART: PART_MASK, PIN: {(12, 10)}}, {}, {PIN: {(0, 0)}})
EXPECTED_CLASS_MAP = [
    {"sourceClassId": CLASSES[instance], "cocoCategoryId": index + 1,
     "yoloClassIndex": index, "name": NAMES[instance]}
    for index, instance in enumerate(sorted(CLASSES, key=CLASSES.get))
]
EXPECTED_SPLITS = {"train": 0, "val": 1, "test": 2}


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


def run_export(dataset, output, *options):
    return subprocess.run(
        [sys.executable, "-B", str(EXPORTER), "--dataset", str(dataset), "--output", str(output),
         *map(str, options)],
        cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace", timeout=60,
    )


def sample_name(index):
    return f"frame-{index:08d}"


def write_exr(path, masks, *, class_overrides=None, channel_types=None, width=WIDTH, height=HEIGHT):
    """Write the renderer's uncompressed EXR subset without its EXR writer."""
    class_overrides = class_overrides or {}
    channel_types = channel_types or CHANNEL_TYPES
    instances = {pixel: instance for instance, pixels in masks.items() for pixel in pixels}

    def attribute(name, kind, value):
        return f"{name}\0{kind}\0".encode("ascii") + struct.pack("<I", len(value)) + value

    channel_data = b"".join(
        name.encode("ascii") + b"\0" + struct.pack("<iB3xii", kind, 0, 1, 1)
        for name, kind in channel_types.items()
    ) + b"\0"
    window = struct.pack("<4i", 0, 0, width - 1, height - 1)
    header = b"".join((
        struct.pack("<II", 20000630, 2), attribute("channels", "chlist", channel_data),
        attribute("compression", "compression", b"\0"), attribute("dataWindow", "box2i", window),
        attribute("displayWindow", "box2i", window), attribute("lineOrder", "lineOrder", b"\0"),
        attribute("pixelAspectRatio", "float", struct.pack("<f", 1.0)),
        attribute("screenWindowCenter", "v2f", struct.pack("<2f", 0.0, 0.0)),
        attribute("screenWindowWidth", "float", struct.pack("<f", 1.0)), b"\0",
    ))

    def pixel(x, y, name):
        location = (x, y)
        instance = instances.get(location, 0)
        if name == "InstanceID":
            return instance
        if name in {"ClassID", "SemanticID"}:
            return class_overrides.get(location, CLASSES.get(instance, 0))
        if name in {"Z", "GroundTruthZ"}:
            return 2.0 if location in OCCLUDER else (3.0 if instance else 0.0)
        if location == (0, 0):
            rgb = (-0.25, 0.0031308, 0.18)
        elif location == (width - 1, height - 1):
            rgb = (1.25, 0.0, 1.0)
        elif location in OCCLUDER:
            rgb = (0.0, 1.0, 0.0)
        else:
            rgb = (1.0, 0.0, 0.0) if instance else (0.0, 0.0, 0.0)
        return rgb["RGB".index(name)]

    scanline_size = width * 4 * len(channel_types)
    first_scanline = len(header) + height * 8
    offsets = struct.pack(f"<{height}Q", *(first_scanline + row * (8 + scanline_size) for row in range(height)))
    chunks = []
    for y in range(height):
        line = b"".join(
            struct.pack(f"<{width}{'I' if kind == 0 else 'f'}", *(pixel(x, y, name) for x in range(width)))
            for name, kind in channel_types.items()
        )
        chunks.append(struct.pack("<iI", y, len(line)) + line)
    path.write_bytes(header + offsets + b"".join(chunks))


def write_fixture(dataset, *, split_style="manifest", bim=False):
    dataset.mkdir()
    source = {"primary": {"byteSize": 8, "sha256": "a" * 64}, "dependencies": [],
              "metersPerSourceUnit": 1.0, "sceneIndex": 0}
    labels = {
        "schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0, "source": source,
        "classes": [{"semanticId": CLASSES[instance], "name": NAMES[instance]} for instance in CLASSES],
        "instances": [
            {"instanceId": instance, "semanticId": CLASSES[instance], "nodeIndex": index, "instanceIndex": None}
            for index, instance in enumerate(CLASSES)
        ],
    }
    captured = {
        "schema": "container.sensor-camera-dataset", "version": 2, "sourceKind": "gltf", "sceneSource": source,
        "frameCount": len(TEST_MASKS), "frameImagePattern": "frame-%08d.exr", "frameMetadataPattern": "frame-%08d.json",
        "labels": "labels.json", "colorSpace": "linear-sRGB", "depthUnits": "metres", "pixelOrigin": "top-left",
        "surfacePolicy": "opaque-and-alpha-mask",
        "idChannels": {"instance": "InstanceID", "class": "ClassID", "type": "UINT", "background": 0},
    }
    if bim:
        source = {"layers": [source["primary"]], "metersPerUnscaledRendererUnit": 1.0}
        labels.update({
            "schema": "container.bim-sensor-labels", "sourceNamespace": "annotation-fixture",
            "sceneSource": source, "diagnostics": [],
            "classes": [{"semanticId": CLASSES[instance], "ifcClass": BIM_NAMES[instance]} for instance in CLASSES],
            "instances": [
                {"instanceId": instance, "semanticId": CLASSES[instance], "guid": f"{index:022d}",
                 "entityId": f"bim/18:annotation-fixture/guid/22:{index:022d}", "occurrenceId": f"#{index}",
                 "representationIds": [f"#{index}"]}
                for index, instance in enumerate(CLASSES, start=1)
            ],
        })
        labels.pop("source")
        captured.update(version=1, sceneSource=source)
        for key in ("sourceKind", "pixelOrigin", "idChannels"):
            captured.pop(key)
    if split_style == "manifest":
        captured["splits"] = {"test": [2], "validation": [1], "train": [0]}
    write_json(dataset / "labels.json", labels)
    write_json(dataset / "dataset.json", captured)
    for index, masks in enumerate(TEST_MASKS):
        metadata = {
            "schema": "container.sensor-camera-frame", "version": 2, "sourceKind": "gltf",
            "sampleIndex": index, "tick": index, "seconds": index / 30,
            "imageOrigin": "top-left", "backgroundId": 0, "pixelCenters": "i+0.5,j+0.5",
            "intrinsics": {"width": WIDTH, "height": HEIGHT, "fx": 7.5, "fy": 7.5, "cx": 6.5, "cy": 5.5,
                           "nearMeters": 0.1, "farMeters": 12.0},
            "channels": {"R": "scene-linear FLOAT", "G": "scene-linear FLOAT", "B": "scene-linear FLOAT",
                         "Z": "axial metres FLOAT; zero invalid/background", "InstanceID": "UINT", "ClassID": "UINT"},
        }
        if split_style == "frames":
            metadata["split"] = ("train", "validation", "test")[index]
        channel_types = CHANNEL_TYPES
        if bim:
            metadata["version"] = 1
            metadata.pop("sourceKind")
            metadata["channels"]["SemanticID"] = metadata["channels"].pop("ClassID")
            metadata["channels"]["GroundTruthZ"] = "axial metres FLOAT"
            channel_types = dict(sorted(
                (name, kind) for name, kind in (CHANNEL_TYPES | {"GroundTruthZ": 2, "SemanticID": 0}).items()
                if name != "ClassID"
            ))
        write_json(dataset / f"{sample_name(index)}.json", metadata)
        write_exr(dataset / f"{sample_name(index)}.exr", masks, channel_types=channel_types)


def read_png_rgb(path):
    """Inspect the small test images with standard PNG filters, row by row."""
    payload = path.read_bytes()
    assert payload.startswith(b"\x89PNG\r\n\x1a\n"), path
    cursor, parts = 8, []
    while cursor < len(payload):
        size, kind = struct.unpack_from(">I4s", payload, cursor)
        start = cursor + 8
        content = payload[start:start + size]
        assert zlib.crc32(kind + content) == struct.unpack_from(">I", payload, start + size)[0], (path, kind)
        cursor = start + size + 4
        if kind == b"IHDR":
            width, height, depth, color_type, compression, filter_type, interlace = struct.unpack(">2I5B", content)
            assert (depth, color_type, compression, filter_type, interlace) == (8, 2, 0, 0, 0), path
        elif kind == b"IDAT":
            parts.append(content)
        elif kind == b"IEND":
            break
    scanlines = zlib.decompress(b"".join(parts))
    assert len(scanlines) == height * (width * 3 + 1), path
    stride = width * 3
    previous = bytearray(stride)
    rows = []
    for offset in range(0, len(scanlines), stride + 1):
        code = scanlines[offset]
        assert 0 <= code <= 4
        row = bytearray(scanlines[offset + 1:offset + stride + 1])
        for i, value in enumerate(row):
            left = row[i - 3] if i >= 3 else 0
            above = previous[i]
            diagonal = previous[i - 3] if i >= 3 else 0
            prediction = left + above - diagonal
            paeth = min((left, above, diagonal), key=lambda value: abs(prediction - value))
            row[i] = (value + (0, left, above, (left + above) // 2, paeth)[code]) % 256
        rows.append(tuple(tuple(row[i:i + 3]) for i in range(0, stride, 3)))
        previous = row
    return width, height, rows


def decode_coco_rle(segmentation, width, height):
    assert segmentation["size"] == [height, width], segmentation
    runs = segmentation["counts"]
    assert runs and sum(runs) == width * height and all(type(length) is int and length >= 0 for length in runs), runs
    mask, cursor = set(), 0
    for index, run in enumerate(runs):
        if index % 2:
            mask.update((position // height, position % height) for position in range(cursor, cursor + run))
        cursor += run
    return mask


def visible_bbox(mask):
    xs, ys = zip(*mask)
    return [min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1]


def yolo_boxes(rows, width, height):
    for class_index, center_x, center_y, box_width, box_height in rows:
        assert int(class_index) == class_index
        assert 0 <= center_x <= 1 and 0 <= center_y <= 1 and 0 < box_width <= 1 and 0 < box_height <= 1
        yield (int(class_index), ((center_x - box_width / 2) * width, (center_y - box_height / 2) * height,
                                  box_width * width, box_height * height))


def assert_boxes(actual, expected):
    actual = sorted(actual)
    expected = sorted(expected)
    assert len(actual) == len(expected), (actual, expected)
    for (actual_class, actual_box), (expected_class, expected_box) in zip(actual, expected, strict=True):
        assert actual_class == expected_class, (actual, expected)
        assert all(math.isclose(x, y, rel_tol=0.0, abs_tol=0.001) for x, y in zip(actual_box, expected_box)), (actual, expected)


def read_with_independent_libraries(output, split, expected_by_filename):
    """Read the published files with pycocotools and Ultralytics 8.2.2."""
    from pycocotools.coco import COCO
    from ultralytics.data.utils import img2label_paths, verify_image_label
    import yaml

    mapping = read_json(output / "class-map.json")
    config = yaml.safe_load((output / "dataset.yaml").read_text(encoding="utf-8"))
    names = config["names"]
    if isinstance(names, dict):
        names = [names[index] for index in range(len(names))]
    assert names == [row["name"] for row in mapping], names
    category_to_index = {row["cocoCategoryId"]: row["yoloClassIndex"] for row in mapping}
    with (output / "annotations" / f"instances_{split}.json").open("r", encoding="utf-8") as count:
        category_count = len(json.load(count)["categories"])
    assert category_count == len(mapping)
    coco = COCO(str(output / "annotations" / f"instances_{split}.json"))
    assert set(coco.getCatIds()) == set(category_to_index)
    results = {}
    for image in coco.loadImgs(coco.getImgIds()):
        filename = Path(image["file_name"]).name
        width, height = image["width"], image["height"]
        expected = expected_by_filename[filename]
        annotations = coco.loadAnns(coco.getAnnIds(imgIds=[image["id"]]))
        masks = {}
        expected_boxes = []
        for annotation in annotations:
            instance = annotation["instance_id"]
            ys, xs = coco.annToMask(annotation).nonzero()
            mask = set(zip(map(int, xs), map(int, ys)))
            assert mask == expected[instance], (filename, instance, len(mask), len(expected[instance]))
            assert annotation["area"] == len(mask) and annotation["bbox"] == visible_bbox(mask), annotation
            masks[instance] = mask
            expected_boxes.append((category_to_index[annotation["category_id"]], annotation["bbox"]))
        assert masks == expected, filename

        png = output / image["file_name"]
        txt, = img2label_paths([str(png)])
        assert Path(txt) == output / "labels" / split / Path(filename).with_suffix(".txt")
        receipt = verify_image_label((str(png), txt, "", False, len(mapping), 0, 0))
        loaded, rows, shape = receipt[:3]
        assert loaded is not None and tuple(shape) == (height, width), receipt[-1]
        boxes = list(yolo_boxes(rows, width, height))
        assert_boxes(boxes, expected_boxes)
        results[filename] = png, masks, boxes
    assert set(results) == set(expected_by_filename)
    return results


class AnnotationExportTests(unittest.TestCase):
    external_readers = False

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="sensor-annotation-export-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)

    def export(self, dataset, output, *options):
        result = run_export(dataset, output, *options)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((output / "export.json").is_file())

    def test_visible_geometry_classes_image_conversion_and_background(self):
        dataset, output = self.work / "source", self.work / "export"
        write_fixture(dataset)
        self.export(dataset, output)
        self.assertEqual(read_json(output / "class-map.json"), EXPECTED_CLASS_MAP)
        raw_to_coco = {row["sourceClassId"]: row["cocoCategoryId"] for row in EXPECTED_CLASS_MAP}
        raw_to_yolo = {row["sourceClassId"]: row["yoloClassIndex"] for row in EXPECTED_CLASS_MAP}
        for split, index in EXPECTED_SPLITS.items():
            with self.subTest(split=split):
                coco = read_json(output / "annotations" / f"instances_{split}.json")
                self.assertEqual({entry["source_category_id"]: entry["id"] for entry in coco["categories"]}, raw_to_coco)
                image, = coco["images"]
                stem = sample_name(index)
                self.assertEqual(image["file_name"], f"images/{split}/{stem}.png")
                self.assertEqual((image["width"], image["height"]), (WIDTH, HEIGHT))
                png = output / image["file_name"]
                width, height, pixels = read_png_rgb(png)
                self.assertEqual((width, height), (WIDTH, HEIGHT))
                self.assertEqual(pixels[0][0], (0, 10, 118))
                self.assertEqual(pixels[-1][-1], (255, 0, 255))
                self.assertEqual(pixels[2][1], (0, 255, 0))

                expected = TEST_MASKS[index]
                observed = {}
                for annotation in coco["annotations"]:
                    instance = annotation["instance_id"]
                    self.assertEqual(annotation["image_id"], image["id"])
                    self.assertNotIn(instance, observed)
                    self.assertEqual(annotation["category_id"], raw_to_coco[CLASSES[instance]])
                    self.assertEqual(annotation["iscrowd"], 0)
                    self.assertEqual(annotation["bbox"], visible_bbox(expected[instance]))
                    self.assertEqual(annotation["area"], len(expected[instance]))
                    observed[instance] = decode_coco_rle(annotation["segmentation"], width, height)
                self.assertEqual(observed, expected)

                text_labels = output / "labels" / split / f"{stem}.txt"
                rows = [tuple(map(float, row.split())) for row in text_labels.read_text(encoding="utf-8").splitlines()]
                assert_boxes(yolo_boxes(rows, width, height),
                             [(raw_to_yolo[CLASSES[instance]], visible_bbox(mask)) for instance, mask in expected.items()])

    def test_manifest_per_frame_and_explicit_split_paths_agree(self):
        assignments = self.work / "assignments.json"
        write_json(assignments, {"train": [0], "val": [1], "test": [2]})
        outputs = []
        for style in ("manifest", "frames", "explicit"):
            dataset, output = self.work / style, self.work / f"out-{style}"
            write_fixture(dataset, split_style=style)
            self.export(dataset, output, *(("--splits", assignments) if style == "explicit" else ()))
            outputs.append(output)
        for directory in ("images", "labels", "annotations"):
            for path in (outputs[0] / directory).rglob("*"):
                if path.is_file():
                    relative = path.relative_to(outputs[0])
                    self.assertTrue(all((root / relative).read_bytes() == path.read_bytes() for root in outputs))

    def test_bim_v1_semantic_and_ground_truth_depth_channels(self):
        dataset, output = self.work / "bim-v1", self.work / "export"
        write_fixture(dataset, bim=True)
        self.export(dataset, output)
        receipt = read_json(output / "export.json")
        self.assertEqual(receipt["sourceKind"], "bim")
        category_map = {CLASSES[instance]: BIM_NAMES[instance] for instance in CLASSES}
        self.assertEqual({row["sourceClassId"]: row["name"] for row in read_json(output / "class-map.json")},
                         category_map)
        coco = read_json(output / "annotations" / "instances_train.json")
        self.assertEqual({row["instance_id"] for row in coco["annotations"]}, set(TEST_MASKS[0]))
        for annotation in coco["annotations"]:
            mask = TEST_MASKS[0][annotation["instance_id"]]
            self.assertEqual(annotation["area"], len(mask))
            self.assertEqual(annotation["bbox"], visible_bbox(mask))
            self.assertEqual(decode_coco_rle(annotation["segmentation"], WIDTH, HEIGHT), mask)
        yolo = output / "labels" / "train" / f"{sample_name(0)}.txt"
        rows = [tuple(map(float, row.split())) for row in yolo.read_text(encoding="utf-8").splitlines()]
        assert_boxes(yolo_boxes(rows, WIDTH, HEIGHT), [(0, [12, 10, 1, 1]), (2, [0, 1, 5, 5])])

    def test_unsplit_capture_uses_train_and_existing_outputs_are_preserved(self):
        dataset, output = self.work / "unsplit", self.work / "export"
        write_fixture(dataset, split_style="none")
        self.export(dataset, output)
        coco = read_json(output / "annotations" / "instances_train.json")
        self.assertEqual({image["file_name"] for image in coco["images"]},
                         {f"images/train/{sample_name(index)}.png" for index in range(len(TEST_MASKS))})
        sentinel = output / "user.txt"
        sentinel.write_bytes(b"keep")
        previous_exports = {path.relative_to(output): path.read_bytes() for path in output.rglob("*") if path.is_file()}
        again = run_export(dataset, output)
        self.assertNotEqual(again.returncode, 0)
        self.assertEqual({path.relative_to(output): path.read_bytes() for path in output.rglob("*") if path.is_file()},
                         previous_exports)

    def test_inconsistent_dataset_is_rejected_without_publication(self):
        frame = sample_name(1)
        def bad_metadata(dataset, field, value):
            path = dataset / f"{frame}.json"
            metadata = read_json(path)
            metadata[field] = value
            write_json(path, metadata)

        cases = {
            "unexpected-instance": lambda path: write_exr(path / f"{frame}.exr", {PART + 40: {(1, 1)}},
                                                          class_overrides={(1, 1): CLASSES[PART]}),
            "wrong-class": lambda path: write_exr(path / f"{frame}.exr", {PART: {(1, 1)}},
                                                class_overrides={(1, 1): CLASSES[PIN]}),
            "nonzero-class-on-background": lambda path: write_exr(path / f"{frame}.exr", {},
                                                                  class_overrides={(1, 1): CLASSES[PIN]}),
            "float-instance-ids": lambda path: write_exr(path / f"{frame}.exr", {PART: {(1, 1)}},
                                                        channel_types=CHANNEL_TYPES | {"InstanceID": 2}),
            "wrong-image-grid": lambda path: write_exr(path / f"{frame}.exr", {}, width=WIDTH + 1),
            "wrong-sample-index": lambda path: bad_metadata(path, "sampleIndex", 99),
        }
        for name, invalidate in cases.items():
            with self.subTest(case=name):
                dataset, output = self.work / name, self.work / f"out-{name}"
                write_fixture(dataset)
                invalidate(dataset)
                result = run_export(dataset, output)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(frame, result.stderr)
                self.assertFalse(output.exists())

    def test_incomplete_and_duplicate_split_assignments_are_rejected(self):
        dataset = self.work / "source"
        write_fixture(dataset, split_style="none")
        for name, assignments in (
            ("incomplete", {"train": [0], "val": [1]}),
            ("duplicate", {"train": [0, 1], "val": [1], "test": [2]}),
        ):
            with self.subTest(case=name):
                source, output = self.work / f"{name}.json", self.work / name
                write_json(source, assignments)
                result = run_export(dataset, output, "--splits", source)
                self.assertNotEqual(result.returncode, 0)
                self.assertRegex(result.stderr.lower(), "split|assign")
                self.assertFalse(output.exists())

    def test_optional_real_coco_and_yolo_readers(self):
        if not self.external_readers:
            self.skipTest("pass --external-readers to validate with pycocotools and Ultralytics 8.2.2")
        dataset, output = self.work / "source", self.work / "export"
        write_fixture(dataset)
        self.export(dataset, output)
        for split, index in EXPECTED_SPLITS.items():
            read_with_independent_libraries(output, split, {f"{sample_name(index)}.png": TEST_MASKS[index]})


def draw_review(path, png, coco_masks, yolo_boxes_for_image):
    from PIL import Image, ImageDraw

    source = Image.open(png).convert("RGB")
    width, height = source.size
    scale = max(1, min(5, 650 // max(width, height)))
    source = source.resize((width * scale, height * scale), Image.Resampling.NEAREST)
    palette = [(68, 199, 243), (255, 207, 86), (255, 131, 148), (132, 231, 163)]
    mask_canvas = source.convert("RGBA")
    mask_layer = Image.new("RGBA", source.size)
    mask_draw = ImageDraw.Draw(mask_layer)
    for index, mask in enumerate(coco_masks.values()):
        color = (*palette[index % len(palette)], 142)
        for x, y in mask:
            mask_draw.rectangle((x * scale, y * scale, (x + 1) * scale - 1, (y + 1) * scale - 1), fill=color)
    mask_canvas = Image.alpha_composite(mask_canvas, mask_layer)

    box_canvas = source.copy()
    box_draw = ImageDraw.Draw(box_canvas)
    for class_index, (x, y, w, h) in yolo_boxes_for_image:
        color = palette[class_index % len(palette)]
        box_draw.rectangle((round(x * scale), round(y * scale),
                            round((x + w) * scale) - 1, round((y + h) * scale) - 1),
                           outline=color, width=2)
    gap, top = 16, 38
    canvas = Image.new("RGB", (2 * source.width + 3 * gap, source.height + top + gap), (24, 30, 40))
    headings = ImageDraw.Draw(canvas)
    headings.text((gap, 13), "COCO visible masks", fill=(235, 239, 246), font_size=17)
    headings.text((source.width + 2 * gap, 13), "YOLO detection boxes", fill=(235, 239, 246), font_size=17)
    canvas.paste(mask_canvas, (gap, top))
    canvas.paste(box_canvas, (source.width + 2 * gap, top))
    canvas.save(path)


def review_native_capture(dataset, output):
    # Existing validation code is independent from the production EXR reader.
    sys.path.insert(0, str(ROOT / "tests" / "validation"))
    from bim_sensor_camera_runtime_regression import read_exr

    dataset_manifest = read_json(dataset / "dataset.json")
    assert dataset_manifest["sourceKind"] == "gltf", "review expects a real glTF sensor capture"
    result = run_export(dataset, output)
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    predictions = {}
    for index in range(dataset_manifest["frameCount"]):
        metadata = read_json(dataset / (dataset_manifest["frameMetadataPattern"] % index))
        channels = {name: 0 if name in {"InstanceID", "ClassID"} else 2 for name in metadata["channels"]}
        width, height = metadata["intrinsics"]["width"], metadata["intrinsics"]["height"]
        depth_and_ids = read_exr(dataset / (dataset_manifest["frameImagePattern"] % index),
                                 expected_channels=channels, width=width, height=height)
        mask = collections.defaultdict(set)
        for y, row in enumerate(depth_and_ids["InstanceID"]):
            for x, instance in enumerate(row):
                if instance:
                    mask[instance].add((x, y))
        predictions[f"{sample_name(index)}.png"] = dict(mask)
    reviewed = read_with_independent_libraries(output, "train", predictions)
    first, masks, boxes = reviewed[f"{sample_name(0)}.png"]
    receipt = {str(instance): {"area": len(mask), "bbox": visible_bbox(mask)} for instance, mask in masks.items()}
    write_json(output / "independent-reader-review.json", receipt)
    draw_review(output / "independent-reader-overlay.png", first, masks, boxes)
    print(f"Independent COCO and YOLO readers verified {len(reviewed)} recorded frames")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--external-readers", action="store_true")
    parser.add_argument("--review-source", type=Path)
    parser.add_argument("--review-output", type=Path)
    args, unittest_args = parser.parse_known_args()
    if bool(args.review_source) != bool(args.review_output):
        parser.error("--review-source and --review-output are required together")
    if args.external_readers or args.review_source:
        with tempfile.TemporaryDirectory(prefix="sensor-annotation-readers-") as environment:
            os.environ.setdefault("YOLO_CONFIG_DIR", environment)
            os.environ.setdefault("MPLCONFIGDIR", str(Path(environment) / "matplotlib"))
            os.environ.setdefault("YOLO_AUTOINSTALL", "false")
            if args.review_source:
                review_native_capture(args.review_source, args.review_output)
                return 0
            AnnotationExportTests.external_readers = True
            return int(not unittest.main(argv=[sys.argv[0], *unittest_args], exit=False).result.wasSuccessful())
    return int(not unittest.main(argv=[sys.argv[0], *unittest_args], exit=False).result.wasSuccessful())


if __name__ == "__main__":
    raise SystemExit(main())
