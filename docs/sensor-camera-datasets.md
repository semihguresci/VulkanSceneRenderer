# Capture calibrated camera datasets

`VulkanSceneRenderer --sensor-camera` records aligned colour, depth and labels
from one IFC, IFCX or BIM model. By default it renders through a hidden window
without editor UI and exits after the scheduled captures. Use `--sensor-headless`
to capture without a display server. A Vulkan device is required. The capture
route uses Lit Deferred raster, native resolution,
1× MSAA and disabled TAA. Depth and labels cover opaque and alpha-mask
surfaces. Alpha-blended surfaces are unsupported. A glTF or GLB assembly
uses an explicit [glTF label sidecar](#capture-a-labelled-gltf-assembly).

Use the packaged `ContainerCapture.exe` to capture and compare a sample
offline by following [Replay the bundled recipe](windows-package-quick-start.md#replay-the-bundled-recipe).

Run the source examples from the repository root in Developer PowerShell
with a current build:

```powershell
cmake --build out/build/windows-release --config Release --target VulkanSceneRenderer
```

## Review overlays and dataset geometry

Authored review points, polylines, signs, images, and notes are editor overlays,
whether freely placed or attached to a model occurrence. They can appear in
editor screenshots that include UI when editor overlays are enabled. Calibrated
camera datasets exclude these overlays from RGB, depth, and semantic channels.

The calibrated camera CLI takes one native BIM or glTF/GLB model file. Its
visible surfaces contribute colour and depth according to the capture rules.
Semantic labels come from the BIM source mapping or the explicit glTF label
sidecar. Placements and bindings saved only in a review project stay in the
editor.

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

## Capture without a display server

Add `--sensor-headless` to `--sensor-camera` or `--write-sensor-gltf-labels`.
The renderer allocates an offscreen image for each frame slot and retires it
with the same submission fences that protect the color, depth and label
readbacks. Each capture uses the dimensions in its camera spec.

```bash
renderer=./out/build/linux-release/VulkanSceneRenderer
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer" --sensor-headless \
    --model assembly.glb --sensor-camera camera-static.json \
    --sensor-gltf-labels assembly-labels.json --sensor-normals \
    --sensor-output out/headless-camera --render-technique deferred-raster \
    --msaa 1 --no-taa
```

Use a Vulkan 1.4 device with a graphics-and-compute queue, dynamic rendering,
synchronization2, timeline semaphores, descriptor indexing with runtime arrays
and partially bound variable-count bindings, nonuniform sampled-image and
storage-buffer indexing, buffer device address, indirect draw counts, and
maintenance4, 5 and 6. The renderer also uses geometry shaders, anisotropic
samplers, fragment stores and atomics, shader draw parameters, host query
reset, multi-draw indirect and indirect first instance, and helper-invocation
demotion.
The Deferred G-buffer needs eight color attachments and a `D32_SFLOAT_S8_UINT`
or `D24_UNORM_S8_UINT` attachment with sampling and transfer support. It uses
RGBA8 UNORM for albedo and RGBA32F for material data. RGBA16F scene color and
R32 UINT IDs require color attachment, sampled, storage, and transfer
support. The final offscreen target uses single-sample BGRA8 or RGBA8 with
blending and transfer-source support. Ray queries are optional.

Initialization and unsupported device or format failures exit with a nonzero
status. An interrupted capture leaves its completed frame files in the output
directory and only a complete capture publishes `dataset.json`. Start another
capture in a fresh directory. The optional `--sensor-benchmark` report lists
the physical device, driver and `captureTarget`. [Run the dataset throughput and parity benchmark](dataset-capture-benchmark.md).

The Linux regression starts the renderer without X11 or Wayland environment
variables and exercises multiple resolutions, interruption and a subsequent
capture. Enable it on a Vulkan runner with the Khronos validation layer.

```bash
CONTAINER_RUN_GPU_SENSOR_CAMERA_HEADLESS=1 ctest --test-dir out/build/linux-release \
    --output-on-failure -R '^headless_sensor_camera_gpu_regression$'
```

The matched-device Windows parity regression requires exact UINT instance and
class labels and allows an absolute difference of 0.003 in scene-linear RGB
and 0.0003 m in axial depth. Its normal tolerance is 0.003 per component.

```powershell
$env:CONTAINER_RUN_GPU_SENSOR_CAMERA = '1'
ctest --test-dir out/build/windows-release -C Release --output-on-failure `
    -R '^headless_sensor_camera_parity_regression$'
```

## Author a recipe in the editor

Open **View → Dataset Recipe** and load a glTF or GLB assembly through
**Open assembly…** or **Folder Assets**. Choose **New from scene** to start
from the active asset and scene. For an existing recipe, enter its path or
use **Browse…**. Load a matching source asset in the viewport to edit its
occurrence labels.

Under **Classes and labels**, add a class ID and name. Select a mesh occurrence
in the viewport or hierarchy and choose **Assign selected**. Assign the same
class to additional parts to group them in the taxonomy. Each part keeps its
own instance ID. Use **Use viewport camera** to copy the active perspective
camera, including an authored glTF camera selected in the editor. Set output
intrinsics, seed, sample count, camera and object pose ranges, material
variants, lighting, background choices and optional noise. The recipe uses
metres, radians and REP-103 poses. A range with equal endpoints holds that
parameter fixed.

**Render preview** captures one sample through the same calibrated worker
as the CLI. The panel displays its RGB and sample ID while keeping the
editable recipe open. Finish a numeric or text field with **Tab** to commit
it. Use **Undo** and **Redo**, or **Ctrl+Z** and **Ctrl+Y** with the recipe dock
focused, to replay recipe edits.

![Dataset Recipe dock with the rendered first training sample beside the assembly viewport](images/robotics/dataset-recipe.png)

In the Windows replay below, **Preview sample** 1 becomes `assembly:0`.
The preview counter starts at one and sample IDs start at zero. The replay
at revision `92ec2e0e` verified two visible instances sharing class ID
`71`. Check the recorded `InstanceID` channel to distinguish the two parts.

Save the recipe in an existing folder that contains its source assets and
their external buffers and textures. **Save As** can rebase sources to an
enclosing package directory. The editor writes its class and label maps
under `capture-sidecars` and leaves the source asset files intact. Move the
recipe, sidecars and source asset tree together. Use **Ctrl+S** with the
recipe dock focused to save it.

The saved entry point works with either capture CLI. For the installed CLI,
use the renderer packaged alongside it or supply `--renderer`.

```powershell
ContainerCapture validate capture.json
ContainerCapture run capture.json --output out/recipe-capture
```

The native Windows integration check uses a Ninja Release build of both
`VulkanSceneRenderer` and `ContainerCapture`, the Khronos Vulkan validation
layer, and a Visual Studio developer PowerShell. It creates a two-part
fixture and uses the editor and CLI against the same saved recipe data.

```powershell
python -B tests/validation/dataset_recipe_editor_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/recipe-editor-proof `
  --expected-revision (git rev-parse HEAD)
```

## Capture from a seeded recipe

Keep the recipe, class map, labelled assets, and glTF sidecars in one portable
directory. Every asset reference is relative to the recipe. Keep external
glTF buffers and textures at the paths expected by each asset. A recipe uses
the same calibrated glTF capture route as a standalone sensor spec.

For example, with `assembly.glb` and `assembly-labels.json` in `out/recipe`,
save `classes.json` alongside them. Give each class the ID and name used in
your label sidecars.

```json
{
  "schema": "container.sensor-class-map",
  "version": 1,
  "classes": [{ "semanticId": 1, "name": "part" }]
}
```

Save this recipe as `out/recipe/capture.json` and adjust the scene, import
scale and poses to fit your assembly. The camera faces REP-103 +X at zero
rotation. Each pose axis is an inclusive `[minimum, maximum]` pair. Use equal
endpoints to hold an axis fixed.

```json
{
  "schema": "container.sensor-capture-recipe",
  "version": 1,
  "units": { "length": "meters", "angle": "radians", "worldFrame": "REP-103" },
  "seed": "17020371460024343411",
  "classMap": "classes.json",
  "channels": ["RGB", "Z", "InstanceID", "ClassID", "N"],
  "camera": {
    "intrinsics": {
      "width": 640, "height": 480, "fx": 500, "fy": 500,
      "cx": 320, "cy": 240, "nearMeters": 0.05, "farMeters": 15
    },
    "worldFromBase": {
      "xyz": [[-3.5, -2.8], [-0.15, 0.15], [1.2, 1.2]],
      "rpy": [[0, 0], [0, 0], [-0.08, 0.08]]
    }
  },
  "sources": [{
    "id": "assembly",
    "group": "assembly-family",
    "asset": "assembly.glb",
    "labels": "assembly-labels.json",
    "sceneIndex": 0,
    "metersPerSourceUnit": 1,
    "sampleCount": 4,
    "materialVariants": [-1],
    "objectPoses": [{
      "xyz": [[0, 0.1], [0, 0], [0, 0]],
      "rpy": [[0, 0], [0, 0], [-0.1, 0.1]]
    }]
  }],
  "splits": { "assembly-family": "train" },
  "appearance": {
    "lighting": [
      { "name": "default" },
      { "name": "warm-key", "direction": [-0.4, -0.4, 0.8],
        "color": [1, 0.85, 0.7], "intensity": 2.5, "environmentIntensity": 0.6 }
    ],
    "backgrounds": [null, [0.08, 0.12, 0.18]]
  }
}
```

`RGB`, `Z`, `InstanceID` and `ClassID` are required. Include `N` for shading
normals. Object poses translate in REP-103 world axes and rotate about the
target's origin using `Rz(yaw) × Ry(pitch) × Rx(roll)`. Omit `nodeIndex` to
move the assembly, or specify the authored glTF node index to move its
subtree and any mesh instances it owns. Pose targets must be disjoint. The
native glTF file, unit scale and occurrence IDs are retained. If a skinned
mesh uses joints outside its subtree, move the common ancestor of the mesh
and its joints or move the assembly. Position and angle endpoints are
bounded by ±1,000,000 metres and ±2π radians. Material
variant `-1` selects authored defaults. Nonnegative indices refer to the
asset's `KHR_materials_variants` definitions. Select only variants compatible
with opaque and alpha-mask sensor capture.

Lighting choices use scene-linear RGB colours, REP-103 directions and
intensities between 0 and 16. `{"name":"default"}` uses the renderer's
defaults with its procedural gradient sky. A `null` background shows that
gradient. An RGB background changes presentation independently of lighting.
Use `train`, `val` or `test` for each group. Put all related views and asset
revisions in the same group to keep them together when splitting the data.
Identical assets must share a group. The combined `sampleCount` across all
sources is limited to 1,000,000.

Optionally add `depthNoise` and `rgbNoise` inside `camera`. Depth noise takes
`stdDevMeters` in `[0, 10]` and `dropoutProbability` in `[0, 1]`. RGB noise
takes `stdDevLinear` in `[0, 1]`. Supply each as a `[minimum, maximum]` pair.
The recipe derives the noise seeds from the sample seed and records the exact
settings in the resolved camera spec. RGB noise or depth dropout also records
the unperturbed surface in `GroundTruthZ` under the calibrated camera rules.

From a source checkout, use the Python recipe runner to validate or preview
sampled jobs without starting Vulkan, or render a sample by its stable
`source:index` ID. The parent of `--output` must exist and the sample
directory must be new.

```powershell
python tools/run_sensor_capture_recipe.py validate out/recipe/capture.json
python tools/run_sensor_capture_recipe.py plan out/recipe/capture.json > out/plan.json
python tools/run_sensor_capture_recipe.py capture-sample out/recipe/capture.json assembly:2 `
    --renderer $renderer --output out/assembly-sample-2
python tools/run_sensor_capture_recipe.py capture-sample out/recipe/capture.json assembly:2 `
    --renderer $renderer --output out/assembly-sample-2-replay `
    --expect-receipt out/assembly-sample-2/sample.json
```

Each sample seed is derived independently from the recipe seed and sample ID.
Capturing samples in a different order preserves their sampled parameters.
Keep `sample.json` with each EXR. It records the recipe and class-map hashes,
asset and dependency hashes, sampled parameters, split, renderer build and
binary hash, and output fingerprints. `--expect-receipt` verifies the input
receipt and only publishes the replay if all recorded output bytes match.
Use the same renderer build, GPU and driver for a byte-for-byte check. The
single-frame dataset carries its recipe split through to the
[annotation exporter](sensor-annotation-export.md).

Add `--headless` to `capture-sample` for the offscreen Vulkan route. Use the
same capture target when verifying a replay against a prior receipt.

## Run and resume a capture batch

Use `sampleCount` in each recipe source to request multiple views. The source
checkout's Python batch runner validates the complete recipe and processes
samples in source ID and sample index order. It runs one Vulkan process and
publishes one sample at a time. The output directory must be new and its
parent must exist.

```powershell
python tools/run_sensor_capture_batch.py validate out/recipe/capture.json --renderer $renderer
python tools/run_sensor_capture_batch.py run out/recipe/capture.json `
    --renderer $renderer --output out/assembly-batch
```

`run` and `resume` print JSON progress records as each sample starts and
commits. Use `inspect` from a second terminal for the latest saved status.
Add `--samples` to include the state, split, frame directory and log path
for each sample. Add `--validation` to a single or batch capture to require
Khronos validation on the Vulkan instance and device. An error or missing
layer activation stops publication of the affected sample. A single capture
replays the renderer output when the process exits and prints the path to
the retained temporary log on failure. The batch records the failed sample's
log path in `progress.json`.

```powershell
python tools/run_sensor_capture_batch.py inspect out/assembly-batch --samples
python tools/run_sensor_capture_batch.py cancel out/assembly-batch
python tools/run_sensor_capture_batch.py resume out/recipe/capture.json `
    --renderer $renderer --output out/assembly-batch
```

`cancel` and Ctrl+C let the active renderer finish and commit its sample,
then stop before launching the next one. A cancelled runner exits with code
130. `resume` verifies committed samples against their receipts and captures
the remaining IDs. It also recovers a verified sample published just before
an interrupted checkpoint. Use the same recipe inputs, renderer executable,
and compiled shaders. A job allows one writer at a time.

Use `--headless` on both `run` and `resume` for offscreen Vulkan captures.
The batch records its capture target with its renderer fingerprint.

External C++ and Python projects can run, resume, inspect and verify the same
v1 batches through the [installed local capture API](local-capture-api.md).

`batch.json` records the immutable recipe, input receipts, renderer fingerprint
and sample count. `progress.json` records the latest checkpoint. Each directory
under `samples/source-<id>/<eight-digit index>` contains the native capture
and `sample.json` with file fingerprints. A sample appears at its final
path after all of its files are ready. The corresponding renderer log is
under `logs/source-<id>/`. Use `inspect` to find the sample and log for a
failed write or renderer invocation. The batch is finished when its progress
state reads `complete`. A forced stop can leave private `.capture-*`
directories. Resume verifies the sample directories under `samples/`.

## Monitor a capture and review annotations

Open **View → Capture Jobs** and choose a saved recipe JSON. **Use saved
recipe** fills in the recipe currently saved in **Dataset Recipe**. Enter a new
output directory under an existing parent and choose **Start**. The editor runs
the offscreen capture worker through the same local API as `ContainerCapture`.
The viewport stays available while the dock shows the current sample, committed
count, destination, and any failure and its sample log.

**Cancel** lets the active sample finish before the job stops. After restarting
the editor, use **Open batch** on its output folder to recover the saved status.
Choose the same recipe and select **Resume**. The capture runner checks the
recipe, assets, renderer and shaders, and verifies committed output before it
continues. CLI jobs using the same checkpoint format can also be inspected here.

Choose **Review frames** in Capture Jobs to browse its committed prefix. Open
**View → Dataset Review** directly to inspect a sensor-camera recording folder
with `dataset.json`. Use the frame list or enter a one-based frame number. The
RGB, Depth, Class ID, and Instance ID views share the same top-left grid.
Normals are available for recordings with shading normals. Click the image or
type zero-based X and Y in **Pixel probe** to read the class, instance, and
axial depth in metres. The probe identifies background, unlabelled surfaces,
and invalid depth where applicable.

To review an existing COCO export, select the frame, enter its annotation
export folder and choose **Load export**. **Masks** and **Boxes** draw the
exported instance masks and bounding boxes over the channel display. For a batch
sample, run the exporter on that sample's `samples/source-<id>/<index>`
directory. The reviewer checks that the export matches the frame dimensions,
class mapping and visible instance pixels. An empty recorded frame can be
reviewed with its corresponding empty export. [Export sensor annotations](sensor-annotation-export.md)

![Dataset Review dock showing three masks and boxes on the recorded assembly beside the active editor scene](images/robotics/dataset-review.png)

The dock on the right shows the recorded `part:0` frame. The main viewport
can show a different scene while you inspect it. In this 127 × 95 frame,
the green surface covers part of the left piece. Compare these two probes
from the Windows replay at revision `93e667b0`.

| X, Y | Depth | Instance ID | Class ID | Surface |
| --- | ---: | ---: | ---: | --- |
| 44, 46 | 1.80 m | 0 | 0 | Unlabelled foreground |
| 47, 47 | 3.00 m | 4027724801 | 4027121697 | Visible part behind it |

Zero IDs can still indicate a real surface with valid depth. The replay
checks the same pixels after resizing the dock. Its `results.json` records
the readings under `pixels.occluded` and `pixels.visible`.

Run the Windows replay from a Visual Studio developer shell with a Ninja
Release build and the Vulkan validation layer. It uses a labelled assembly,
an occluder, and an empty view to verify recovery and the review controls.

```powershell
python tests/validation/dataset_capture_jobs_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/capture-jobs-review
```

## Capture a rectified stereo pair

Add a `stereo` object to a version-1 camera spec and use the same
`--sensor-camera` and `--sensor-output` options.

```json
"stereo": {"baselineMeters": 0.12, "rightCx": 640.5}
```

The existing intrinsics, mount and trajectory define the left eye. The
right eye has parallel axes and sits `baselineMeters` along the left
camera's +X axis. Both eyes share dimensions, focal lengths, vertical
principal point and depth range. Omit `rightCx` to use the left principal
point. Use pinhole intrinsics and unmodified depth for stereo. Both eyes
sample the same committed tick, including recorded BIM door poses.

The version-1 `container.stereo-camera-dataset` manifest records the pair
count, both calibrations, the column-major `leftFromRight` transform and
the shared label map. `left/frame-00000000.exr` and
`right/frame-00000000.exr` store the usual RGB, axial depth and labels,
with per-eye JSON metadata. `pair-00000000.json` records the common tick,
sample index and both camera poses. Its `pair-00000000.exr` carries FLOAT
`LeftDisparity` and `RightDisparity` and UINT `LeftStatus` and
`RightStatus`. The final `dataset.json` marks the capture complete.

Disparity is source X minus projected X in the other eye, in pixels.
With baseline `B`, positive axial depth `Z`, and horizontal focal length
`fx`, the left result is `fx × B / Z + cxLeft − cxRight`. The right result
is `−fx × B / Z + cxRight − cxLeft`. For equal principal points,
the left disparity ranges from `fx × B / farMeters` to
`fx × B / nearMeters`. A horizontal principal-point offset shifts that
range and can produce a valid finite-depth zero. Pixel centres are
`(column + 0.5, row + 0.5)` from the top-left image edge.
[Pinhole projection reference](https://docs.opencv.org/4.x/d9/d0c/group__calib3d.html)

| Code | Correspondence status |
| --- | --- |
| 0 | Valid, including exact zero disparity. |
| 1 | Invalid source depth. |
| 2 | Projected correspondence outside the other image. |
| 3 | Closer sampled geometry occludes the projected point. |
| 4 | Invalid depth at the projected location in the other image. |
| 5 | Available depth or surface identity leaves the match unresolved. |

Invalid disparity samples contain NaN. The correspondence check uses
the other eye's measured axial depth. It interpolates reciprocal depth
between neighbouring pixel centres when their nonzero surface IDs agree
and their depths differ by at most 5% of the nearer sample. Otherwise it
uses the nearest centre, breaking ties toward the larger image X.
The depth comparison uses the greater of 0.1 mm and 20 parts per million
of source axial depth. Silhouette results reflect the available raster
samples.

Specs without a `stereo` object continue to produce single-camera datasets.
The [native stereo regression](../tests/validation/bim_stereo_camera_windows_runtime_regression.py)
checks analytic planes, asymmetric occlusion, a moving rig and the existing
mono capture format. Set `CONTAINER_RUN_GPU_SENSOR_CAMERA=1` before running
`ctest -R '^bim_stereo_camera_gpu_regression$' --output-on-failure` in a
Windows build with the Vulkan validation layer available.

## Record optical flow between capture times

Set `"opticalFlow": true` in a version-1 camera spec. Use the same
`--sensor-camera`, `--sensor-output`, and optional `--sensor-trajectory`
arguments used for RGB-D. The export supports calibrated camera motion
relative to a static IFC or labelled glTF scene, plus the committed rigid
IFC door poses in a moving-geometry replay. A fixed glTF object pose
perturbation applies to the whole recording. Use a separate capture for
`--sensor-benchmark`, which measures RGB-D timing without flow processing.

The `opticalFlow` entry in `dataset.json` lists the actual recorded sample
pairs, tick and time for each endpoint, and the EXR and JSON file patterns.
For example, if the camera records simulation ticks 0, 3 and 6, the flow files
cover 0 → 3 and 3 → 6 with `deltaTicks: 3` each. The vectors measure total
displacement across the interval in pixels. If a scheduled capture is lost,
the recording fails before publishing its completion manifest.

The mono export adds `flow/flow-00000000.exr` and
`flow/flow-00000000.json` for the pair beginning at sample zero. Stereo
exports separate time pairs in `flow/left` and `flow/right` using each eye's
own calibration. The first frame supplies only a forward grid and the last
supplies only a backward grid. A single-frame capture has an empty list of
pairs. The existing RGB-D files retain their layout.

Each pair EXR holds FLOAT `ForwardU`, `ForwardV`, `BackwardU` and
`BackwardV`, plus UINT `ForwardStatus` and `BackwardStatus`. A forward
vector is projected destination minus source in the earlier image. A
backward vector starts in the later image and points to the earlier one.
Positive U points right and positive V points down. Pixel centres are
`(column + 0.5, row + 0.5)` from the top-left image edge. Pair metadata
records the two unjittered pinhole poses and intrinsics.
[MOVi forward and backward flow annotations](https://github.com/google-research/kubric/blob/main/challenges/movi/README.md)

| Code | Visibility |
| --- | --- |
| 0 | Visible correspondence, including an exact zero vector. |
| 1 | Background in the source image. |
| 2 | Projected point outside the destination image or its depth range. |
| 3 | Closer sampled geometry occludes the projected point. |
| 4 | Destination depth is missing at the projected location. |
| 5 | Available depth or instance identity leaves the match unresolved. |
| 6 | Invalid source depth. |

Both displacement components contain NaN for nonzero status codes. The
export back-projects the source depth to a metric point, applies the change
in its occurrence's rigid pose, and checks destination depth and instance
identity before writing a valid vector. It interpolates reciprocal axial
depth across a locally planar footprint when the neighbouring samples
agree on the instance and their depth span is at most 5% of the nearest
depth. Otherwise it uses the nearest pixel centre. The depth test uses the
greater of 0.1 mm and 20 parts per million of the projected axial depth.
Visibility at silhouettes reflects the available raster samples. Use
pinhole intrinsics with zero distortion.
Flow uses ideal axial depth before optional depth noise or dropout. Opaque
and alpha-masked surfaces can contribute. Blended BIM surfaces are excluded
and active glTF blend or transmission materials follow the RGB-D capture
rejection policy.

The [native optical flow regression](../tests/validation/bim_optical_flow_windows_runtime_regression.py)
checks stationary and translated views, a simulated door passing in front of
a wall, forward and backward reprojections, and gaps between simulation
ticks. With physics and windowed tests enabled in a Windows build, set
`CONTAINER_RUN_GPU_SENSOR_CAMERA=1` before running
`ctest -R '^bim_optical_flow_gpu_regression$' --output-on-failure`.

## Export 6D object poses for BOP

Set `"bop": true` in a version-1 camera spec and capture a glTF or GLB
scene with `--sensor-gltf-labels`. Use a single undistorted pinhole camera.
The annotated parts must be rigid, opaque geometry. Unlabelled scene objects
can occlude the annotated parts. The recorder saves the exact resolved draw
geometry and instance pose after applying the scene selection, metric import
scale, and any fixed object pose overrides. The ordinary RGB-D files keep
their existing layout.

Run the exporter with Python and NumPy after the capture completes.

```powershell
python tools/export_bop_dataset.py --dataset out/parts-capture --output out/parts-bop
```

The export writes `models/obj_*.ply`, `models/models_info.json`, and scene
directories such as `test/000000` with `scene_camera.json`, `scene_gt.json`,
`scene_gt_info.json`, and `rgb`, `depth`, `mask`, and `mask_visib` images.
The `--splits` option supplies the same frame assignments used by the
[annotation exporter](sensor-annotation-export.md). For the test split,
`test_targets_bop19.json` counts occurrences with at least 10% visibility
per model and image.
[Official BOP scenewise format](https://github.com/thodan/bop_toolkit/blob/master/docs/bop_datasets_format.md)

Each model uses a right-handed Z-up frame centred on its axis-aligned
3D bounds. Repeated occurrences of the same model can share a BOP
`obj_id` while keeping distinct scene instance IDs. Scale, shear and
reflection are baked into model variants so each `cam_R_m2c` is a
proper rotation. PLY coordinates and camera translations are in
millimetres. The BOP camera looks along +Z with +X right and +Y down.
The exporter subtracts 0.5 from the capture's principal-point coordinates
to express `cam_K` in BOP's integer pixel-centre convention. Stored
16-bit PNG depth represents axial distance. Multiply by `depth_scale`
to recover millimetres. Use `--depth-scale` to change the default 1 mm
per stored unit when the sensor depth would exceed the PNG range.

For each annotated occurrence, the recorder evaluates the model alone
with the captured camera and depth clipping planes. It uses a canvas
three times the image dimensions, with the original viewport in the
centre. The cropped result is the full mask. The larger canvas supplies
`px_count_all`, so truncation at the image edge reduces `visib_fract`.
`px_count_valid` counts covered image pixels that have nonzero exported
depth. The visible mask uses the native instance IDs and keeps the
scene's occlusion. An entirely occluded occurrence retains its pose and
has an empty visible mask and zero visibility fraction. The export receipt
counts raster edge pixels where the native visible mask extends the
isolated silhouette.
[BOP toolkit visibility and silhouette counts](https://github.com/thodan/bop_toolkit/blob/master/scripts/calc_gt_info.py)

The [native BOP regression](../tests/validation/bop_sensor_dataset_windows_runtime_regression.py)
checks calibrated landmarks, a rotated part, shared and scaled models,
occlusion, image truncation and empty masks. With NumPy and the official
BOP Toolkit reader and its dependencies available, add
`--bop-toolkit <checkout> --require-toolkit` to that script to verify the
export with the official reader.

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
The example stops before the camera crosses the rendered door. Reports that
contain only base motion replay against the imported BIM geometry. To replay
a supported moving door, include the [committed door states](#replay-a-hinged-ifc-door)
in the trajectory.

The trajectory must be a version-1 `container.bim-robotics-simulation` report
with contiguous history starting at tick zero, REP-103 coordinates and times
matching `tick / ticksPerSecond`. The camera tick rate must match the report.

## Replay a hinged IFC door

Add `doorMotions` to a batch `BimRoboticsSim` scenario. Select a canonical
IFC door occurrence from the BIM scene manifest. Specify its vertical hinge
in world-space REP-103 metres and its yaw relative to the authored leaf
in radians. Keyframes start at tick zero and have strictly increasing ticks.
The simulator interpolates yaw linearly and holds the last keyframe.

```json
"doorMotions": [{
  "entityId": "bim/5:rooms/guid/22:0000000000000000000044",
  "hingeMeters": [0, -0.58, 1.2],
  "keyframes": [
    {"tick": 0, "yawRadians": 0},
    {"tick": 6, "yawRadians": -0.7853981633974483},
    {"tick": 12, "yawRadians": -1.5707963267948966}
  ]
}]
```

Use the `rooms` namespace for this leaf in
`tests/fixtures/robotics/inspection-route-rooms.ifc`. If a different door
should start open, give it a fixed open angle in `doorMotions`. The legacy
`openDoorIds` setting removes colliders and cannot be combined with recorded
hinge motion. Batch simulation supports up to eight doors with usable rigid
leaf geometry and rejects motion that overlaps the robot at a committed tick.

The report's optional `movingBim` descriptor uses schema
`container.bim-moving-geometry` version 1. It lists stable occurrence IDs
in the order used by each `history[tick].movingBim` array. Each pose has four
columns of four numbers and transforms the authored REP-103 world geometry
into its committed position at that tick. The report pins the namespace,
ordered model fingerprints, unit scale, and tick clock.

Use `--sensor-trajectory` with that report and the same BIM source revision.
Deferred camera capture applies each committed delta before recording RGB,
depth, and labels. Door labels retain their authored IDs through the swing.
Moving captures publish the ordered IDs as `bimMovingEntityIds` in
`dataset.json` and the deltas as `bimMovingWorldDeltas` in each frame's
metadata. The editor restores the authored placements after capture.

Camera and LiDAR use independent sampling rates on the same committed clock.
Compare their observations at equal integer ticks. For example, at 12 Hz a
4 Hz camera and a 6 Hz LiDAR share ticks 0, 6, and 12 in a 12-tick run.
Intermediate ticks retain their individual samples. The dataset recorder
preserves absent samples as null. [Record synchronized BIM datasets](bim-robotics-datasets.md)

The Windows native replay derives a test copy of the two-room fixture with
the physical geometry intact and the virtual room-volume meshes omitted.
It compares closed, mid-swing and open depths and labels against an independent
ray check. It also verifies the combined dataset and legacy static playback.

```powershell
cmake --build out/build/windows-release --config Release --target BimRoboticsSim VulkanSceneRenderer BimRoboticsDataset
$bin = 'out/build/windows-release'
$env:CONTAINER_RUN_GPU_SENSOR_CAMERA = '1'
python -B tests/validation/bim_moving_door_windows_runtime_regression.py `
    --renderer "$bin/VulkanSceneRenderer.exe" --sim "$bin/BimRoboticsSim.exe" `
    --dataset "$bin/BimRoboticsDataset.exe" --output out/moving-door-proof
```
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
