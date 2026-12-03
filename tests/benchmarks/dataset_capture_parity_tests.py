"""Exercise parity failure cases independently of Vulkan."""

import json
from pathlib import Path
import struct
import tempfile
import unittest

from dataset_capture_parity import EXR_CHANNELS, FRAME_FIELDS, MANIFEST_FIELDS, compare_captures


INSTANCE, CLASS = 4_000_000_001, 3_000_000_003


def write_exr(path, values, channel_types):
    def attribute(name, kind, value):
        return f"{name}\0{kind}\0".encode("ascii") + struct.pack("<I", len(value)) + value

    channels = b"".join(name.encode("ascii") + b"\0" + struct.pack("<iB3xii", kind, 0, 1, 1)
                        for name, kind in channel_types.items()) + b"\0"
    window = struct.pack("<4i", 0, 0, 1, 0)
    header = (struct.pack("<II", 20000630, 2) + attribute("channels", "chlist", channels)
              + attribute("compression", "compression", b"\0") + attribute("dataWindow", "box2i", window)
              + attribute("displayWindow", "box2i", window) + b"\0")
    row = b"".join(struct.pack("<2I" if kind == 0 else "<2f", *values.get(name, (0, 0)))
                   for name, kind in channel_types.items())
    path.write_bytes(header + struct.pack("<QiI", len(header) + 8, 0, len(row)) + row)


def write_capture(directory, *, values=None, channel_types=EXR_CHANNELS, cx=1.0, compiler="fixture"):
    directory.mkdir()
    source = {"primary": {"sha256": "a" * 64, "byteSize": 40}, "dependencies": [],
              "metersPerSourceUnit": 1.0, "sceneIndex": 0}
    manifest = MANIFEST_FIELDS | {"frameCount": 1, "sceneSource": source, "build": {"compiler": compiler},
                                  "normals": {"channels": ["N.X", "N.Y", "N.Z"], "type": "FLOAT",
                                              "space": "REP-103 world"}}
    labels = {"schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0, "source": source,
              "classes": [{"semanticId": CLASS, "name": "Panel"}],
              "instances": [{"instanceId": key, "semanticId": CLASS} for key in (INSTANCE, INSTANCE + 1)]}
    frame = FRAME_FIELDS | {
        "sampleIndex": 0, "tick": 0, "seconds": 0,
        "intrinsics": {"width": 2, "height": 1, "fx": 2.0, "fy": 2.0, "cx": cx, "cy": 0.5,
                       "nearMeters": 0.1, "farMeters": 5.0},
        "worldFromCamera": [[0, -1, 0, 0], [0, 0, 1, 0], [-1, 0, 0, 0], [0, 0, 0, 1]],
        "channels": {name: "UINT" if kind == 0 else "FLOAT" for name, kind in EXR_CHANNELS.items()},
    }
    for filename, document in (("dataset.json", manifest), ("labels.json", labels), ("frame-00000000.json", frame)):
        (directory / filename).write_text(json.dumps(document), encoding="utf-8")
    pixels = {"InstanceID": (INSTANCE, 0), "ClassID": (CLASS, 0), "Z": (2, 0), "N.X": (-1, 0), "R": (1, 0)}
    write_exr(directory / "frame-00000000.exr", pixels | (values or {}), channel_types)


class DatasetCaptureParityTests(unittest.TestCase):
    def compare(self, **candidate):
        with tempfile.TemporaryDirectory(prefix="dataset-parity-") as directory:
            first, second = Path(directory) / "first", Path(directory) / "second"
            write_capture(first)
            write_capture(second, **candidate)
            return compare_captures(first, second)

    def test_build_provenance_and_acceptable_full_pixel_deltas(self):
        result = self.compare(compiler="different", values={"R": (1.002, 0.002)})
        self.assertTrue(result["passed"])
        self.assertEqual((result["edgeMaskPixels"], result["comparedPixels"]), (0, 2))
        self.assertEqual(result["candidateProvenance"]["build"], {"compiler": "different"})
        self.assertGreater(result["frames"][0]["floatChannels"]["R"]["maxAbsoluteError"], 0)

    def test_adjacent_wide_uint_ids_remain_distinct(self):
        result = self.compare(values={"InstanceID": (INSTANCE + 1, 0)})
        self.assertFalse(result["passed"])
        actual = result["frames"][0]["ids"]["InstanceID"]
        self.assertEqual(actual["mismatches"], 1)
        self.assertEqual(actual["firstMismatch"], {"x": 0, "y": 0, "reference": INSTANCE, "candidate": INSTANCE + 1})

    def test_float_storage_cannot_pass_as_native_uint(self):
        with self.assertRaisesRegex(ValueError, "invalid calibrated FLOAT/UINT scanline EXR"):
            self.compare(channel_types=EXR_CHANNELS | {"InstanceID": 2})

    def test_background_pixels_and_nonfinite_pairs_are_checked(self):
        result = self.compare(values={"Z": (2, 0.01), "N.X": (-1, 0.01), "R": (1, float("nan"))})
        self.assertFalse(result["passed"])
        errors = result["frames"][0]["floatChannels"]
        self.assertEqual(errors["Z"]["aboveTolerance"], 1)
        self.assertEqual(errors["N.X"]["worstDifference"]["x"], 1)
        self.assertEqual(errors["R"]["firstNonFinite"]["candidate"], "nan")
        json.dumps(result, allow_nan=False)

    def test_calibration_change_fails_with_identical_raster(self):
        result = self.compare(cx=1.000000001)
        self.assertFalse(result["passed"])
        frame = result["frames"][0]
        self.assertEqual(frame["comparedPixels"], 2)
        self.assertEqual(frame["metadataDifferences"][0]["field"], "frame-00000000.intrinsics")


if __name__ == "__main__":
    unittest.main()
