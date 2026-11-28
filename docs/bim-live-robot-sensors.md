# Monitor live robot sensors in the BIM viewport

Open an IFC model with `--robot-sensors FILE` to show a sidebar alongside the
interactive rendering view. The sidebar displays synchronized RGB, axial depth,
and robot motion from the latest camera tick. LiDAR appears when a scan was
sampled at the same tick. The viewport shows the robot's base position, heading,
and the first 3 m of the camera viewing volume when the active BIM source
matches the sensor feed.
Expand **Scene Controls** whenever you need to edit the model or rendering
settings. It opens collapsed in this workspace to leave room for the scene.

## Run the doorway demo

Build `VulkanSceneRenderer` and `BimRoboticsSim` in a Release build with
`ENABLE_PHYSICS=ON`. Run the publisher from the repository root in PowerShell.
It starts the native simulator, uses its CPU collision camera, and writes a
single rolling snapshot. The default demo moves the simulated robot through
the doorway at 0.35 m/s.

```powershell
$build = 'out/build/windows-release'
$feed = Join-Path (Get-Location) 'out/doorway.sensors'
python -B tools/bim_live_robot_sensors.py --sim-executable "$build/BimRoboticsSim.exe" --output $feed
```

In another PowerShell window, open the same BIM model and feed.

```powershell
$build = 'out/build/windows-release'
$feed = Join-Path (Get-Location) 'out/doorway.sensors'
& "$build/VulkanSceneRenderer.exe" --model tests/fixtures/robotics/doorway.ifc `
    --robot-sensors $feed --render-technique deferred-raster `
    --camera-position 3.2 4.8 7.2 --camera-target 0 1.48 0
```

Select **Both**, **RGB**, or **Depth**. In a depth image, point at a pixel to
read its distance in metres. **Pause view** holds the displayed sample while
the simulator continues. **Resume live** jumps to the latest sample. The panel
keeps the last complete sample when updates stop and labels the feed as stopped.
Use **Scene overlay** to hide or restore the robot pose and camera volume.

The onboard RGB-D preview comes from the simulator independently of the
viewport's rendering technique. The sidebar controls act on the local view.
