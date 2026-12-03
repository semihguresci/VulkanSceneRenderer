"""Verify offline BOP assembly and reject inconsistent native receipts."""

import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

from sensor_annotation_export_tests import (
    HEIGHT, HIDDEN, PART, PART_MASK, PIN, ROOT, WIDTH, read_json, read_png_rgb, write_fixture, write_json,
)


EXPORTER = ROOT / "tools" / "export_bop_dataset.py"
TRIANGLE = """ply
format ascii 1.0
element vertex 3
property float x
property float y
property float z
property float nx
property float ny
property float nz
element face 1
property list uchar int vertex_indices
end_header
-100 -100 0 0 0 1
100 -100 0 0 0 1
-100 100 0 0 0 1
3 0 1 2
"""
RIGID_COLUMNS = [[0, 1, 0, 0], [-1, 0, 0, 0], [0, 0, 1, 0], [.1, .2, -3, 1]]


def _bbox(points):
    if not points:
        return [-1, -1, -1, -1]
    xs, ys = zip(*points)
    return [min(xs), min(ys), max(xs) - min(xs), max(ys) - min(ys)]


def _packed(points):
    mask = bytearray((WIDTH * HEIGHT + 7) // 8)
    for x, y in points:
        if 0 <= x < WIDTH and 0 <= y < HEIGHT:
            i = y * WIDTH + x
            mask[i // 8] |= 1 << (i % 8)
    return mask


def prepare_capture(root):
    write_fixture(root, split_style="none")
    manifest_path = root / "dataset.json"
    manifest = read_json(manifest_path)
    manifest["bopGeometry"] = "bop-geometry.json"
    manifest["splits"] = {"test": [0], "validation": [2], "train": [1]}
    write_json(manifest_path, manifest)
    (root / "bop").mkdir()
    models = []
    for model in (1, 2):
        relative = f"bop/model-{model}.ply"
        (root / relative).write_text(TRIANGLE, encoding="ascii", newline="\n")
        models.append({"modelId": model, "mesh": relative, "modelsInfo": {
            "min_x": -100, "min_y": -100, "min_z": 0, "size_x": 200, "size_y": 200,
            "size_z": 0, "diameter": 200 * 2**.5}})
    write_json(root / "bop-geometry.json", {
        "schema": "container.bop-geometry", "version": 1, "frameMaskPattern": "bop/frame-%08d.json",
        "models": models, "instances": [{"instanceId": key, "modelId": model, "worldFromModel": RIGID_COLUMNS}
                                         for key, model in ((HIDDEN, 2), (PART, 1), (PIN, 1))],
    })
    for frame in range(3):
        metadata_path = root / f"frame-{frame:08d}.json"
        metadata = read_json(metadata_path)
        metadata.update(worldFromCamera=[[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [.1, 0, 0, 1]],
                        worldFrame="REP-103 metres", matrixLayout="column-major", cameraAxes="+X right, +Y up, -Z forward")
        write_json(metadata_path, metadata)
        masks = []
        part = {(x, y) for x in range(-2, 5) for y in range(1, 6)} if frame == 0 else set()
        pin = ({(12, 10)}, set(), {(0, 0)})[frame]
        hidden = {(6, 8), (7, 8), (6, 9), (7, 9)}
        for instance, isolated in ((PART, part), (PIN, pin), (HIDDEN, hidden)):
            relative = f"bop/mask-{frame:08d}-{instance:010d}.bin"
            (root / relative).write_bytes(_packed(isolated))
            masks.append({"instanceId": instance, "mask": relative, "pxCountAll": len(isolated),
                          "bboxObj": _bbox(isolated)})
        write_json(root / f"bop/frame-{frame:08d}.json", {"sampleIndex": frame, "masks": masks})


def read_gray(path, bit_depth):
    raw = path.read_bytes()
    cursor, parts = 8, []
    while cursor < len(raw):
        size, kind = struct.unpack_from(">I4s", raw, cursor)
        content = raw[cursor + 8:cursor + 8 + size]
        cursor += size + 12
        if kind == b"IHDR":
            assert struct.unpack(">IIBBBBB", content) == (WIDTH, HEIGHT, bit_depth, 0, 0, 0, 0)
        elif kind == b"IDAT":
            parts.append(content)
    rows = zlib.decompress(b"".join(parts))
    stride = 1 + WIDTH * (bit_depth // 8)
    assert len(rows) == HEIGHT * stride and not any(rows[::stride])
    fmt = "B" if bit_depth == 8 else "H"
    return [struct.unpack_from(f">{WIDTH}{fmt}", rows, offset + 1) for offset in range(0, len(rows), stride)]


@unittest.skipUnless(importlib.util.find_spec("numpy"), "BOP export requires NumPy")
class BopDatasetExport(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        work = Path(temporary.name)
        self.capture = work / "capture"
        self.output = work / "bop"
        prepare_capture(self.capture)

    def run_export(self, scale=.125):
        return subprocess.run([sys.executable, "-B", str(EXPORTER), "--dataset", str(self.capture),
                               "--output", str(self.output), "--depth-scale", str(scale)],
                              capture_output=True, text=True, timeout=30)

    def test_scenewise_depth_masks_poses_truncation_and_duplicate_targets(self):
        result = self.run_export()
        self.assertEqual(result.returncode, 0, result.stderr)
        scene = self.output / "test" / "000000"
        self.assertTrue((self.output / "train/000000/rgb/000001.png").is_file())
        self.assertTrue((self.output / "val/000000/rgb/000002.png").is_file())
        self.assertEqual(read_json(scene / "scene_camera.json")["0"]["cam_K"],
                         [7.5, 0., 6., 0., 7.5, 5., 0., 0., 1.])
        poses = read_json(scene / "scene_gt.json")["0"]
        self.assertEqual([pose["obj_id"] for pose in poses], [1, 1, 2])
        self.assertEqual(poses[0]["cam_R_m2c"], [0., -1., 0., -1., 0., 0., 0., 0., -1.])
        self.assertEqual(poses[0]["cam_t_m2c"], [0., -200., 3000.])
        self.assertEqual(read_json(scene / "scene_gt_info.json")["0"], [
            {"bbox_obj": [-2, 1, 6, 4], "bbox_visib": [0, 1, 4, 4], "px_count_all": 35,
             "px_count_valid": 25, "px_count_visib": 21, "visib_fract": .6},
            {"bbox_obj": [12, 10, 0, 0], "bbox_visib": [12, 10, 0, 0], "px_count_all": 1,
             "px_count_valid": 1, "px_count_visib": 1, "visib_fract": 1.},
            {"bbox_obj": [-1, -1, -1, -1], "bbox_visib": [-1, -1, -1, -1], "px_count_all": 4,
             "px_count_valid": 0, "px_count_visib": 0, "visib_fract": 0.},
        ])
        depth = read_gray(scene / "depth/000000.png", 16)
        self.assertEqual((depth[0][0], depth[2][1], depth[1][0]), (0, 16000, 24000))
        _, _, pixels = read_png_rgb(scene / "rgb/000000.png")
        self.assertEqual(pixels[2][1], (0, 255, 0))
        full = read_gray(scene / "mask/000000_000000.png", 8)
        visible = read_gray(scene / "mask_visib/000000_000000.png", 8)
        self.assertEqual(sum(sum(row) for row in full) // 255, 25)
        self.assertEqual({(x, y) for y, row in enumerate(visible) for x, value in enumerate(row) if value}, PART_MASK)
        self.assertEqual(read_json(self.output / "test_targets_bop19.json"),
                         [{"scene_id": 0, "im_id": 0, "obj_id": 1, "inst_count": 2}])
        self.assertEqual((self.output / "models/obj_000001.ply").read_text(), TRIANGLE)

    def test_unrepresentable_depth_and_invalid_mask_receipt_leave_no_export(self):
        result = self.run_export(.01)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not fit uint16", result.stderr)
        self.assertFalse(self.output.exists())
        path = self.capture / "bop/frame-00000000.json"
        data = read_json(path)
        data["masks"][0]["mask"] = "../outside.bin"
        write_json(path, data)
        result = self.run_export()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid capture-relative path", result.stderr)
        self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
