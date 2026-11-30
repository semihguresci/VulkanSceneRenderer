"""Check visible-mask COCO and YOLO geometry at the format boundary."""

from itertools import product
from pathlib import Path
import sys
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from sensor_annotation_formats import Category, category_mapping, frame_annotations


def decode_coco_mask(segmentation):
    height, width = segmentation["size"]
    columns = []
    for run, length in enumerate(segmentation["counts"]):
        columns.extend([run % 2] * length)
    assert len(columns) == width * height
    return {(x, y) for x, y in product(range(width), range(height)) if columns[x * height + y]}


class SensorAnnotationFormatTests(unittest.TestCase):
    def test_coco_runs_cover_every_pixel_pattern_and_yolo_boxes_match(self):
        width, height = 3, 2
        instance_id, semantic_id = 4_294_967_295, 4_000_000_001
        categories = category_mapping({semantic_id: "Target", 10: "Unknown to this frame"})
        self.assertEqual(list(categories.values()), [Category("Unknown to this frame", 1, 0), Category("Target", 2, 1)])
        for occupied in product((0, 1), repeat=width * height):
            plane = [instance_id if bit else 0 for bit in occupied]
            annotations, yolo = frame_annotations(plane, width, height, {instance_id: semantic_id}, categories, 7, 12)
            expected_pixels = {(i % width, i // width) for i, active in enumerate(occupied) if active}
            if not expected_pixels:
                self.assertEqual(annotations, [])
                self.assertEqual(yolo, "")
                continue

            record, = annotations
            self.assertEqual((record["id"], record["image_id"], record["category_id"], record["instance_id"]),
                             (12, 7, 2, instance_id))
            self.assertEqual(record["iscrowd"], 0)
            self.assertEqual(record["area"], len(expected_pixels))
            self.assertEqual(record["segmentation"]["size"], [height, width])
            self.assertEqual(decode_coco_mask(record["segmentation"]), expected_pixels)
            xs, ys = zip(*expected_pixels)
            left, top = min(xs), min(ys)
            right, bottom = max(xs) + 1, max(ys) + 1
            self.assertEqual(record["bbox"], [left, top, right - left, bottom - top])
            self.assertTrue(yolo.endswith("\n"))
            label, x, y, w, h = yolo.split()
            self.assertEqual(label, "1")
            x, y, w, h = map(float, (x, y, w, h))
            for actual, expected in zip(((x - w / 2) * width, (y - h / 2) * height,
                                         (x + w / 2) * width, (y + h / 2) * height),
                                        (left, top, right, bottom), strict=True):
                self.assertAlmostEqual(actual, expected, places=13)

    def test_distinct_instances_keep_their_exact_masks_and_identical_yolo_rows(self):
        a, b = 4_026_122_091, 3_000_010_283
        annotations, yolo = frame_annotations([a, 0, b, 0, 0, 0, b, 0, a], 3, 3,
                                               {a: 1, b: 1}, category_mapping({1: "Panel"}), 1, 1)
        self.assertEqual([record["instance_id"] for record in annotations], [b, a])
        self.assertEqual(decode_coco_mask(annotations[0]["segmentation"]), {(2, 0), (0, 2)})
        self.assertEqual(decode_coco_mask(annotations[1]["segmentation"]), {(0, 0), (2, 2)})
        self.assertEqual(yolo.splitlines(), ["0 0.5 0.5 1 1", "0 0.5 0.5 1 1"])

    def test_instance_missing_from_manifest_is_reported(self):
        with self.assertRaisesRegex(ValueError, "Visible instance ID 41 is absent"):
            frame_annotations([41], 1, 1, {42: 3}, category_mapping({3: "Panel"}), 1, 1)
        with self.assertRaisesRegex(ValueError, "references unknown semantic class 4"):
            frame_annotations([41], 1, 1, {41: 4}, category_mapping({3: "Panel"}), 1, 1)


if __name__ == "__main__":
    unittest.main()
