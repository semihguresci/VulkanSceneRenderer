# Capture calibrated camera datasets

`VulkanSceneRenderer --sensor-camera` records aligned colour, depth and labels
from one IFC, IFCX or BIM model. It renders through a hidden window without
editor UI and exits after the scheduled captures. A Vulkan-capable GPU is
required. The capture route uses Lit Deferred raster, native resolution,
1× MSAA and disabled TAA. Depth and labels cover opaque and alpha-mask
surfaces. Alpha-blended surfaces are unsupported. A glTF or GLB assembly
uses an explicit [glTF label sidecar](#capture-a-labelled-gltf-assembly).

Run the examples from the repository root in Developer PowerShell with a
current build:

```powershell
cmake --build out/build/windows-release --config Release --target VulkanSceneRenderer
```

## Capture one static view

Save this as `camera-static.json`:

```json
{
  "schema": "container.sensor-camera",
  "version": 1,
  "intrinsics": {
    "width": 640,
    "height": 480,
    "fx": 500,
    "fy": 500,
    "cx": 320,
    "cy": 240,
    "nearMeters": 0.05,
    "farMeters": 15
  },
  "worldFromBase": { "xyz": [-1.5, 0, 1.2], "rpy": [0, 0, 0] },
  "baseFromCamera": { "xyz": [0, 0, 0.7] },
  "timing": {
    "ticksPerSecond": 60,
    "framesPerSecondMilliHz": 10000,
    "firstTick": 0,
    "lastTick": 0
  }
}
```

Capture the checked-in millimetre IFC doorway fixture:

```powershell
& '.\out\build\windows-release\VulkanSceneRenderer.exe' `
    --model tests/fixtures/robotics/doorway.ifc `
    --sensor-camera camera-static.json `
    --sensor-output out/doorway-camera-static `
    --sensor-namespace doorway `
    --render-technique deferred-raster --msaa 1 --no-taa
```

The base is 1.5 m before the doorway, on its 1.2 m floor. The camera is
mounted 0.7 m above that base and faces base +X by default. The output
directory must be new, including for a repeated capture.

`fx` and `fy` are focal lengths in pixels. `cx` and `cy` are principal-point
coordinates measured from the top-left image edge. Pixel centres are
`(column + 0.5, row + 0.5)`. Near and far distances are positive optical-axis
distances in metres. Positions use the building-local REP-103 frame: +X
forward, +Y left, +Z up. `rpy` angles use radians and rotation order
`Rz(yaw) × Ry(pitch) × Rx(roll)`.

Camera coordinates use +X right, +Y up and −Z forward. The default mount maps
camera right to base −Y, camera up to base +Z and camera forward to base +X.
Optional `baseFromCamera.rpy` rotates this default orientation about the base
axes. Exported `worldFromCamera` matrices retain these camera axes and use
column-major layout. See the [coordinate conventions](coordinate-conventions.md#semantic-bim-export-for-robotics).

## Capture a labelled glTF assembly

Generate a label sidecar for the active scene, edit it, then run the same
static or fixed-tick camera playback used for BIM. The template uses the
actual imported file fingerprints, units, scene index, and authored
occurrence identities. Use a new output file for the template.

```powershell
$renderer = '.\out\build\windows-release\VulkanSceneRenderer.exe'
& $renderer --model assembly.glb --write-sensor-gltf-labels assembly-labels.json
& $renderer --model assembly.glb --sensor-camera camera-static.json `
    --sensor-gltf-labels assembly-labels.json --sensor-normals `
    --sensor-output out/assembly-camera `
    --render-technique deferred-raster --msaa 1 --no-taa
```

Use the same `--gltf-scene` zero-based scene index and `--import-scale` on
both commands when overriding the asset defaults. The sidecar records
metres per source unit from the import scale. Frame poses and reported
depths are metric. The capture holds the selected glTF animation pose
fixed across camera views and uses the original triangle detail.

The `container.gltf-sensor-labels` version-1 sidecar contains a source
receipt with the exact primary file SHA-256 and byte size, plus receipts
for the external resources read by the importer. File names and mesh
names can repeat. Each row in `instances` uses a zero-based `nodeIndex`
from the authored glTF and an optional zero-based `instanceIndex` from
`EXT_mesh_gpu_instancing`. An ordinary node uses `null` for `instanceIndex`.
All primitives in one selected occurrence share its label. The order of
GPU object slots and the camera viewpoint have no effect on these IDs.

The template gives every visible authored triangle occurrence an `instanceId`
and the class `part` with `semanticId` 1, regardless of its material. Edit
`classes` to name your classes and give each one a positive UINT32 `semanticId`.
Assign each selected occurrence's `semanticId` and unique positive UINT32 `instanceId`
in `instances`. Remove rows for objects you want to leave unlabelled.
Capture rejects a stale source receipt, scene or unit mismatch, and a
label whose authored occurrence has no visible geometry in the selected
scene. Regenerate the template after an asset revision and review the
mapping before capturing again.

Each glTF frame is one OpenEXR with these aligned channels:

| Channels | Type | Meaning |
| --- | --- | --- |
| `R`, `G`, `B` | FLOAT | Scene-linear sRGB |
| `Z` | FLOAT | Positive axial depth in metres, zero for no observation |
| `InstanceID`, `ClassID` | UINT | Exact sidecar instance and class IDs, zero for background and unlabelled surfaces |
| `N.X`, `N.Y`, `N.Z` | FLOAT, optional | G-buffer shading normal in the REP-103 world frame of `worldFromCamera` |

Vector normals use +X forward, +Y left and +Z up. They include the
renderer's normal mapping and double-sided orientation. Unlabelled
opaque objects still occlude labelled objects and retain depth and
available normals. Alpha-mask cutouts follow the material cutoff.
The capture rejects active alpha-blended or transmissive materials and
Gaussian splats. This keeps surface labels and depth aligned to the
scene's opaque and masked surfaces. Invalid depth and normals are zero.
RGB can still show the background. Distortion and depth augmentation
use the existing calibrated camera rules. With `GroundTruthZ`, the labels
and normals align to that channel's surface.

`dataset.json` version 2 references the canonical `labels.json`
and records the source receipt, units, and channel policy. The
`materialVariantIndex` field records the zero-based glTF variant selected with
`--gltf-variant`, or `null` for the asset's default materials. Frame JSON
records intrinsics, pose, and top-left pixel convention. Existing BIM
datasets retain version 1 and their `SemanticID` channel. Lighting
variation is supported for glTF. Captured materials use their authored
values.

The [Camera Placement workspace](camera-placement.md) exports a static spec
with an explicit `worldFromCamera` pose. This form uses the same column-major
metric matrix as frame metadata and takes the place of `worldFromBase` and
`baseFromCamera` in a single-view capture.

## Replay fixed-tick base poses

With `ENABLE_PHYSICS=ON`, generate a trajectory using `BimRoboticsSim`:

```powershell
cmake --build out/build/windows-release --config Release --target BimRoboticsSim
& '.\out\build\windows-release\BimRoboticsSim.exe' `
    tests/fixtures/robotics/doorway.ifc out/doorway-trajectory.json doorway `
    tests/fixtures/robotics/doorway-drive.json
```

Save a second camera spec as `camera-replay.json`, using the same intrinsics
and mount as above. Remove `worldFromBase` and replace `timing` with:

```json
"timing": {
  "ticksPerSecond": 60,
  "framesPerSecondMilliHz": 10000,
  "firstTick": 0,
  "lastTick": 60
}
```

```powershell
& '.\out\build\windows-release\VulkanSceneRenderer.exe' `
    --model tests/fixtures/robotics/doorway.ifc `
    --sensor-camera camera-replay.json `
    --sensor-trajectory out/doorway-trajectory.json `
    --sensor-output out/doorway-camera-replay `
    --sensor-namespace doorway `
    --render-technique deferred-raster --msaa 1 --no-taa
```

This records 11 views at ticks 0, 6, …, 60, with timestamps 0, 0.1, …, 1 s.
The example stops before the camera crosses the rendered door. Trajectory
replay consumes committed base positions and yaw. The BIM geometry remains
the imported snapshot. Door state changes and other physics motion in a
simulation report are not replayed into the rendered scene.

The trajectory must be a version-1 `container.bim-robotics-simulation` report
with contiguous history starting at tick zero, REP-103 coordinates and times
matching `tick / ticksPerSecond`. The camera tick rate must match the report.
A supplied trajectory and `worldFromBase` are mutually exclusive.

`framesPerSecondMilliHz: 10000` means 10 Hz. The first capture occurs at
`firstTick`. Each subsequent capture uses the first fixed tick at or after
its ideal time. Timestamps come from that tick, independently of render or
file-write duration. Without a trajectory, omitted timing captures one static
frame at tick zero. With a trajectory, omitted timing uses its tick rate and
history extent, at up to 10 Hz. Explicit rates can reach one frame per tick.

## Read the output

Each sample index has two files, starting with `frame-00000000.exr` and
`frame-00000000.json`. The EXR channels share one top-left pixel grid:

| Channel | EXR type | Meaning |
| --- | --- | --- |
| `R`, `G`, `B` | 32-bit `FLOAT` | Scene-linear RGB in linear-sRGB primaries. HDR values are retained. |
| `Z` | 32-bit `FLOAT` | Observed axial depth, `-camera.z`, in metres. Zero means background or an invalid observation. |
| `InstanceID` | 32-bit `UINT` | Exact instance label. Aligned to `GroundTruthZ` when that channel is present. |
| `SemanticID` | 32-bit `UINT` | Exact semantic class label. Aligned to `GroundTruthZ` when that channel is present. |
| `GroundTruthZ` | 32-bit `FLOAT` | Optional ideal axial depth after lens resampling and before depth noise or dropout. Zero means no ideal surface sample. |

Read the label channels as integers to preserve every ID. `labels.json`, with
schema `container.bim-sensor-labels` version 1, maps instances to semantic
entities, authored GUIDs, source occurrences and representations. Its class
table maps semantic IDs to IFC classes, including `UNCLASSIFIED` for class 1.
Numeric IDs belong to the asset snapshot. Resolve their meaning through this
manifest. `--sensor-namespace` defaults to the model's filename stem.

Each version-1 `container.sensor-camera-frame` JSON records tick, seconds,
sample index, intrinsics, metric `worldFromCamera`, channel conventions,
distortion and noise settings, and invalid-pixel counters. Labels and frame
metadata are independent of the image encoding.

Files are written atomically without replacing existing files. `dataset.json`
is written after all scheduled images and metadata have completed. Its
version-1 `container.sensor-camera-dataset` record gives the frame count,
filename patterns, label manifest, colour space and surface policy. Treat this
file as the completion marker. A directory left without it is incomplete.
Choose a fresh destination for another run.

Use the [offline annotation exporter](sensor-annotation-export.md) to write
COCO visible-instance masks and YOLO detection boxes from these frames.

## Simulate camera observations

Add optional fields to the camera spec to vary the appearance and sensor
observations of a fixed scene.

```json
"distortion": { "k1": -0.08, "k2": 0.01, "p1": 0.001, "p2": 0, "k3": 0 },
"depthNoise": { "stdDevMeters": 0.002, "dropoutProbability": 0.08, "seed": 17 },
"rgbNoise": { "stdDevLinear": 0.006, "seed": 19 },
"appearance": { "lightingVariation": 0.4, "materialVariation": 0.25, "seed": 23 }
```

Brown–Conrady coefficients use normalized image coordinates with +X right and
+Y down. The exporter pulls each distorted output centre back into the ideal
image. RGB uses bilinear interpolation. Depth and both labels use the same
nearest source pixel. Out-of-image, singular or locally folded mappings write
zero to all channels.

Depth noise adds Gaussian error in metres. Depth dropout independently
invalidates each ideal surface observation with the specified probability in
`[0,1]`. Both use the depth seed, sample index and destination pixel. A dropped
measurement or one outside the inclusive `[nearMeters, farMeters]` interval is
written as zero in `Z`. RGB noise adds independent Gaussian samples to each
scene-linear color component, with its own seed and a lower bound of zero.
HDR values can exceed one.

Active RGB noise, depth dropout or appearance variation adds `GroundTruthZ`.
Its values and both ID channels describe the ideal visible surface, including
when observed `Z` is zero due to dropout or noise. A capture using only legacy
depth noise retains the six-channel format and clears the IDs where depth
noise takes a measurement outside the clip interval. RGB noise and dropout
operate after lens resampling.

The appearance settings vary scene lighting and the BIM materials used by the
camera draw. Both variation amounts range from zero to one. The directional
and environment irradiance gains are independently sampled in
`[1 − lightingVariation, 1 + lightingVariation]`. Each imported material or
fallback color gets linear RGB tint factors in `[1 − materialVariation, 1]`.
The experiment seed fixes these values throughout the recording. Light
positions, weather, alpha tests, source materials, geometry and BIM identities
retain their authored values. The camera manifest records the seed, variation
amounts and applied lighting gains.

Omitting these controls gives an ideal capture. Reusing a seed and the same
camera path reproduces the sampled parameters and CPU noise. Rendered HDR
values may vary across GPU drivers or builds. The simulator documents the other
[seeded LiDAR observation settings](physics-integration.md#scan-bim-colliders-with-planar-or-multi-ring-lidar).

Declared native IFC length units supply the metric scale automatically. For
IFCX or BIM input without declared metric units, pass
`--sensor-meters-per-renderer-unit SCALE` with a finite positive value. This
value states how many metres one renderer unit represents, including any
`--import-scale` applied to the geometry. The label manifest records the
effective scale used for camera placement and depth conversion.

The spec permits dimensions from 1 to 8192 per axis, at most 8,388,608 pixels,
and at most 1024 captures through tick 8191. Device readback limits can reduce
the usable image size. Capture requires drawable BIM geometry with declared
metric scale or an explicit unit override, and valid labels for visible surfaces. Screenshot, diagnostic
capture, scene export and other capture-sequence modes are mutually exclusive
with this dataset mode.
