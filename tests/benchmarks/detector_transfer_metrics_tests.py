"""CPU checks for held-out split leakage and visible-box detector metrics."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from detector_transfer_metrics import score
from run_detector_transfer import DATASET_SCHEMA, read_inputs


CLASSES = [{"id": 7, "name": "T-LESS 07"}]
BOX = {"classId": 7, "xyxy": [0, 0, 10, 10], "visibility": .42}
ROW = {"id": "frame", "group": "scene-08", "width": 32, "height": 32, "boxes": [BOX],
       "conditions": {"lighting": "lower-luminance", "background": "higher-contrast"}}


def manifest(directory, label, content, group):
    image = directory / f"{label}.png"
    image.write_bytes(content)
    path = directory / f"{label}.json"
    path.write_text(json.dumps({"schema": DATASET_SCHEMA, "version": 1, "classes": CLASSES,
                                "images": [{**ROW, "id": label, "file": image.name, "group": group}]}),
                    encoding="utf-8")
    return path


class DetectorMetricsTests(unittest.TestCase):
    def test_duplicates_are_false_positives_at_the_operating_point(self):
        predictions = {"frame": [{**BOX, "score": .92}, {**BOX, "score": .41}]}
        result = score([ROW], predictions, CLASSES)
        self.assertEqual(result["mAP50To95"], 1)
        self.assertEqual(result["perClass"]["7"]["precision"], .5)
        self.assertEqual(result["perClass"]["7"]["recall"], 1)
        self.assertEqual(result["errors"]["strata"]["occlusion"]["severe"]["matched"], 1)

    def test_iou_average_and_operating_threshold_use_different_axes(self):
        predictions = {"frame": [{"classId": 7, "xyxy": [0, 0, 10, 6.25], "score": .24}]}
        result = score([ROW], predictions, CLASSES)
        self.assertEqual(result["mAP50"], 1)
        self.assertAlmostEqual(result["mAP50To95"], .3)
        self.assertEqual(result["perClass"]["7"]["recall"], 0)
        self.assertEqual(result["errors"]["representativeMisses"][0]["reason"], "below-operating-score")

    def test_cross_class_overlap_is_reported_as_a_confusion(self):
        classes = [*CLASSES, {"id": 9, "name": "T-LESS 09"}]
        other = {**BOX, "classId": 9, "xyxy": [12, 12, 20, 20]}
        predictions = {"frame": [{**BOX, "classId": 9, "score": .95}, {**other, "score": .90}]}
        result = score([{**ROW, "boxes": [BOX, other]}], predictions, classes)
        self.assertEqual(result["perClass"]["7"]["recall"], 0)
        self.assertEqual(result["perClass"]["9"]["precision"], .5)
        self.assertEqual(result["errors"]["representativeMisses"][0]["reason"], "wrong-class-overlap")

    def test_detects_reused_images_even_if_groups_differ(self):
        with TemporaryDirectory() as root:
            path = Path(root)
            args = SimpleNamespace(real_train=manifest(path, "train", b"reused", "scene-02"),
                                   real_test=manifest(path, "test", b"reused", "scene-08"),
                                   synthetic_train=manifest(path, "synthetic", b"cad", "layout-01"))
            with self.assertRaisesRegex(ValueError, "held-out real image is also present"):
                read_inputs(args)

    def test_detects_shared_acquisition_groups_even_for_distinct_images(self):
        with TemporaryDirectory() as root:
            path = Path(root)
            args = SimpleNamespace(real_train=manifest(path, "train", b"rgb-a", "scene-08"),
                                   real_test=manifest(path, "test", b"rgb-b", "scene-08"),
                                   synthetic_train=manifest(path, "synthetic", b"cad", "layout-01"))
            with self.assertRaisesRegex(ValueError, "acquisition groups overlap"):
                read_inputs(args)


if __name__ == "__main__":
    unittest.main()
