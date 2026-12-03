"""Pair a ROS 2 RGB camera with its CameraInfo and publish one local snapshot."""

import argparse
from collections import OrderedDict, deque
from contextlib import ExitStack
from dataclasses import dataclass
import hashlib
import json
import math
from numbers import Real
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import time
import uuid


MAGIC = b"VSRCAM1\0"
SCHEMA = "container.ros-camera-snapshot"
MAX_HEADER_BYTES = 16 * 1024
MAX_IMAGE_AXIS = 8192
MAX_IMAGE_PIXELS = 8_388_608
MAX_IMAGE_MESSAGE_BYTES = 32 * 1024 * 1024
MAX_PENDING_IMAGES = 2
MAX_PENDING_INFOS = 4
UINT32_MAX = (1 << 32) - 1
UINT64_MAX = (1 << 64) - 1


def _integer(value, name, minimum, maximum):
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f"{name} is outside the supported range")
    return value


def _identifier(value, name, *, optical=False):
    optional_slash = "/?" if optical else ""
    if (not isinstance(value, str) or len(value) > 128 or
            re.fullmatch(optional_slash + r"[A-Za-z0-9_][A-Za-z0-9_./-]*", value) is None):
        raise ValueError(f"{name} must be a nonempty bounded identifier")
    return value


def _stamp(header):
    return (_integer(header.stamp.sec, "stamp seconds", -(1 << 31), (1 << 31) - 1),
            _integer(header.stamp.nanosec, "stamp nanoseconds", 0, 999_999_999))


def _dimensions(message):
    width = _integer(message.width, "image width", 1, MAX_IMAGE_AXIS)
    height = _integer(message.height, "image height", 1, MAX_IMAGE_AXIS)
    if width * height > MAX_IMAGE_PIXELS:
        raise ValueError("image exceeds the pixel limit")
    return width, height


def _calibration_numbers(values, name, minimum, maximum):
    if not minimum <= len(values) <= maximum:
        raise ValueError(f"CameraInfo {name} has an unexpected length")
    result = []
    for value in values:
        if isinstance(value, bool) or not isinstance(value, Real) or not math.isfinite(value):
            raise ValueError(f"CameraInfo {name} must contain finite values")
        result.append(float(value) if value else 0.0)
    return result


def _encoded_json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("utf-8")


@dataclass(frozen=True)
class _CameraInfo:
    optical_frame: str
    width: int
    height: int
    calibration: dict
    calibration_id: str


def _camera_info(info):
    optical = _identifier(info.header.frame_id, "CameraInfo optical frame", optical=True)
    width, height = _dimensions(info)
    k = _calibration_numbers(info.k, "K", 9, 9)
    if k[0] <= 0 or k[4] <= 0:
        raise ValueError("CameraInfo must contain positive calibrated focal lengths")
    model = info.distortion_model
    if model:
        model = _identifier(model, "CameraInfo distortion model")
    elif not isinstance(model, str):
        raise ValueError("CameraInfo distortion model must be text")
    calibration = {
        "distortionModel": model,
        "k": k,
        "r": _calibration_numbers(info.r, "R", 9, 9),
        "p": _calibration_numbers(info.p, "P", 12, 12),
        "d": _calibration_numbers(info.d, "D", 0, 64),
        "binningX": _integer(info.binning_x, "CameraInfo binning X", 0, UINT32_MAX),
        "binningY": _integer(info.binning_y, "CameraInfo binning Y", 0, UINT32_MAX),
        "roi": {
            "xOffset": _integer(info.roi.x_offset, "CameraInfo ROI X offset", 0, UINT32_MAX),
            "yOffset": _integer(info.roi.y_offset, "CameraInfo ROI Y offset", 0, UINT32_MAX),
            "width": _integer(info.roi.width, "CameraInfo ROI width", 0, UINT32_MAX),
            "height": _integer(info.roi.height, "CameraInfo ROI height", 0, UINT32_MAX),
            "doRectify": bool(info.roi.do_rectify),
        },
    }
    identity = _encoded_json({"opticalFrame": optical, "width": width, "height": height,
                              "calibration": calibration})
    return _CameraInfo(optical, width, height, calibration, hashlib.sha256(identity).hexdigest())


@dataclass(frozen=True)
class _Image:
    optical_frame: str
    width: int
    height: int
    received_ns: int
    order: int
    rgb: bytes


def _rgb_image(message, received_ns, order):
    optical = _identifier(message.header.frame_id, "image optical frame", optical=True)
    width, height = _dimensions(message)
    if message.encoding not in ("rgb8", "bgr8"):
        raise ValueError("image encoding must be rgb8 or bgr8")
    stride = _integer(message.step, "image row stride", width * 3, MAX_IMAGE_MESSAGE_BYTES)
    size = stride * height
    source = memoryview(message.data)
    if size > MAX_IMAGE_MESSAGE_BYTES or source.nbytes != size or source.itemsize != 1:
        raise ValueError("image byte count does not match the bounded row stride and height")
    source = source.cast("B")
    row_bytes = width * 3
    if message.encoding == "rgb8" and stride == row_bytes:
        pixels = bytes(source)
    else:
        pixels = bytearray(row_bytes * height)
        for y in range(height):
            row = source[y * stride:y * stride + row_bytes]
            offset = y * row_bytes
            if message.encoding == "rgb8":
                pixels[offset:offset + row_bytes] = row
            else:
                pixels[offset:offset + row_bytes:3] = row[2::3]
                pixels[offset + 1:offset + row_bytes:3] = row[1::3]
                pixels[offset + 2:offset + row_bytes:3] = row[0::3]
        pixels = bytes(pixels)
    return _Image(optical, width, height, received_ns, order, pixels)


def _publish(path, header, rgb):
    encoded = _encoded_json(header)
    if len(encoded) > MAX_HEADER_BYTES:
        raise ValueError("snapshot header exceeds its size limit")
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="wb", prefix=".vsr-camera-", suffix=".tmp",
                                         dir=path.parent, delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(MAGIC)
            stream.write(struct.pack("<I", len(encoded)))
            stream.write(encoded)
            stream.write(rgb)
        os.replace(temporary, path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


class CameraSnapshotPairer:
    """Uses exact acquisition stamp, optical frame and dimensions for one camera."""

    def __init__(self, robot_id, camera_id, output):
        self.robot_id = _identifier(robot_id, "robot ID")
        self.camera_id = _identifier(camera_id, "camera ID")
        self.output = Path(output).absolute()
        if not self.output.parent.is_dir() or self.output.is_dir():
            raise ValueError("snapshot output must be a file in an existing directory")
        self.session = uuid.uuid4().hex
        self.sequence = 0
        self.dropped_images = 0
        self._images = OrderedDict()
        self._infos = OrderedDict()
        self._published = deque(maxlen=8)
        self._image_order = 0
        self._last_published_order = 0

    def _drop_image(self, stamp):
        if self._images.pop(stamp, None) is not None:
            self.dropped_images += 1

    def image(self, message, received_ns=None):
        stamp = None
        try:
            stamp = _stamp(message.header)
            arrival = _integer(time.time_ns() if received_ns is None else received_ns,
                               "host receipt time", 1, UINT64_MAX)
            self._image_order += 1
            image = _rgb_image(message, arrival, self._image_order)
        except (TypeError, ValueError):
            self.dropped_images += 1
            self._drop_image(stamp)
            self._infos.pop(stamp, None)
            raise
        self._drop_image(stamp)
        info = self._infos.pop(stamp, None)
        if (stamp, image.optical_frame) in self._published:
            self.dropped_images += 1
            return False
        if info is not None:
            return self._pair(stamp, image, info)
        self._images[stamp] = image
        if len(self._images) > MAX_PENDING_IMAGES:
            self._images.popitem(last=False)
            self.dropped_images += 1
        return False

    def info(self, message):
        stamp = None
        try:
            stamp = _stamp(message.header)
            info = _camera_info(message)
        except (TypeError, ValueError):
            self._drop_image(stamp)
            self._infos.pop(stamp, None)
            raise
        self._infos.pop(stamp, None)
        image = self._images.pop(stamp, None)
        if image is not None:
            return self._pair(stamp, image, info)
        if (stamp, info.optical_frame) not in self._published:
            self._infos[stamp] = info
            if len(self._infos) > MAX_PENDING_INFOS:
                self._infos.popitem(last=False)
        return False

    def _pair(self, stamp, image, info):
        if (image.optical_frame, image.width, image.height) != (info.optical_frame, info.width, info.height):
            self.dropped_images += 1
            raise ValueError("image and CameraInfo optical frame or dimensions disagree")
        if image.order <= self._last_published_order:
            self.dropped_images += 1
            return False
        for key in [key for key, pending in self._images.items() if pending.order < image.order]:
            self._drop_image(key)
        sequence = self.sequence + 1
        header = {
            "schema": SCHEMA, "version": 1, "robotId": self.robot_id, "cameraId": self.camera_id,
            "session": self.session, "sequence": sequence, "width": image.width, "height": image.height,
            "encoding": "rgb8", "opticalFrame": info.optical_frame,
            "acquisitionStamp": {"seconds": stamp[0], "nanoseconds": stamp[1]},
            "receivedUnixNanoseconds": image.received_ns, "calibrationId": info.calibration_id,
            "calibration": info.calibration, "droppedImages": self.dropped_images,
        }
        try:
            _publish(self.output, header, image.rgb)
        except (OSError, ValueError):
            self.dropped_images += 1
            raise
        self.sequence = sequence
        self._last_published_order = image.order
        self._published.append((stamp, image.optical_frame))
        return True


def attach_camera_snapshot(node, image_topic, camera_info_topic, robot_id, camera_id, output):
    """Attach the optional subscriptions to a ROS node on a single-threaded executor."""
    from rclpy.qos import qos_profile_sensor_data
    from sensor_msgs.msg import CameraInfo, Image

    pairer = CameraSnapshotPairer(robot_id, camera_id, output)
    last_warning = -math.inf

    def callback(handler, message):
        nonlocal last_warning
        try:
            handler(message)
        except (OSError, TypeError, ValueError) as error:
            now = time.monotonic()
            if now - last_warning >= 1.0:
                node.get_logger().warning(f"Camera snapshot skipped: {error}")
                last_warning = now

    node.create_subscription(Image, image_topic, lambda message: callback(pairer.image, message),
                             qos_profile_sensor_data)
    node.create_subscription(CameraInfo, camera_info_topic, lambda message: callback(pairer.info, message),
                             qos_profile_sensor_data)
    return pairer


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image-topic", required=True, help="Local ROS Image topic (rgb8 or bgr8)")
    parser.add_argument("--camera-info-topic", required=True, help="Matching CameraInfo topic")
    parser.add_argument("--robot-id", required=True)
    parser.add_argument("--camera-id", required=True)
    parser.add_argument("--output", required=True, type=Path, help="Local snapshot file to replace atomically")
    try:
        import rclpy
        from rclpy.executors import ExternalShutdownException, SingleThreadedExecutor
        from rclpy.utilities import remove_ros_args
    except ImportError:
        if argv == ["--help"] or argv is None and "--help" in sys.argv[1:]:
            parser.print_help()
            return 0
        print("Camera snapshot requires a sourced ROS 2 environment with rclpy and sensor_msgs.", file=sys.stderr)
        return 1

    ros_args = [sys.argv[0], *(sys.argv[1:] if argv is None else argv)]
    args = parser.parse_args(remove_ros_args(ros_args)[1:])
    try:
        with ExitStack() as stack:
            rclpy.init(args=ros_args)
            stack.callback(rclpy.try_shutdown)
            node = rclpy.create_node("camera_snapshot")
            stack.callback(node.destroy_node)
            executor = SingleThreadedExecutor()
            executor.add_node(node)
            stack.callback(executor.shutdown)
            attach_camera_snapshot(node, args.image_topic, args.camera_info_topic,
                                   args.robot_id, args.camera_id, args.output)
            while rclpy.ok():
                executor.spin_once(timeout_sec=0.2)
    except (KeyboardInterrupt, ExternalShutdownException):
        return 0
    except (ImportError, OSError, RuntimeError, TypeError, ValueError) as error:
        print(f"Camera snapshot: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
