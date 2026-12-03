# Drive a BIM robot from ROS 2 Jazzy

The optional `bim_ros_bridge` package runs the fixed-step BIM simulator as a
child process. It translates ROS messages over a local, versioned JSONL
stream. The simulator owns the collision world, drive, pose, and sensor
sampling. ROS, Vulkan presentation, and editor UI are unnecessary for the
native process.

## Build the simulator and the ROS package

Configure the renderer repository with `ENABLE_PHYSICS=ON` using the
[standard build](build-and-test.md). This example uses the Windows Release
directory. A Linux build uses the same targets with its own build directory.

```powershell
$build = 'out/build/windows-release'
$fixtures = 'tests/fixtures/robotics'
cmake --build $build --config Release --target BimRoboticsSim BimRoboticsNavMap BimRoboticsCollision
python -B tests/robotics/bim_nav2_map.py --exporter "$build/BimRoboticsNavMap.exe" `
    --collision "$build/BimRoboticsCollision.exe" --fixtures $fixtures --output out/ros2-maps
```

On Ubuntu 24.04 or WSL 2, use a ROS 2 Jazzy environment with the ROS apt
repository configured. Install the optional adapter and demo dependencies,
then build the package from the repository root. [Jazzy installation](https://docs.ros.org/en/jazzy/Installation/Ubuntu-Install-Debs.html)

```bash
sudo apt-get install python3-colcon-common-extensions python3-yaml \
  ros-jazzy-rclpy ros-jazzy-tf2-ros-py ros-jazzy-launch-ros \
  ros-jazzy-nav2-map-server ros-jazzy-nav2-planner ros-jazzy-nav2-navfn-planner \
  ros-jazzy-nav2-controller ros-jazzy-nav2-regulated-pure-pursuit-controller \
  ros-jazzy-rosbag2 ros-jazzy-rosbag2-storage-mcap
source /opt/ros/jazzy/setup.bash
colcon --log-base out/ros2/log build --paths ros2/bim_ros_bridge \
  --build-base out/ros2/build --install-base out/ros2/install
source out/ros2/install/local_setup.bash
```

Use the Linux `BimRoboticsSim` path or a Windows `BimRoboticsSim.exe` on a
drive mounted in WSL with executable interoperability enabled. The adapter
converts scene and configuration paths with `wslpath` for a Windows child.
For the Windows verifier, run the demo from the same checkout under
`/mnt/c` so the evidence is visible to PowerShell. With a separate Linux
checkout, copy the demo evidence and map bundle with the original IFC files.
Keep the exact IFC bytes so the source fingerprints still match.

## Run the doorway demo

Set `sim` to the built simulator and `maps` to the exact `run-*` directory
printed by the exporter. This directory contains `cases.json` and the
generated fixture maps.

```bash
python3 -B tests/robotics/bim_ros2_nav2_demo.py --sim-executable "$sim" \
  --maps "$maps" --fixtures tests/fixtures/robotics --output out/ros2-doorway-run
```

The demo starts the bridge, the Jazzy map server, NavFn, and the Regulated
Pure Pursuit controller in a local ROS domain. It verifies the BIM map
published by the server, asks the planner for two waypoint legs, and submits
each returned path to `FollowPath`. The controller sends planar `/cmd_vel`
commands to the real simulator. The robot crosses the authored open door and
stops at the two requested waypoints. The demo records an MCAP bag with
simulation time and plays the recorded messages in a second ROS domain to
compare their payloads. [Nav2 FollowPath](https://github.com/ros-navigation/navigation2/blob/jazzy/nav2_msgs/action/FollowPath.action) · [Rosbag2](https://github.com/ros2/rosbag2/blob/jazzy/README.md)

With Windows native tools, run the physical verifier from Developer
PowerShell. Replace `<printed-id>` with the exact directory suffix reported
by the exporter. Use the same generated map bundle and demo directory.

```powershell
$maps = "out/ros2-maps/run-<printed-id>"
python -B tests/robotics/bim_ros2_drive_verify.py --simulator "$build/BimRoboticsSim.exe" `
    --collision "$build/BimRoboticsCollision.exe" --evidence out/ros2-doorway-run `
    --maps $maps --fixtures $fixtures
```

On Linux, pass the corresponding executable paths without `.exe`.
`navigation.json` records waypoint errors and the paths sent to Nav2.
`drive.jsonl` records the actual applied command and committed pose per tick.
`drive-verification.json` records capsule sweeps of the driven segments and
byte-matched RGB-D checks from native command replay. `bag-verification.json`
records the ROS timestamps, frame agreement, calibration, and bag playback
checks. Use a new output directory for every run.

## Launch the bridge on its own

```bash
ros2 launch bim_ros_bridge bridge.launch.py sim_executable:="$sim" \
  scene:=tests/fixtures/robotics/doorway.ifc namespace:=doorway \
  scenario:=tests/fixtures/robotics/doorway-ros2-drive.json \
  camera:=tests/fixtures/robotics/doorway-ros2-camera.json \
  map_manifest:="$maps/doorway-open/waypoints.json" trace:=out/bridge-drive.jsonl
```

The scenario supplies the spawn, initial door state, and tick budget.
The bridge exits cleanly at the scenario budget. Pass `max_steps:=N` to
the launch file or `--max-steps N` to the bridge to stop earlier. Zero
publishes just the initial observation. Use `--stream` on `BimRoboticsSim`
to use JSONL without ROS. This mode accepts `describe`, `observe`, `step`,
and `close` requests. The description reports the scenario budget as
`tickLimit`. A `step` supplies the next integer tick,
`linearMetersPerSecond`, and `angularRadiansPerSecond`.
Batch commands and batch time schedules belong to the existing report mode.
The optional map manifest checks the source fingerprints, door state, capsule
dimensions, and selected floor before the ROS graph starts.

| Topic | Meaning |
| --- | --- |
| `/clock` | Simulated ROS time starts at one second. Each committed native tick adds its exact integer nanosecond offset. |
| `/tf`, `/tf_static` | REP-103 `map → odom → base_link → camera_optical_frame`. `map → odom` aligns the odometry frame to the BIM spawn. |
| `/odom` | Encoder-based pose, planar covariance, and measured twist in the base frame. |
| `/cmd_vel` | Planar `geometry_msgs/Twist` in metres and radians per second. The bridge sends zero velocity when the last valid command is older than 0.5 seconds. |
| `/camera/image_raw`, `/camera/camera_info` | Scheduled RGB8 and calibration in the camera optical frame, with the same native tick stamp. |
| `/camera/depth/image_raw`, `/camera/depth/camera_info` | Little-endian `32FC1` axial metres and the same optical calibration. A missed ray gives NaN. |
| `/scan` | Planar LiDAR in `lidar_link` as `sensor_msgs/LaserScan`. Angles turn counterclockwise from +X around +Z. |
| `/lidar/points` | An organized `sensor_msgs/PointCloud2` for elevated or layered LiDAR. Rows follow the authored elevation order. Each point is little-endian XYZ in metres in `lidar_link`. |

The CPU RGB-D camera traces the live collision geometry, including the door
state, and colors hits from authored BIM material factors when available.
It supports pinhole calibration and resolutions up to 256 × 256. Use the
[hidden Vulkan camera capture](sensor-camera-datasets.md) for full render
materials or lens and sensor appearance effects. [ROS frame conventions](https://www.ros.org/reps/rep-0103.html) · [Depth image representation](https://www.ros.org/reps/rep-0118.html)

## Verify the live ROS sensor contract

Add a `lidar` block to the scenario to publish scheduled scans. The mount sets
the static transform from `base_link` to `lidar_link`. A single zero-elevation
channel publishes `/scan`. All other channel layouts publish `/lidar/points`.
Point-cloud misses keep their positions in the grid as NaN triples. LaserScan
uses positive infinity for no return, negative infinity below minimum range,
and NaN for invalid returns. Every beam in one scan uses the same committed
tick, so `time_increment` is zero. [Distance measurement conventions](https://github.com/ros-infrastructure/rep/blob/master/rep-0117.rst)

With the Jazzy package installed, run the subscriber against the native
simulator. This example checks three known ranges in the millimetre IFC
fixture and a beam that misses both walls.

```bash
python3 -B tests/robotics/bim_ros2_contract.py --sim-executable "$sim" \
  --scene tests/fixtures/robotics/lidar-corner.ifc --namespace ros-contract-corner \
  --scenario tests/fixtures/robotics/lidar-corner-ros2-planar.json \
  --camera tests/fixtures/robotics/doorway-ros2-camera.json --output out/live-planar-scan \
  --scan --expect-range 0=4 --expect-range 1=4.242640687119286 --expect-range 2=3 --expect-range 3=inf
```

For organized point clouds, use `--cloud` with `lidar-corner-ros2-layered.json`
and a fresh output directory. The subscriber starts the installed launch file,
verifies advertised topic types and QoS, joins static TF after start, compares
sensor stamps to the native clock and odometry, and drives the command watchdog.
It writes `contract.json`, the launch log, and the native command trace. The
Jazzy CI job publishes both fixture results in `bim-ros2-jazzy-contract`.

## View a ROS 2 camera in the renderer

The optional `camera_snapshot` adapter subscribes to an uncompressed
`sensor_msgs/Image` topic and its `sensor_msgs/CameraInfo` topic using sensor
data QoS. It accepts `rgb8` and `bgr8` and writes RGB8 in top-left row order.
The image and calibration must have the same acquisition stamp, optical
frame, width, and height. The adapter matches the stamps exactly and uses a
bounded queue. It writes one atomic latest-frame file per camera.
[ROS Image](https://docs.ros.org/en/jazzy/p/sensor_msgs/msg/Image.html) ·
[ROS CameraInfo](https://docs.ros.org/en/jazzy/p/sensor_msgs/msg/CameraInfo.html)

After building and sourcing the package, create the destination directory
and start an adapter for each camera. Use the same robot and camera IDs in
the renderer's [live camera configuration](bim-live-robot-sensors.md#monitor-independent-live-cameras).

```bash
ros2 run bim_ros_bridge camera_snapshot \
  --image-topic /camera/image_raw --camera-info-topic /camera/camera_info \
  --robot-id inspection --camera-id wrist --output out/wrist.rgb
```

The optical frame follows the camera convention with +Z forward, +X right,
and +Y down. Use its published spelling in `opticalFrame` in the viewer
configuration. Each snapshot carries the typed calibration and a SHA-256
identity derived from it. The identity changes when the camera frame or
calibration changes. Topic names and timestamps do not enter that identity.
The adapter records the original ROS stamp and host receipt time separately.
The native viewer requires neither ROS libraries nor a ROS environment.

Run the graph fixture from a sourced Jazzy environment to check RGB/BGR
publication, exact pairing, original timestamps, and calibration changes.

```bash
PYTHONPATH=ros2/bim_ros_bridge python3 -m unittest discover \
  -s ros2/bim_ros_bridge/test -p 'test_camera_snapshot*.py'
```
