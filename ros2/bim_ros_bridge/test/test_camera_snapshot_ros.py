"""True CameraInfo/Image subscription graph proof when optional ROS is available."""

from array import array
import os
from pathlib import Path
from contextlib import ExitStack
import shutil
import tempfile
import time
import unittest
import uuid

from bim_ros_bridge.camera_snapshot import attach_camera_snapshot
from test_camera_snapshot import decode_snapshot, make_info

try:
    import rclpy
    from rclpy.context import Context
    from rclpy.executors import SingleThreadedExecutor
    from rclpy.qos import qos_profile_sensor_data
    from sensor_msgs.msg import CameraInfo, Image
except ImportError:
    rclpy = None


ROBOT_ID = "fixture/robot"
CAMERA_ID = "ros-front"
OPTICAL_FRAME = "fixture_camera_optical"
FIRST_RGB = bytes((10, 20, 30, 40, 50, 60))
FINAL_RGB = bytes((255, 0, 0, 0, 255, 0, 0, 0, 255, 17, 34, 51, 68, 85, 102, 119, 136, 153))


def image_message(seconds, nanos, width, height, rgb, bgr=False):
    message = Image()
    message.header.stamp.sec = seconds
    message.header.stamp.nanosec = nanos
    message.header.frame_id = OPTICAL_FRAME
    message.width, message.height = width, height
    message.encoding = "bgr8" if bgr else "rgb8"
    row_bytes = width * 3
    message.step = row_bytes + 1
    wire = bytearray()
    for y in range(height):
        row = rgb[y * row_bytes:(y + 1) * row_bytes]
        if bgr:
            for x in range(width):
                wire.extend(row[x * 3:x * 3 + 3][::-1])
        else:
            wire.extend(row)
        wire.append(0xcc)
    message.data = array("B", wire)
    return message


def info_message(seconds, nanos, width, height, focal=100.0, optical_frame=OPTICAL_FRAME):
    fixture = make_info(seconds, nanos, optical_frame, width, height, focal)
    message = CameraInfo()
    message.header.stamp.sec = seconds
    message.header.stamp.nanosec = nanos
    message.header.frame_id = optical_frame
    message.width, message.height = width, height
    message.distortion_model = fixture.distortion_model
    message.k = fixture.k
    message.r = fixture.r
    message.p = fixture.p
    message.d = fixture.d
    return message


@unittest.skipIf(rclpy is None, "optional ROS 2 Python camera messages are unavailable")
class RosCameraGraphTest(unittest.TestCase):
    def test_real_graph_matches_camera_info_and_renews_calibration(self):
        fixture_path = os.environ.get("CONTAINER_ROS_CAMERA_FIXTURE")
        fixture_dir = Path(fixture_path).resolve(strict=True) if fixture_path else None
        prefix = "camera_test_" + uuid.uuid4().hex[:8]
        with ExitStack() as stack:
            work = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=fixture_dir)))
            snapshot = work / "camera.bin"
            context = Context()
            rclpy.init(context=context)
            stack.callback(rclpy.try_shutdown, context=context)
            input_node = rclpy.create_node(prefix + "_publisher", context=context)
            stack.callback(input_node.destroy_node)
            output_node = rclpy.create_node(prefix + "_bridge", context=context)
            stack.callback(output_node.destroy_node)
            executor = SingleThreadedExecutor(context=context)
            stack.callback(executor.shutdown)
            executor.add_node(input_node)
            executor.add_node(output_node)
            image_topic, info_topic = "/" + prefix + "/image", "/" + prefix + "/camera_info"
            pairer = attach_camera_snapshot(output_node, image_topic, info_topic, ROBOT_ID, CAMERA_ID, snapshot)
            images = input_node.create_publisher(Image, image_topic, qos_profile_sensor_data)
            infos = input_node.create_publisher(CameraInfo, info_topic, qos_profile_sensor_data)

            def wait(predicate, message):
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    executor.spin_once(timeout_sec=0.05)
                    if predicate():
                        return
                self.fail(message)

            wait(lambda: images.get_subscription_count() == infos.get_subscription_count() == 1,
                 "ROS camera endpoints did not discover each other")
            infos.publish(info_message(12, 34_567_890, 2, 1))
            images.publish(image_message(12, 34_567_890, 2, 1, FIRST_RGB))
            wait(lambda: pairer.sequence == 1, "First RGB and CameraInfo pair did not publish")
            first, rgb = decode_snapshot(snapshot)
            self.assertEqual(rgb, FIRST_RGB)
            self.assertEqual(first["acquisitionStamp"], {"seconds": 12, "nanoseconds": 34_567_890})
            previous = snapshot.read_bytes()
            if fixture_dir:
                shutil.copyfile(snapshot, fixture_dir / "ros-front-first.bin")

            images.publish(image_message(13, 55, 2, 1, FIRST_RGB))
            infos.publish(info_message(13, 55, 2, 1, optical_frame="wrong_optical"))
            wait(lambda: pairer.dropped_images == 1, "Optical-frame mismatch was not rejected")
            self.assertEqual(snapshot.read_bytes(), previous)

            images.publish(image_message(14, 123_456_789, 3, 2, FINAL_RGB, bgr=True))
            infos.publish(info_message(14, 123_456_789, 3, 2, focal=150))
            wait(lambda: pairer.sequence == 2, "Second matching pair did not publish")
            final, rgb = decode_snapshot(snapshot)
            self.assertEqual(rgb, FINAL_RGB)
            self.assertEqual((final["robotId"], final["cameraId"], final["opticalFrame"]),
                             (ROBOT_ID, CAMERA_ID, OPTICAL_FRAME))
            self.assertEqual(final["acquisitionStamp"], {"seconds": 14, "nanoseconds": 123_456_789})
            self.assertEqual((final["width"], final["height"]), (3, 2))
            self.assertEqual(final["calibration"]["k"][0], 150)
            self.assertNotEqual(first["calibrationId"], final["calibrationId"])
            self.assertEqual(first["session"], final["session"])
            self.assertEqual(final["droppedImages"], 1)
            if fixture_dir:
                shutil.copyfile(snapshot, fixture_dir / "ros-front-final.bin")


if __name__ == "__main__":
    unittest.main()
