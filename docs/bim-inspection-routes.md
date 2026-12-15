# Plan and replay a BIM robot inspection

`BimRoboticsFleet plan-inspection` chooses camera stops on a supported IFC
floor and exports a mission for the existing fixed-step fleet runner. It
plans for one differential-drive robot with a horizontal camera on the
robot's forward axis. Positions use building-local REP-103 metres and
headings use radians about +Z.

## Plan a route

Save this example as `inspection-request.json` to test the two-room fixture.
Look up `entityId` values and door IDs in the scene manifest for another model.

```json
{
  "schema": "container.bim-inspection-request",
  "version": 1,
  "robotId": "robot/room-inspector",
  "taskId": "inspect-room-targets",
  "startFeet": [-1.4, 0, 1.2],
  "startYaw": 0,
  "robotRadiusMeters": 0.18,
  "robotHeightMeters": 1.35,
  "map": {"originMeters": [-2.9, -2.9], "width": 29, "height": 29, "resolutionMeters": 0.2},
  "openDoorIds": ["bim/5:rooms/guid/22:0000000000000000000044"],
  "camera": {
    "heightMeters": 0.75,
    "intrinsics": {"width": 65, "height": 49, "fx": 45, "fy": 45, "cx": 32.5, "cy": 24.5,
                   "nearMeters": 0.05, "farMeters": 1.75}
  },
  "targets": [
    {"entityId": "bim/5:rooms/guid/22:0000000000000000000117", "minimumPixelsPerMetre": 12},
    {"entityId": "bim/5:rooms/guid/22:0000000000000000000127", "minimumPixelsPerMetre": 12}
  ],
  "candidateSpacingMeters": 0.4,
  "maxTravelMeters": 8,
  "distancePenaltyPerMetre": 0.6,
  "maxStops": 2,
  "seed": 104729
}
```

Build the tools with physics enabled. Use a fresh directory for each output.
The source namespace must match the namespace used to discover canonical
BIM entity IDs.

```powershell
cmake --build out/build/windows-release --target BimRoboticsFleet BimRoboticsScene
$bin = 'out/build/windows-release'
$model = 'tests/fixtures/robotics/inspection-route-rooms.ifc'
& "$bin/BimRoboticsScene.exe" $model 'out/inspection-scene.json' rooms
& "$bin/BimRoboticsFleet.exe" plan-inspection $model 'inspection-request.json' 'out/inspection-plan' rooms
& "$bin/BimRoboticsFleet.exe" $model 'out/inspection-plan/mission.json' 'out/inspection-run' rooms
```

| Input | Effect |
| --- | --- |
| `map` | Select a bounded floor area. Its elevation comes from `startFeet[2]`. Optional `floorToleranceMeters` defaults to 0.02. |
| `robotRadiusMeters`, `robotHeightMeters` | Set the upright capsule's footprint and height. Clearance includes waypoint tolerance and a 5 mm margin in the plan. |
| `camera` | Set the camera height above the feet and pinhole calibration. Each image axis can contain up to 256 pixels. Near and far values are axial metres. |
| `targets` | Set up to 32 canonical BIM entities. Each target can set `weight`, `minimumVisibleFraction`, and `minimumPixelsPerMetre`. Their defaults are 1, 0.1, and 0 respectively. |
| `candidateSpacingMeters` | Coarsen or refine sampled stop positions on the grid. The planner also checks the start and samples disconnected floor areas to diagnose reachability. |
| `maxTravelMeters`, `maxStops`, `distancePenaltyPerMetre` | Set a travel and stop budget and trade off new target weight against travel. Use zero penalty to prefer coverage among candidates that fit the budgets. |
| `seed`, `ticksPerSecond`, `maxTicks`, `waypointToleranceMeters` | Set the simulation seed, clock, deadline and arrival tolerance. The generated plan defaults to 60 Hz, a deadline of 8191 ticks and 0.02 m arrival tolerance. |

You can also set `maxLinearMetersPerSecond`, `maxAngularRadiansPerSecond`,
and `metersPerRendererUnit`. Use the same door state for planning and
execution. For the closed-door case, set `openDoorIds` to an empty array
and replan.

The planner checks floor support and sweeps the inflated capsule along
connecting segments. It aims at the sampled targets and ranks eligible
stops by newly covered weight divided by one plus the distance penalty
times the leg length. Ties use candidate order. A target's coverage is the
fraction of its 64 area-stratified surface samples that satisfy camera
range, image bounds, least-resolved pixel density, and a depth-confirmed
sightline to the same entity.

`plan.json` lists travel distance, positions, inspection headings, and
coverage by stop. Each target has a reason for its outcome. **Unreachable**
means a sampled viewpoint in a disconnected area met visibility. **Occluded**
means tested reachable sightlines hit closer geometry. **Insufficient evidence**
includes targets with missing usable optical geometry. **Outside view**
indicates that sampled viewpoints failed the image, range, or density check.
**Budget** means a reachable qualifying viewpoint existed and the selected
route left it uncovered. These results apply to the requested floor area
and sampled viewpoints.

## Inspect reached coverage

The generated `mission.json` pins the BIM source and namespace, sets the
robot's footprint and speed, and retains each inspection heading. The fleet
runner aligns before driving each route leg and commits an inspection arrival
after reaching the position and turning within one degree of the heading.

`report.json` includes the planned and achieved travel distances, target IDs,
per-stop evidence, and reasons for unmet targets. Each camera pose comes from
the committed pose and tick in `telemetry.json`. The report counts a target as
achieved when the reached camera meets the sampled visibility rule and the
image contains that target's instance ID.

For the open-door request above, the robot travelled 2.19 m of the planned
2.20 m. Each 65 × 49 image confirms one target. The last two columns give
the pixel counts for each GUID suffix.

| Stop | Tick | `…0117` (ID 5) | `…0127` (ID 6) |
| --- | ---: | ---: | ---: |
| 1 | 63 | 667 | 0 |
| 2 | 290 | 0 | 289 |

Inspect the matching rows from the repository root. The sampled fraction
measures visible surface coverage, so it can differ from the fraction of
image pixels occupied by the target.

```powershell
$inspection = (Get-Content -Raw out/inspection-run/report.json | ConvertFrom-Json).inspection
foreach ($capture in $inspection.captures) {
    $capture.targets | Select-Object @{Name='tick'; Expression={$capture.tick}},
        instanceId, pixelCount, sampledVisibleFraction, achieved
}
```

The capture uses a CPU pinhole raycast against the supported opaque IFC
triangle snapshot, with the same door state as the fleet. Each stop saves a
grayscale RGB PPM, a top-down little-endian float32 axial-depth plane in
metres, and a top-down little-endian uint32 instance-ID plane. Missing depth
is NaN. ID 0 marks pixels without a labelled hit. Resolve other IDs through
`report.json` under `inspection.instanceLabels`. Optical diagnostics count
excluded geometry by reason. Scene materials with transparency, alpha
masks, or transmission are outside this optical snapshot.

Run the Windows or Linux Release regression with physics enabled. It
compares the open route with a hand-checked route, verifies the closed
door and occluded target, checks the captured IDs and depth against the
authored geometry, and repeats the run with the same seed.

```powershell
ctest --test-dir out/build/windows-release -C Release -R '^bim_inspection_routes$' --output-on-failure
```
