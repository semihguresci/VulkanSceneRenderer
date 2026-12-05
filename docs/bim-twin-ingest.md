# Ingest robot telemetry for BIM replay

`BimRoboticsTwin ingest` takes a stream of timestamped messages and produces
a recording for the BIM Twin Replay viewport. The same message and receipt
types are available to adapters through `Container/robotics/TwinIngest.h`.
Each session uses one verified BIM model and one clock domain.
[Subscribe over MQTT](bim-twin-mqtt.md) or [monitor OPC UA nodes](bim-twin-opcua.md).

## Submit a JSONL feed

Build `BimRoboticsTwin` from the repository root, then save one message per
line in `out/doorway-events.jsonl`. Here the timestamps are nanoseconds on
the gateway clock and poses use the building-local REP-103 frame in metres.

```jsonl
{"schema":"container.bim-twin-event","version":1,"clockId":"gateway-monotonic","receivedTimestampNanoseconds":1000000000,"event":{"timestampNanoseconds":950000000,"entityId":"robot/base","source":"robot:controller","kind":"robot-pose","payload":{"position":[-1,0,1.2],"yaw":0}}}
{"schema":"container.bim-twin-event","version":1,"clockId":"gateway-monotonic","receivedTimestampNanoseconds":1000000000,"event":{"timestampNanoseconds":950000000,"entityId":"robot/base","source":"robot:diagnostics","kind":"robot-health","payload":{"state":"nominal","batteryPercent":78}}}
{"schema":"container.bim-twin-event","version":1,"clockId":"gateway-monotonic","receivedTimestampNanoseconds":1050000000,"event":{"timestampNanoseconds":1000000000,"entityId":"robot/base","source":"planner:inspection","kind":"task-status","payload":{"taskId":"inspect-entrance","state":"running","progress":0.5}}}
{"schema":"container.bim-twin-event","version":1,"clockId":"gateway-monotonic","receivedTimestampNanoseconds":1050000000,"assetReference":"ifc-guid","event":{"timestampNanoseconds":1000000000,"entityId":"door-guid","source":"gateway:door-contact","kind":"bim-asset-state","payload":{"state":"open"}}}
```

```powershell
cmake --build out/build/windows-release --target BimRoboticsTwin
$tool = 'out/build/windows-release/BimRoboticsTwin.exe'
$model = 'tests/fixtures/robotics/doorway.ifc'
& $tool ingest $model out/doorway-events.jsonl out/doorway-telemetry.json doorway gateway-monotonic
& $tool sample out/doorway-telemetry.json 1000000000
```

The positional arguments give the model, input feed, fresh output path,
BIM namespace, and clock ID. `--stale-after-ns N` changes the freshness
window from its default of two seconds. If the source has no declared
metric units, supply verified scale evidence with
`--metres-per-renderer-unit N`. Ingestion records the exact IFC bytes or
ordered IFCX source layers and the physical scale used to resolve the model.

| Kind | Event payload |
| --- | --- |
| `robot-pose` | `position` in REP-103 metres and `yaw` in radians about +Z. |
| `robot-health` | Text `state` and optional `batteryPercent` in the inclusive range 0–100. |
| `task-status` | `taskId`, text `state`, and optional `progress` in the inclusive range 0–1. |
| `bim-asset-state` | Text `state` for a BIM asset. |
| `sensor-status` | Text `state` for a sensor. |
| `planned-path` | `points` in REP-103 metres. An empty array clears that robot's plan. |

A complete `robot-pose` sample can carry one `contact`. Use the canonical
collider or robot ID in `otherEntityId`, the measured contact in `positionMeters`
in building-local REP-103, and an optional unit `normal` pointing toward the
reporting robot. Send the next complete pose without `contact` to clear it.
For a working feed, use `tests/fixtures/robotics/doorway-operator.jsonl`.
[Review the doorway fixture](bim-twin-operator-overlays.md#review-the-doorway-fixture)

For BIM asset state, `entityId` defaults to the stable occurrence ID from
`BimRoboticsScene`. Set `assetReference` to `ifc-guid` to use an authored
IFC GUID. A unique GUID resolves to the canonical occurrence ID. An
ambiguous GUID requires an explicit occurrence ID. Receipts retain both the
input reference and resolved identity. Asset events remain telemetry
annotations. [Semantic BIM identity guide](ifc-import.md#export-a-semantic-scene-for-robotics)

## Ordering and receipts

- Every receipt timestamp must be in the configured clock. Receipt times on
  that clock advance monotonically, including when an observation is
  rejected. An observation from the future or older than the freshness
  window is rejected. An age equal to the window is valid.
- A fresh event arriving behind the latest observation on its track is
  accepted into history and marked `accepted-out-of-order`. The latest view
  keeps the newer observation. Each task ID has its own track for that
  robot, so different tasks can report at the same instant.
- An identical fresh event on the same track and timestamp is a `duplicate`.
  A differing event at that key is a `conflict`. This check compares the
  resolved entity, producer, and payload. A duplicate adds no history row.
- The CLI reports each accepted, rejected, duplicate, or malformed row in
  its stdout JSON, with a disposition code. A mixed feed publishes the
  accepted subset to a new file. If zero events are accepted, the command
  returns a failure before publishing a recording.

The typed `latest(nowNanoseconds)` view returns the latest observation per
track at or before the requested time, with a stale flag. Timeline replay can
interpolate between fresh pose samples. A contact follows the freshness of its
sample and stays at its measured position. Health and task events require
recording version 2, alarms, frusta and occupancy grids require version 3, and
a populated pose contact requires version 4. All use the version-1 JSONL event
envelope. [Spatial payloads](bim-twin-operator-overlays.md#review-the-doorway-fixture)

The viewer also opens existing version-1 logs. The feed
limits are 512 KiB per row, 64 MiB total and 65,536 rows.
[Open a recording in the BIM viewport](bim-twin-replay.md)

## Bind equipment channels

Open the IFC or IFCX model in the editor and select an occurrence. In
**View → BIM Equipment**, enter its gateway source, channel, measurement
name, type, and unit, then choose **Bind selected**. Each source and channel
pair owns a separate track. **Save bindings** writes a version-1 JSON map.
The saved occurrence ID and optional IFC GUID witness survive editor restarts.
A GUID-only entry resolves only when the loaded model has one matching
occurrence. Ambiguous GUIDs and missing or changed occurrence IDs show a
diagnostic. Choose the intended occurrence before rebinding the row.

Typed feeds use `container.bim-twin-equipment-reading` version 1. Submit
`source`, `channel`, `clockId`, `timestampNanoseconds`,
`receivedTimestampNanoseconds`, `quality`, and `value` for each reading.
The binding adds its occurrence, measurement name, type, and unit to the
record. `number` values are finite JSON numbers and `state` values are text.
Use `good` with a typed value, `missing` with `null`, and `bad` with a typed
value or `null`. Zero is a valid numeric reading. Unitless channels use an
empty unit string. Typed observations use recording version 5. Legacy
event envelopes and recordings remain readable.

Use one gateway clock domain for source and receipt times. Source time
determines the replay cursor and when a reading becomes stale. Receipt time
determines ingest ordering and bounds how old a newly arrived packet can be.
An identical retransmission keeps the first accepted receipt timestamp.

The doorway fixture binds a pressure reading and a discrete contact to the
same door. It includes a duplicate, a missing reading, bad quality, and
recovery. Replace the output path on subsequent runs.

```powershell
$tool = 'out/build/windows-release/BimRoboticsTwin.exe'
$fixture = 'tests/fixtures/robotics'
& $tool ingest "$fixture/doorway.ifc" "$fixture/doorway-equipment.jsonl" `
    out/doorway-equipment.json bim-equipment gateway-monotonic `
    --equipment-bindings "$fixture/doorway-equipment-bindings.json"
& $tool sample out/doorway-equipment.json 4500000000
& $tool sample out/doorway-equipment.json 5000000000
```

Open the binding map and output recording in **BIM Equipment**. Use **BIM
Twin Replay** to scrub the recording. The readings table shows the last accepted
value for the selected occurrence with both timestamps and its reported quality.
With **Follow JSON snapshots** enabled, publish updated recordings by
atomically replacing the watched file. The editor detects replacements even
when they have the same size and modification time. Live age advances using
local monotonic time elapsed since the newest gateway receipt was loaded. The
latest known receipt anchors that estimate in the feed's clock domain.
Scrubbing uses the exact recorded timing.

Run the Windows editor and CLI comparison from a Visual Studio developer
shell with a Ninja Release build of `VulkanSceneRenderer` and
`BimRoboticsTwin` and the Vulkan validation layer.

```powershell
python tests/validation/bim_equipment_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/equipment-replay
```

With Mosquitto and the [MQTT adapter's Python dependencies](bim-twin-mqtt.md)
installed, add `--mqtt-broker $mosquitto` with the path to `mosquitto.exe`.
This checks the two bound readings in the native dock while the adapter
publishes snapshots to disk. The test stops its loopback broker, checks that
the readings become stale, restarts the broker, and checks that the same
editor follows the recovered values. It then seeks the recorded observations
and compares both displayed readings with the CLI. The output contains
live and replay PNGs and a `results.json` report.
