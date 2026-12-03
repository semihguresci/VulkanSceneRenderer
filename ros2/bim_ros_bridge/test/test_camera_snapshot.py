import json
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest

from bim_ros_bridge.camera_snapshot import CameraSnapshotPairer, MAGIC, MAX_PENDING_IMAGES


def decode_snapshot(path):
    with path.open("rb") as stream:
        if stream.read(len(MAGIC)) != MAGIC:
            raise AssertionError("Invalid snapshot signature")
        header_bytes, = struct.unpack("<I", stream.read(4))
        return json.loads(stream.read(header_bytes)), stream.read()


def header(seconds, nanos, frame):
    return SimpleNamespace(stamp=SimpleNamespace(sec=seconds, nanosec=nanos), frame_id=frame)


def make_image(seconds=7, nanos=31, frame="camera_optical", encoding="rgb8",
               width=2, height=1, stride=7, data=b"\x01\x02\x03\x04\x05\x06\xff"):
    return SimpleNamespace(header=header(seconds, nanos, frame), width=width, height=height,
                           step=stride, encoding=encoding, data=data)


def make_info(seconds=7, nanos=31, frame="camera_optical", width=2, height=1, focal=100.0):
    return SimpleNamespace(
        header=header(seconds, nanos, frame), width=width, height=height, distortion_model="plumb_bob",
        d=[0.0] * 5, k=[focal, 0.0, 0.5, 0.0, focal, 0.5, 0.0, 0.0, 1.0],
        r=[1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
        p=[focal, 0.0, 0.5, 0.0, 0.0, focal, 0.5, 0.0, 0.0, 0.0, 1.0, 0.0],
        binning_x=0, binning_y=0, roi=SimpleNamespace(x_offset=0, y_offset=0, width=0, height=0,
                                                     do_rectify=False),
    )


class CameraSnapshotTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.snapshot = Path(scratch.name) / "camera.bin"
        self.pairer = CameraSnapshotPairer("fixture/robot", "front", self.snapshot)
        self.arrival = 1_767_000_000_000_000_123

    def test_exact_stamp_and_frame_with_padded_bgr(self):
        self.assertFalse(self.pairer.image(make_image(seconds=-3, encoding="bgr8"), self.arrival))
        self.assertFalse(self.pairer.info(make_info(seconds=-3, nanos=32)))
        self.assertFalse(self.snapshot.exists())
        self.assertTrue(self.pairer.info(make_info(seconds=-3)))
        metadata, rgb = decode_snapshot(self.snapshot)
        self.assertEqual(metadata["acquisitionStamp"], {"seconds": -3, "nanoseconds": 31})
        self.assertEqual(metadata["receivedUnixNanoseconds"], self.arrival)
        self.assertEqual(metadata["opticalFrame"], "camera_optical")
        self.assertEqual(metadata["sequence"], 1)
        self.assertEqual(metadata["encoding"], "rgb8")
        self.assertEqual(rgb, bytes((3, 2, 1, 6, 5, 4)))
        self.assertFalse(self.pairer.image(make_image(seconds=-3)))
        self.assertEqual(decode_snapshot(self.snapshot)[0]["sequence"], 1)

    def test_calibration_identity_is_stable_and_changes_with_intrinsics(self):
        self.assertFalse(self.pairer.info(make_info()))
        self.assertTrue(self.pairer.image(make_image()))
        first, _ = decode_snapshot(self.snapshot)
        self.assertFalse(self.pairer.image(make_image(seconds=8)))
        self.assertTrue(self.pairer.info(make_info(seconds=8)))
        second, _ = decode_snapshot(self.snapshot)
        self.assertEqual(first["calibrationId"], second["calibrationId"])
        self.assertFalse(self.pairer.info(make_info(seconds=9, focal=125.0)))
        self.assertTrue(self.pairer.image(make_image(seconds=9)))
        third, _ = decode_snapshot(self.snapshot)
        self.assertNotEqual(first["calibrationId"], third["calibrationId"])
        self.assertEqual(third["calibration"]["k"][0], 125.0)
        self.assertEqual(third["session"], first["session"])

    def test_mismatch_and_invalid_payload_preserve_last_snapshot(self):
        self.pairer.image(make_image())
        self.pairer.info(make_info())
        first_bytes = self.snapshot.read_bytes()
        self.pairer.image(make_image(seconds=8))
        with self.assertRaisesRegex(ValueError, "optical frame or dimensions"):
            self.pairer.info(make_info(seconds=8, frame="rear_optical"))
        self.assertFalse(self.pairer.info(make_info(seconds=8)))
        with self.assertRaisesRegex(ValueError, "byte count"):
            self.pairer.image(make_image(seconds=8, data=b"\x01"))
        self.assertFalse(self.pairer.image(make_image(seconds=8)))
        self.assertEqual(self.snapshot.read_bytes(), first_bytes)
        self.assertTrue(self.pairer.info(make_info(seconds=8)))
        self.assertEqual(decode_snapshot(self.snapshot)[0]["droppedImages"], 2)

    def test_queue_is_bounded_and_late_info_cannot_rewind_published_image(self):
        for seconds in range(MAX_PENDING_IMAGES + 2):
            self.assertFalse(self.pairer.image(make_image(seconds=seconds)))
        self.assertFalse(self.pairer.info(make_info(seconds=0)))
        self.assertFalse(self.snapshot.exists())
        self.assertTrue(self.pairer.info(make_info(seconds=MAX_PENDING_IMAGES + 1)))
        self.assertFalse(self.pairer.info(make_info(seconds=MAX_PENDING_IMAGES)))
        metadata, _ = decode_snapshot(self.snapshot)
        self.assertEqual(metadata["droppedImages"], 3)
        self.assertEqual(metadata["acquisitionStamp"]["seconds"], MAX_PENDING_IMAGES + 1)

    def test_rejects_bad_calibration_or_unbounded_image(self):
        with self.assertRaisesRegex(ValueError, "image width"):
            self.pairer.image(make_image(width=100_000))
        with self.assertRaisesRegex(ValueError, "must be rgb8 or bgr8"):
            self.pairer.image(make_image(encoding="mono8"))
        self.assertFalse(self.pairer.image(make_image()))
        with self.assertRaisesRegex(ValueError, "positive calibrated focal lengths"):
            self.pairer.info(make_info(focal=0.0))
        self.assertFalse(self.pairer.info(make_info()))
        self.assertFalse(self.snapshot.exists())
        self.assertTrue(self.pairer.image(make_image()))
        self.assertEqual(decode_snapshot(self.snapshot)[0]["droppedImages"], 3)


if __name__ == "__main__":
    unittest.main()
