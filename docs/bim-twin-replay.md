# Replay robot telemetry in the BIM viewport

Record a simulated run or import a timeline from an external producer.
The BIM viewport shows the sampled robot pose, the observed trail, the active
plan, sensor states, asset annotations and reported collision contacts.
Scrubbing the timeline updates the annotations. [Inspect live operator overlays](bim-twin-operator-overlays.md) · [Replay a simulated fleet mission](bim-fleet-missions.md)

## Record a camera session

Use the [live camera configuration](bim-live-robot-sensors.md#monitor-independent-live-cameras)
to name each input by robot and camera ID. A separate local recording job
selects which feeds to archive and how their times map into the session.
Paths in the job are relative to the job file. The recorder consumes the
original packets or full-resolution color frames from each camera worker.

```json
{
  "version": 1,
  "cameraConfig": "cameras.json",
  "segmentMs": 2000,
  "segmentBytes": 16777216,
  "maxBytes": 1073741824,
  "maxFramesPerSegment": 256,
  "maxSegments": 256,
  "maxBufferedBytes": 33554432,
  "tracks": [
    {
      "robotId": "inspection", "cameraId": "front", "mode": "remux",
      "nominalDurationNs": 66666667,
      "clock": {"domain": "hostReceive", "sourceAnchorNs": 0,
                "sessionAnchorNs": 0, "provenance": "same recording host"}
    },
    {
      "robotId": "inspection", "cameraId": "wrist", "mode": "reencode",
      "encoding": "ffv1Matroska", "nominalDurationNs": 33333333,
      "clock": {"domain": "unmapped"}
    }
  ]
}
```

`remux` requires `ENABLE_VIDEO_DECODER=ON` and compatible Baseline H.264
over RTSP/TCP. The recorder retains compressed video and begins each MP4
segment on an IDR with codec parameters. This profile uses presentation
order and can use PTS as DTS when the transport omits DTS. Use `reencode`
for other supported inputs. It requires `ENABLE_VIDEO_ENCODER=ON` and
supports `ffv1Matroska` (lossless RGB) or `h264Mp4`. Re-encoded segment PTS
uses the chosen container's time grid. The index separately preserves source
PTS, its rational time base, original acquisition and receipt clocks, source
sequence and calibration where available, and exact mapped session intervals.
Re-encoded segments carry the source pixel aspect ratio. An aspect change
starts a new segment even when the coded dimensions stay the same. The
optional `sampleAspectRatio` in a version 1 segment index keeps the exact
source ratio for camera playback when the media container rounds or omits it.

An explicit clock maps `sourceNs - sourceAnchorNs + sessionAnchorNs` into
session time. `hostReceive` uses the viewer's monotonic receipt clock relative
to recording start. `ros` uses the matched ROS header stamp. `rtcp` uses the
sender sampling time provided by RTCP for the frame. The latter two require
an authored anchor and provenance. Missing or unusable projected timestamps
stay unaligned. An `unmapped` track retains its original clock and never
produces a frame on the shared session timeline. Sender clock steps are
recorded independently from locally decodable video.

```powershell
& "$build/VulkanSceneRenderer.exe" --record-camera-session recording.json 60 out/site-session
& "$build/VulkanSceneRenderer.exe" --inspect-camera-session out/site-session
& "$build/VulkanSceneRenderer.exe" --sample-camera-session out/site-session 5000000000 `
    inspection front out/front-at-5s.png
```

Press Ctrl+C to finish the current segments. The recorder writes bounded
per-track media segments and publishes a complete segment's index last.
When a recording stops unexpectedly, `--inspect-camera-session` reopens the
committed segments and lists staged or orphan files as `incompleteTail`.
The session `limits` and per-track recording status report disk reservations,
committed bytes, segment counts, discarded frames, and peak pending payload.
Short checkpoints bound unfinished work. Remux waits for a compatible IDR
at segment boundaries and reports unavailable ranges when media was missed.

`--sample-camera-session` returns a status for every track at a signed
nanosecond time. Available frames use half-open time ranges. Before a start,
through a gap, or for an unsynchronized track, the query returns that state.
The optional PNG is written for an available selected frame after verifying
its exact indexed media PTS. The PNG uses the coded dimensions and the decoded
track reports its `displayAspectRatio`. Inspecting the indexes and querying
times without decoding work in the default build.

To link robot poses or sensor telemetry, add `telemetry` entries to the job
with `kind` set to `twinRecording` or `telemetry`, a local `path`, and the same
clock anchor format. On a sample, the session reports the linked source time
so the calling tool can pass it to the existing robot or telemetry replayer.

Open an archive in **View → Camera player** with **Open session**, or launch
the editor with `--camera-session DIRECTORY`. **Follow session** uses the
indexed clock for mapped archive tracks. Unmapped footage plays on its own
media timeline. [Camera player controls](bim-live-robot-sensors.md#play-live-and-recorded-cameras-together)

## Record and replay a doorway run

Run these commands from the repository root in Developer PowerShell. The
recorder and viewer can replay an existing log without Jolt. Building and
running the simulator example requires `ENABLE_PHYSICS=ON`.

```powershell
cmake --preset windows-release -DENABLE_PHYSICS=ON
$build = 'out/build/windows-release'
cmake --build $build --target BimRoboticsSim BimRoboticsTwin BimRoboticsScene VulkanSceneRenderer
$fixture = 'tests/fixtures/robotics'
$model = "$fixture/doorway.ifc"
$work = 'out/twin-doorway'
New-Item -ItemType Directory $work

$scenario = Get-Content -Raw "$fixture/doorway-drive.json" | ConvertFrom-Json -AsHashtable
$scenario.driveSensors = @{ samplesPerSecondMilliHz = 20000 }
$scenario.lidar = @{
    scansPerSecondMilliHz = 10000
    azimuthSamples = 16
    maxRangeMeters = 10
    mount = @{ xyz = @(0, 0, 0.7) }
}
$scenario | ConvertTo-Json -Depth 8 | Set-Content -Encoding utf8 "$work/scenario.json"
& "$build/BimRoboticsSim.exe" $model "$work/simulation.json" doorway "$work/scenario.json"
& "$build/BimRoboticsTwin.exe" record "$work/simulation.json" "$work/timeline.json"
& "$build/VulkanSceneRenderer.exe" --model $model --bim-twin-replay "$work/timeline.json" `
    --bim-twin-time-ns 500000000 --camera-position 3.2 4.8 7.2 --camera-target 0 1.48 0
```

The replay starts paused. Use **BIM Twin Replay** to play, pause, reset
or scrub time. The starting cursor is clamped to the recorded range. The
viewport annotations include robot position and heading in BIM context.
Known BIM assets use their imported bounds, and unresolved IDs are reported
in the panel. These annotations appear in UI-inclusive PNGs. Viewport-only
and scene-linear captures continue to show the rendered scene.

`BimRoboticsTwin verify LOG.json` validates the recording and reports its
time range. `BimRoboticsTwin sample LOG.json TIMESTAMP_NS` emits a sampled
state as JSON for inspection. Simulation ticks convert to integer nanoseconds
by rounding down. The recorder retains committed base poses. IMU and LiDAR
events report when the simulator produced each observation. A physically
blocked motion can carry the measured contact on its base pose. Fleet mission
journals use the same contact field.

## Add planned paths and BIM asset state

A supplemental log shares the simulation's clock, source namespace, ordered
BIM fingerprint and freshness timeout. It can add planned paths and asset
state to a simulated run. Use a fresh output path for each recording.

```powershell
$report = Get-Content -Raw "$work/simulation.json" | ConvertFrom-Json -AsHashtable
$supplement = @{
    schema = 'container.bim-twin-telemetry'
    version = 1
    sourceNamespace = $report.sourceNamespace
    sceneSource = $report.sceneSource
    clockId = 'simulation-fixed-step'
    staleAfterNanoseconds = 2000000000
    events = @(
        @{
            timestampNanoseconds = 0
            entityId = $report.robotId
            kind = 'planned-path'
            source = 'operator:doorway-route'
            payload = @{ points = @(@(-1.5, 0.18, 1.2), @(1.5, 0.18, 1.2)) }
        },
        @{
            timestampNanoseconds = 1200000000
            entityId = 'bim/7:doorway/guid/9:door-guid'
            kind = 'bim-asset-state'
            source = 'operator:door-inspection'
            payload = @{ state = 'open' }
        }
    )
}
$supplement | ConvertTo-Json -Depth 10 | Set-Content -Encoding utf8 "$work/supplement.json"
& "$build/BimRoboticsTwin.exe" record "$work/simulation.json" "$work/annotated.json" `
    --supplement "$work/supplement.json"
```

Load `annotated.json` as the replay file to inspect both paths and the door
marker. The pose diagnostic measures the distance to the nearest point on the
active planned path when both tracks are fresh. Asset events annotate the
view and leave the authored door geometry and properties intact.

## Import external telemetry

Write a `container.bim-twin-telemetry` recording and pass it to
`BimRoboticsTwin import INPUT.json NEW_LOG.json`. Events use unsigned integer
nanoseconds in a single declared `clockId` and retain their producer
`source`. An external adapter can normalize its timestamps to this domain
before importing. The recorder has no middleware dependency.

| Event kind | Stable identity and payload |
| --- | --- |
| `robot-pose` | Robot ID with `position: [x, y, z]` in REP-103 metres and `yaw` in radians about +Z. A populated `contact` requires version 4. [Contact fields](bim-twin-operator-overlays.md#review-the-doorway-fixture) |
| `planned-path` | Same robot ID with `points: [[x, y, z], …]` in the same frame. An empty plan clears the path. |
| `sensor-status` | Sensor ID with text `state`. |
| `bim-asset-state` | BIM semantic entity ID with text `state`. Use the entity's ID from the semantic scene export. |
| `robot-health` | Robot ID with text `state` and optional `batteryPercent`. Available in version 2. |
| `task-status` | Robot ID with `taskId`, text `state` and optional `progress` from zero to one. Available in version 2. |
| `operator-alarm`, `sensor-frustum`, `occupancy-grid` | Spatial operator events available in version 3. [Payload fields and fixture](bim-twin-operator-overlays.md#review-the-doorway-fixture) |

The importer sorts out-of-order observations and rejects two events with the
same track and timestamp. Each robot's task and each entity's alarm have their own tracks. Replay holds
the latest eligible state. It interpolates position and shortest-arc yaw only between robot
samples whose spacing is within the freshness timeout. State becomes stale
once its age exceeds that timeout. Before a track's first event it has no
state. A pose contact stays at its measured point until the next pose replaces
it, and goes out of view when stale. A recording accepts up to 65,536 events and
32 MiB of JSON. The viewport trail uses up to 2,048 measured poses per robot.

The viewer matches the recording against the actual BIM source bytes and
metric scale. Its coordinate conversion accounts for the renderer's
`--import-scale`, so the overlay remains aligned when the model is enlarged
for inspection. [Coordinate conventions](coordinate-conventions.md#semantic-bim-export-for-robotics)
· [Export semantic BIM identities](ifc-import.md#export-a-semantic-scene-for-robotics)

Use message ingestion for an arriving feed that needs explicit duplicate,
age and asset-resolution diagnostics. [Ingest robot telemetry](bim-twin-ingest.md)

## Replay an indexed history

Use the optional SQLite history for several recordings from the same BIM
source and clock. It keeps older values, units, quality states and receipt
timestamps available for time-range inspection. The portable JSON and JSONL
commands are available in builds with or without SQLite.

Enable indexed history when configuring the CLI and editor. Windows SDK
builds can use the Windows SQLite library. Other builds require SQLite
development headers and a library discoverable by CMake.

```powershell
cmake --preset windows-release -DENABLE_TWIN_HISTORY=ON
$build = 'out/build/windows-release'
cmake --build $build --target BimRoboticsTwin VulkanSceneRenderer
```

Import any supported version of the portable recording. Use `ingest` on a
JSONL feed first to resolve it against its BIM model and bindings. The history
can hold several bounded recordings and can be reopened for later imports.

```powershell
$tool = "$build/BimRoboticsTwin.exe"
$fixture = 'tests/fixtures/robotics'
$history = 'out/doorway-history.sqlite'
& $tool ingest "$fixture/doorway.ifc" "$fixture/doorway-equipment.jsonl" `
    out/doorway-index-source.json bim-equipment gateway-monotonic `
    --equipment-bindings "$fixture/doorway-equipment-bindings.json"
& $tool history-import $history out/doorway-index-source.json
& $tool history-info $history
& $tool history-query $history 1000000000 6000000000 --channel pressure
& $tool history-sample $history 4500000000 --channel pressure
& "$build/VulkanSceneRenderer.exe" --model "$fixture/doorway.ifc" `
    --bim-twin-history $history --bim-twin-time-ns 5500000000
```

`history-query` returns the measured rows in the inclusive time range.
`history-sample` returns the held state, including stale flags and robot pose
interpolation. Both accept optional `--asset` and `--channel` selectors.
Pass the canonical BIM occurrence ID to `--asset` and the bound equipment
channel name to `--channel`. With no selectors, the queries cover all tracks.
Times are unsigned integer nanoseconds in the history's declared clock.

You can also open a history from **BIM Equipment** after loading its model.
In **BIM Twin Replay**, open **History range**, enter the start and end in
nanoseconds and click **Apply range**. The timeline slider then scrubs the
selected interval. **Automatic** restores the full timeline and loads
windows as you move through it. The editor loads preceding state and pose
context, so a reading can become stale even if its last observation predates
the window. Narrow the range if the window exceeds 65,536 events or 32 MiB
of encoded data, including replay context. Reopen the history after an
append to see the revised bounds.

### Append and reopen

Each portable input is imported in one transaction. If a batch contains a
conflict, none of its changes are committed. Earlier successful inputs in
the same invocation remain available. On restart, reimporting a completed
input is safe. An identical sample on the same track and source timestamp is
skipped and keeps the original arrival time. A different producer or
payload on that key is a conflict. The source namespace, ordered model
fingerprints, metric scale, clock and stale threshold must match the history.

The SQLite database identifies its application and schema version. This
release creates and reads version 1. Unknown versions are rejected before
writing. Keep the original portable recordings if the database must be
recreated on an older build. Keep the database and any adjacent SQLite
rollback journal together until the store has reopened after an interrupted
write. SQLite uses that journal and write access to recover the last
committed state.

### Repeat the validation

The regression imports all five portable versions, compares indexed samples
with the portable replayer and checks an equipment outage and recovery. The
full run imports 100,000 deterministic observations, interrupts a writer,
reopens the history and measures time-range queries and peak process memory.
It writes a machine-readable `results.json` in the output directory.

```powershell
python -B tests/validation/bim_twin_history_regression.py `
    --tool "$build/BimRoboticsTwin.exe" --output out/twin-history-validation
```

A Windows 11 release build using the system SQLite library on an AMD Ryzen
9 3900X stored 100,007 observations in 36.3 MiB. The run imported 100,000
new rows in 12.96 s with a 78.1 MiB peak working set. Query measurements
include native process startup, database open and JSON output.

| CLI operation | Runs | Median | p95 | Peak working set |
| --- | ---: | ---: | ---: | ---: |
| Held-state sample | 25 | 18.06 ms | 18.88 ms | 6.17 MiB |
| Filtered range of 64 rows | 25 | 18.77 ms | 19.84 ms | 6.18 MiB |
