# Monitor live robot sensors in the BIM viewport

Open an IFC model with `--robot-sensors FILE` to show a sidebar alongside the
interactive rendering view. The sidebar displays synchronized RGB, axial depth,
and robot motion from the latest camera tick. LiDAR appears when a scan was
sampled at the same tick. The viewport shows the robot's base position, heading,
and the first 3 m of the camera viewing volume when the active BIM source
matches the sensor feed.
Expand **Scene Controls** whenever you need to edit the model or rendering
settings. It opens collapsed in this workspace to leave room for the scene.
Use the menu bar to open a model, find scene tools, or change render mode.
The viewport toolbar keeps selection and transform tools visible. Open
**Options** for coordinate space, axis constraints, navigation, and snapping.

## Run the inspection-room demo

Build `VulkanSceneRenderer` and `BimRoboticsSim` in a Release build with
`ENABLE_PHYSICS=ON`. Open the viewer from the repository root in PowerShell.
The inspection-room example has an authored open portal and colored surfaces
beyond it. The simulator writes a rolling camera and telemetry snapshot as the
robot drives through the portal. The sample is project-authored and covered by
the repository's MIT license.

```powershell
$build = 'out/build/windows-release'
$feed = Join-Path (Get-Location) 'out/inspection.sensors'
$model = 'tests/fixtures/robotics/live-inspection/inspection-room.ifc'
& "$build/VulkanSceneRenderer.exe" --model $model `
    --robot-sensors $feed --render-technique deferred-raster `
    --camera-position 6.8 7.3 9.2 --camera-target 1.25 1.0 -1.25 --camera-fov 42
```

Once the viewport opens, start the publisher in a second PowerShell window.

```powershell
$build = 'out/build/windows-release'
$feed = Join-Path (Get-Location) 'out/inspection.sensors'
python -B tools/bim_live_robot_sensors.py --sim-executable "$build/BimRoboticsSim.exe" `
    --demo inspection --linear 0.08 --output $feed
```

The publisher also supports `--demo doorway` with
`tests/fixtures/robotics/doorway.ifc`. In that example, the simulator opens the
door in its collision world and camera rays can pass beyond the modeled walls.

## Read the preview

Select **Split**, **RGB**, or **Depth**. Hover a camera pixel to read its RGB
sample or depth in metres. A checkerboard in the RGB preview marks pixels
where the simulated camera ray returned no surface. The raw sensor sample is
preserved. Colors come from authored materials sampled on the simulator's
collision geometry. Viewport lighting has its own rendering pipeline.

**Pause view** holds the displayed sample while the simulator continues.
**Resume live** jumps to the latest sample. **Scene overlay** hides or restores
the robot pose and camera volume. The panel keeps the last complete sample
when updates stop and labels the feed as stopped.
