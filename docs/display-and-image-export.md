# Display grading and image export

Scene Controls keeps the existing layout. In **Post-process**, choose ACES,
Reinhard, Clipping, Filmic, Uncharted 2, AgX, or Khronos PBR Neutral. Saturation
and contrast are directly visible. Expand **Color Grading** for white balance,
tint, vibrance, shadow/highlight colors, reset, and preset save/load. Defaults
preserve the previous ACES output.

Expand **Export Image** and enter an output path without an extension:

| Action | Output |
| --- | --- |
| Scene EXR | Floating-point RGB scene radiance in linear sRGB, before bloom, exposure, grading and editor overlays. Requires Lit display mode. |
| Viewport PNG | Displayed image with tone mapping and grading, excluding the editor UI and its gizmos. Scene diagnostics such as selection outlines and enabled BIM floor-plan linework can still appear. |
| Window PNG | Displayed image including enabled editor overlays. |

Both display PNGs store the composited RGB image with opaque alpha.

Each image has a `.capture.json` sidecar recording dimensions, color space,
source, display settings, whether UI is included, the renderer build, and the
primary scene graph, geometry, object data and material revisions. The build
revision is embedded when the renderer is built. A `-dirty` suffix identifies
tracked changes in the build checkout, and `unknown` means Git revision
information was unavailable. Path-traced images also identify the submitted
reference content revision. Transparent raster
surfaces contribute to scene HDR before bloom, auto exposure, and EXR readback
with or without TAA. The temporal resolve discards prior
color when switching between the editor view and EXR capture so selection
outlines stay out of raw exports. Export errors appear in Scene Controls, and
interactive errors leave the application running.

Both raster renderers and the progressive path-tracing viewport use the same
display and capture path. Path-traced EXR metadata identifies its source as
`path-trace-mean` and includes sample and diagnostic counts.
An analytic shadow matte exports as `path-trace-shadow-matte` with
`linear-mask` values for compositing. The sidecar records ground mode and
the effective firefly clamp.

In Deferred raster, Forward raster, and Path tracing, the BIM floor plan appears in display
PNGs and stays out of raw EXR. Path tracing keeps its accumulated radiance
when floor-plan settings change. [BIM floor-plan overlay](reference-path-tracing.md#bim-floor-plan-overlay)

For captures of BIM models, the capture sidecar and CLI telemetry identify
the model format, renderer revision and rendering engine in `bim`.
`bim.floorPlan` records the overlay toggle, selected elevation, depth test,
style and available draw counts for each elevation under `storeyFilter`.
The filter is empty when viewing all storeys. `enabled` means the overlay
was requested and the selected elevation has draw commands under that filter.
Capture sequences can set `bimStoreyFilter` to select all storeys with an
exact label, or set `bimStoreyIdFilter` to select one source-qualified storey.
The sidecar records the selected identity in `storeyIdFilter`. Set either
filter to an empty string by itself to show all storeys.
Capture sequences can set `bimBoxClip` with `enabled`, `invert`, `min`, and
`max` fields. The bounds are world-space coordinates in metres. The same
box applies to rendering, viewport picking, and depth probes.
`pipeline` and `pipelineReady` describe the standard floor-plan pipeline for
those settings and whether it is available. The captured frame's
`recordedRoute` can be `scene-color`, `oit` (order-independent transparency),
`presentation`, or `none`. `recordedPipeline` names the pipeline the
submitted floor-plan commands used and is null when there were no such commands.
`viewportRoute` identifies where the active view can show linework. Depth and
other buffer-only views report `excluded-by-display-mode`. Overview can show
linework in its Lit tile. Shadow Cascades shows the plan in grayscale with
transparent surfaces omitted in both raster engines.
`bimFloorPlanImageRoute` records the route for each captured image and reports
`excluded-from-scene-linear` for raw EXR. Actual coverage depends on the
camera, linework, and depth test.

An explicit `--display-mode` must be supported by the active raster engine at
startup and after a scripted engine switch. Tile Light Heat Map is available in
Deferred Raster. An unsupported switch stops the sequence before that frame is
written. Earlier captures remain available.

Command-line examples:

```text
VulkanSceneRenderer.exe --tone-map agx --white-balance 5100 --vibrance .5
VulkanSceneRenderer.exe --tone-map neutral --save-display-grade grade.json
VulkanSceneRenderer.exe --display-grade grade.json
VulkanSceneRenderer.exe --display-mode lit --capture-frame 9 --screenshot scene.exr
VulkanSceneRenderer.exe --model room.glb --render-technique deferred-raster --msaa 1 --no-taa --capture-data --screenshot scene.exr
VulkanSceneRenderer.exe --capture-frame 9 --screenshot-viewport --screenshot viewport.png
VulkanSceneRenderer.exe --auto-exposure --capture-frame 32 --screenshot viewport.png
VulkanSceneRenderer.exe --render-technique path-tracing --path-spp 8 --path-sample-series 4,16,64 --screenshot reference.exr
```

Use `--screenshot-offscreen` for batch export without a window or Vulkan
presentation surface. The command renders at the requested window dimensions
into a regular Vulkan image and defaults to Lit. PNG uses the viewport
composition with tone mapping and grading. EXR preserves the scene-linear
export behavior. Both sidecars record `"captureTarget": "offscreen"`.
The editor and windowed CLI remain available for PNGs that include the UI.

```text
VulkanSceneRenderer.exe --model room.glb --width 1600 --height 900 --screenshot-offscreen --screenshot viewport.png
VulkanSceneRenderer.exe --model room.glb --render-technique path-tracing --path-sample-series 4,16,64 --screenshot-offscreen --screenshot reference.exr
```

With `--capture-sequence`, schedule images and telemetry on frames that render.
If the sequence skips a requested frame or leaves the window minimized at that
frame, the command reports the frame and exits with an error. Earlier captures
stay available. An offscreen sequence can resize its target using `resize`.
Window minimization and swapchain events require a windowed capture.

Run `screenshot_offscreen_gpu_regression` with
`CONTAINER_RUN_GPU_SCREENSHOT_OFFSCREEN=1` and the Khronos Vulkan validation
layer to check full-frame PNG and EXR output before and after a target resize
and reuse of both frame slots. The test runs without a desktop session.
Use `--compare-windowed` when running the script directly to also check
parity with windowed exports and UI-inclusive PNG on a machine with a desktop.

`--capture-data` writes `scene.data.exr` and `scene.data.json` alongside the
regular `scene.exr` from the same frame. It requires a primary glTF or GLB
scene, Deferred raster, native resolution, 1× MSAA and TAA disabled. The
data EXR stores camera-space depth in metres in `Z` and world-space shading
normals in `N.X`, `N.Y` and `N.Z` as FLOAT channels. `ObjectID` is an exact
UINT channel. The nearest opaque or alpha-mask-passing surface supplies the
data. Background pixels have zero depth, normal and ID. Blended surfaces
still affect scene RGB.

The JSON lookup maps nonzero IDs to visible render objects, including
non-selectable objects and separate instances of the same glTF node. It
records scene graph and glTF source indices when available. IDs are local
to the captured scene state. The data EXR uses uncompressed scanlines.

`--path-sample-series` exports raw EXR checkpoints from one accumulation with
playback held at the starting pose. Give up to 64 strictly increasing counts
from 1 to 16,777,216. The last count becomes the sample limit. In the example,
the first image is `reference.samples-00000004.exr`. Each checkpoint has a
capture sidecar with the exact requested and accepted samples per pixel, the
seed and bounce limit, plus a telemetry file. The renderer shortens a batch
as needed to reach the requested count. It stops the series on an accumulation
reset or on unsupported or rejected samples at a checkpoint. It also stops if
it cannot publish a complete checkpoint. Earlier checkpoints remain available
for analysis. Use a fixed camera and scene, and omit `--path-samples`, `--capture-frame`,
`--warmup-frames`, `--capture-sequence`, and `--path-target-ms` for this mode.
The scene fixtures and independent target seeds for measuring convergence are
described in the [reference calibration guide](reference-calibration.md).

Presets contain all nine version 1 fields. Loading rejects duplicate or unknown
fields, unsupported versions, nested malformed data, oversized input, and values
outside the UI ranges. Saving validates before replacing an existing file and
uses atomic publication. Later command-line options override loaded presets.

Vulkan readback uses a storage buffer bound only for the capture frame, a
fragment-to-host memory dependency, and completion of the submitting frame's
fence before encoding. The regular descriptor is restored after completion.
Host and Slang push-constant layouts are paired at 128 bytes.

The native regression scripts require Python, NumPy, Pillow and, for EXR checks,
OpenCV with OpenEXR support. Run on a Vulkan device with validation layers:

```text
python tests/validation/display_grade_runtime_regression.py PATH_TO_EXE OUTPUT_DIRECTORY
python tests/validation/scene_linear_capture_runtime_regression.py PATH_TO_EXE OUTPUT_DIRECTORY
python tests/validation/scene_linear_selection_history_runtime_regression.py PATH_TO_EXE OUTPUT_DIRECTORY
python tests/validation/reference_sample_series_runtime_regression.py PATH_TO_EXE OUTPUT_DIRECTORY
python tests/validation/scene_data_capture_runtime_regression.py PATH_TO_EXE OUTPUT_DIRECTORY
```

They check analytic tone curves and emission, transparent coverage, preset
validation, raw-radiance independence, resize with TAA, and overlay exclusion on
both raster renderers, including selection outlines from earlier frames. The
reference series test checks exact checkpoints,
batch-size independence, GPU-timed adaptive batches, and rejection of diagnosed
paths. It also checks that blocked sidecars preserve earlier checkpoints and
existing outputs, and that a retry can publish the full checkpoint.

On an interactive Windows desktop, the opt-in visibility test compares PNG and
EXR output with the renderer window visible, half covered, cropped to half its
client area by a Win32 window region, hidden, and restored. It verifies desktop
coverage and client dimensions around every capture and uses the local renderer
MCP endpoint to request captures. The script accepts `--window-origin X Y` to
place the test window on an unobstructed monitor using physical screen pixels.
Add `--probe-monitor-edge` to move the right half of the client area beyond the
desktop's rightmost monitor. The test verifies the physical monitor boundary and
the original client extent around each capture before restoring the window.

```powershell
$env:CONTAINER_RUN_GPU_CAPTURE_VISIBILITY = '1'
ctest --test-dir out/build/windows-release -C Release -R '^scene_linear_capture_visibility_gpu_regression$' --output-on-failure
```

The same visibility test runs on Linux with X11-enabled GLFW and the renderer
MCP endpoint. Set `DISPLAY` to a dedicated X server without a window manager. Its
screen must fit the full 640×480 test window. The test verifies the renderer
window's process ID, screen geometry, and the opaque cover before and after
each capture. It compares visible, half-covered, hidden, and restored images.
It also compares a half-window crop if the X11 SHAPE extension is available.
With `--probe-monitor-edge`, it uses the X screen's right boundary.

To measure native clipping with `VK_TRUE`, build the test layer and pass its
directory to the visibility test. The control changes the swapchain flag
at creation and forwards the original scissors. The test pairs each control
with a production run on the same display backend, Vulkan device UUID, driver
library, and renderer build. The report lists changed pixels by capture type
and desktop state. Qualification counts viewport PNG or
scene-linear EXR damage within the native region observed around each capture.
Viewport PNG evidence requires a change larger than one 8-bit RGB level. EXR
evidence includes stale or nonfinite pixels and finite differences past the
adjacent representable float. The report keeps window PNG differences for
diagnosis. Exposed pixels must match the visible control exactly. Vulkan permits
the driver to retain obscured pixels with `VK_TRUE`. Add
`--require-native-clipping` when qualifying a driver with a measurable clipping
effect. [Vulkan swapchain specification](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainCreateInfoKHR.html)

```powershell
$build = 'out/build/windows-release'
cmake --build $build --config Release --target swapchain_capture_clip_layer VulkanSceneRenderer
$env:CONTAINER_RUN_GPU_CAPTURE_VISIBILITY = '1'
python -B tests/validation/scene_linear_capture_visibility_runtime_regression.py `
    "$build/VulkanSceneRenderer.exe" out/native-capture-clipping --managed-output `
    --probe-monitor-edge `
    --clipping-control-layer-dir "$build/test-fixtures/swapchain-capture-clip/Release"
```

On Linux, run the same control against an X11 session. The Vulkan loader must
be able to find `VK_LAYER_KHRONOS_validation`. The command below requires the
driver to show a native clipping effect in the `VK_TRUE` control.

```sh
build=out/build/linux-release
cmake --build "$build" --config Release --target swapchain_capture_clip_layer VulkanSceneRenderer
CONTAINER_RUN_GPU_CAPTURE_VISIBILITY=1 \
    python3 -B tests/validation/scene_linear_capture_visibility_runtime_regression.py \
    "$build/VulkanSceneRenderer" out/native-capture-clipping-x11 --managed-output \
    --clipping-control-layer-dir "$build/test-fixtures/swapchain-capture-clip/Release" \
    --require-native-clipping
```

The deterministic clipping regression checks the clipping flag at
startup and after resize. Its test layer limits the scissors to emulate a
partly or fully clipped drawable when the control forces `clipped = VK_TRUE`.
The forced controls detect missing PNG pixels and stale EXR values. An application
that requests `VK_FALSE` must preserve both PNG scopes and every EXR pixel. The
desktop test above exercises the installed driver with native windows.

```powershell
cmake --build out/build/windows-release --config Release --target swapchain_capture_clip_layer VulkanSceneRenderer
$env:CONTAINER_RUN_GPU_CAPTURE_CLIPPING = '1'
ctest --test-dir out/build/windows-release -C Release -R '^swapchain_capture_clipping_gpu_regression$' --output-on-failure
```

The Windows RTX 2080 SUPER run passed 81 captures with Vulkan synchronization
validation. Scene-linear EXRs matched clean controls in both raster renderers
with TAA, FSR and DLSS. The 32-, 128- and 512-sample Cornell EXRs matched the
accepted convergence baseline byte for byte. [Windows Vulkan results](../tests/visual-regression/scene-linear-export/windows-nvidia/scene-linear-export-results.json)

Adapted tone curves retain their permissive notices in
`tone-curves-Apache-2.0.txt`; Windows packages include that license.

## Review a local video

Open **View → Video review**, browse to a local MP4 or Matroska file, and
choose **Open video**. The first frame opens paused. Use **Play**, **Pause**,
or **Next frame** in the dock. **Stream details** shows the codec, coded
dimensions, pixel format, rotation, color matrix and range.
The preview applies the video's sample aspect ratio and display rotation
when it fits the image to the dock.

Enter a signed presentation timestamp in the stream's native time base and
choose **Seek**. The decoder seeks to a preceding random-access point and
decodes forward. The preview shows the frame at or before the requested PTS,
with requests outside the stream clamped to its first or final frame.
The panel shows the actual presented PTS and its time in seconds.
Playback uses the decoded presentation times, including variable intervals.

Decoding runs on a worker with one current frame and a playback lookahead.
The Vulkan preview uses one reusable image and staging buffer per frame slot.
The render command stream uploads each frame before the editor samples it.
Closing the panel retires the preview and closes the decoder. File and decoder
errors appear in the panel.

### Optional decoder build

Enable the FFmpeg backend with `ENABLE_VIDEO_DECODER`. On Windows, point
`CONTAINER_FFMPEG_ROOT` to a shared SDK containing its `include`, `lib` and
`bin` directories. On other platforms, CMake finds libavformat, libavcodec,
libavutil and libswscale through pkg-config. The default build keeps media
dependencies optional.
[FFmpeg packages](https://ffmpeg.org/download.html) ·
[FFmpeg decoding API](https://ffmpeg.org/doxygen/trunk/group__lavc__encdec.html)

```powershell
cmake -S . -B out/build/windows-release -DENABLE_VIDEO_DECODER=ON -DCONTAINER_FFMPEG_ROOT=C:/SDK/ffmpeg
cmake --build out/build/windows-release --target VulkanSceneRenderer video_decoder_tests
```

| Tested container | Codec | Timing and display cases |
| --- | --- | --- |
| MP4 | H.264, 8-bit YUV 4:2:0 | Variable PTS, reordered frames, BT.709 limited range, 90° display rotation |
| Matroska | H.264, 8-bit YUV 4:2:0 | Variable PTS, reordered frames, BT.709 limited range |
| Matroska | FFV1, lossless RGB | Repeated opening timestamps, seeks and frame stepping |

Use the [fixture generator](../tests/validation/video_pts_fixtures.py) with
ffprobe and an FFmpeg build that includes libx264 and FFV1. It generates
numbered recordings with known color patches and an independent decode oracle. Set
`CONTAINER_VIDEO_TEST_FIXTURES` to the generated directory to run the enabled
decoder tests. The native Windows replay drives the actual controls and checks
the presented frame counter and colors in viewport captures.
Set `CONTAINER_CAMERA_SESSION_TEST_ARCHIVE` to a finalized recording from the
[camera session regression](../tests/validation/camera_session_runtime_regression.py)
to include the independent archive pause and resume test.

```powershell
python -B tests/validation/video_pts_fixtures.py --encoder C:/Tools/ffmpeg.exe `
  --ffprobe C:/SDK/ffmpeg/bin/ffprobe.exe --output C:/fixtures/video-pts
$env:CONTAINER_VIDEO_TEST_FIXTURES = 'C:/fixtures/video-pts'
ctest --test-dir out/build/windows-release --output-on-failure -R '^video_decoder_tests$'
python -B tests/validation/video_review_windows_runtime_regression.py `
  --build-dir out/build/windows-release --fixtures $env:CONTAINER_VIDEO_TEST_FIXTURES `
  --ffmpeg-bin C:/SDK/ffmpeg/bin --output-dir out/video-review
```

## Export a timestamped video

Build with `ENABLE_VIDEO_ENCODER=ON` to enable **View → Video export** and the
headless `--export-video FILE` command. The encoder and decoder options are
independent. On Windows they use the same `CONTAINER_FFMPEG_ROOT` shared SDK.
H.264 / MP4 requires even output dimensions. Use FFmpeg with OpenH264 for
software encoding, or configure a supported Vulkan Video or NVIDIA hardware
encoder. Include OpenH264 to retain software fallback. FFV1 / Matroska preserves
RGB losslessly and supports variable frame durations with FFmpeg 6.1 or later.
[Hardware video setup](bim-live-robot-sensors.md#enable-hardware-video) ·
[FFmpeg’s OpenH264 documentation](https://ffmpeg.org/ffmpeg-codecs.html#libopenh264) ·
[FFmpeg’s muxing documentation](https://ffmpeg.org/doxygen/trunk/group__lavf__encoding.html)

Choose a source and a new destination in the dock, or load a JSON export job
into the same controls. The output fits the full source image into the requested
size, with black bars when the aspect ratios differ. Choose top-left display
orientation or a vertical flip. H.264 exposes a target bitrate and encodes
BT.709 limited-range YUV. FFV1 keeps full-range RGB. Both use an sRGB transfer.

For H.264, choose **Output → Encoder backend** to set the backend for the
next export. **Application default** follows the process preference. With
**Automatic**, **Vulkan Video**, or **NVIDIA (NVENC)**, enter a **Device ordinal**
from 0 to 255 or use `-1` for the backend's default device.

| Source | Input | Image policy |
| --- | --- | --- |
| Render queue PNGs | Ordered frame manifest | Display sRGB. Declare whether the source captures include editor UI. |
| Recorded camera | Completed mono BIM v1 or glTF v2 sensor-camera dataset folder | Convert full-resolution scene-linear RGB to display sRGB with channel clipping. |
| Live robot RGB | One local live sensor snapshot stream | Use the original RGB samples before preview masking. **Use current robot feed** selects the stream already open in the editor. |

The recorded movie contains RGB. The original calibrated EXRs, metric depth,
UINT labels and normals stay in the dataset. For older capture manifests with
no native clock, declare `sourceTimeBase` and use the exact tick rational that
created the capture. The exporter checks the sidecar times against that clock.

```json
{
  "version": 1,
  "source": "recordedCamera",
  "input": "capture-dataset",
  "output": "camera-review.mkv",
  "width": 1920,
  "height": 1080,
  "encoding": "ffv1Matroska",
  "timing": "vfr",
  "timeBase": {"numerator": 1, "denominator": 1000},
  "sourceTimeBase": {"numerator": 1, "denominator": 1000},
  "finalDurationPts": 40,
  "orientation": "topLeft",
  "color": "linearToSrgb"
}
```

```powershell
cmake -S . -B out/build/windows-release -DENABLE_VIDEO_ENCODER=ON -DCONTAINER_FFMPEG_ROOT=C:/SDK/ffmpeg
cmake --build out/build/windows-release --target VulkanSceneRenderer
out/build/windows-release/VulkanSceneRenderer.exe --export-video camera-job.json
```

Paths in the job are relative to the job file. Select `cfr` and supply
`frameRate` as a rational in frames per second to space output frames evenly.
Select `vfr` and supply `finalDurationPts` to preserve the intervals between
source ticks. In either mode, the chosen time base must represent each interval
exactly. Matroska stores time in milliseconds. Use `h264Mp4` for MP4 and an
optional `bitrate` in bits per second. Use `displaySrgb` for viewport and live
sources. A direct `renderQueue` job includes `includesUi` and points to a JSON
manifest with `version`, `timeBase` and ordered `frames`. Each entry has `path`
relative to the manifest, `tick`, `frameIndex`, and `includesUi`. Camera
provenance can be included as `cameraNode` or `angleDegrees`.

For an H.264 job, set `encoderBackend` to `software`, `auto`, `vulkan`, or
`cuda` to choose the encoder backend for that export. With `auto`, `vulkan`,
or `cuda`, `encoderDevice` accepts an optional integer ordinal from 0 to 255.
For example, `"encoderBackend": "vulkan"` and `"encoderDevice": 0` request
Vulkan Video on device 0. An explicit backend without an ordinal uses its
default device. Omitting both fields uses the process preferences
`CONTAINER_VIDEO_ENCODE` and `CONTAINER_VIDEO_ENCODE_DEVICE`. The export
status and `.video.json` receipt show the actual backend and any fallback.

Offline exports read the source in order and do not drop frames. **Cancel export**
in the editor or Ctrl+C in the CLI discards the unfinished movie and receipt.
Recorded camera export checks for cancellation between EXR scanlines.

A live queue holds four frames by default. Set `liveQueueFrames` from 1 to 8.
When the queue fills, it drops the newest incoming frame and counts it separately from
sequence gaps in the snapshot feed. Use **Stop and finalize** or press Ctrl+C in
the CLI to drain the queue, or set `liveMaxFrames` to stop after observing a
fixed number of snapshots. A session, robot or clock change also finalizes the
current stream.

If the live snapshot is unreadable, the exporter reports the read problem and
waits for the file to become readable. A snapshot with invalid content fails
the export. **Stop and finalize** remains available while waiting for input.

The exporter writes the movie and its `.video.json` receipt only after closing
the playable container. It uses new output paths and leaves source files in
place. The receipt maps every source tick and frame index to presentation time
and duration in the muxed time base, and records the stop reason and drop counts.

## Render a queue of stills and turntables

Save the scenes using the editor's **Save As** command. Create a JSON job
list like the example below. Paths are relative to the list's directory.
`cameraNode` is the glTF source node index of a camera in the saved default
scene. An orbit uses a world-space target, a horizontal radius, and a
vertical offset from the target, in scene units with +Y up.

```json
{
  "schemaVersion": 1,
  "jobs": [
    {
      "name": "Interior still",
      "scene": "interior.glb",
      "renderer": "path-tracing",
      "width": 1280,
      "height": 720,
      "output": "renders/interior.exr",
      "cameraNode": 4,
      "sampling": { "samples": 64, "samplesPerFrame": 8, "bounces": 6, "seed": 1 }
    },
    {
      "name": "Turntable",
      "scene": "interior.glb",
      "renderer": "forward-raster",
      "width": 960,
      "height": 540,
      "output": "renders/orbit.png",
      "video": {
        "output": "renders/orbit.mp4",
        "encoding": "h264Mp4",
        "timeBase": { "numerator": 1, "denominator": 1000 },
        "frameRate": { "numerator": 25, "denominator": 1 }
      },
      "orbit": { "target": [0, 1, 0], "radius": 6, "height": 2, "frames": 24 }
    }
  ]
}
```

Run the queue with Python 3.10 or newer from the repository root or the
extracted Windows package. If you move `tools/render_queue.py`, keep
`vulkan_diagnostics.py` and `renderer_launch_options.json` from the same
release beside it. The queue checks its launch arguments against this local
description before starting the renderer. Rendering needs a desktop session
and Vulkan.

```powershell
python tools/render_queue.py validate jobs.json
python tools/render_queue.py run --renderer out/build/windows-release/VulkanSceneRenderer.exe jobs.json
```

Add `--validation` to `run` to require Khronos validation on both the Vulkan
instance and the device. Missing layer activation or a validation error
prevents the affected frame from being published. The queue prints the
diagnostic category, line and byte column and saves the original renderer
log in `render-validation-*/renderer.log` beside the planned output.

Use `validate --save-as another-folder/jobs.json` to save a copy with paths
that still point to the original scenes and destinations. Keep the source
scenes and external assets available when reopening the list.

Choose `forward-raster`, `deferred-raster`, or `path-tracing` for either
output format. Raster jobs default to one sample, TAA off, and no warm-up.
Set `sampling.msaa`, `sampling.taa`, or `sampling.warmupFrames` to change
those settings. TAA requires 1× MSAA. Path-tracing jobs default to 64 samples
per pixel, four per frame, eight bounces, and a seed of one. Each view
starts a fresh accumulation. Orbit `fov` defaults to 45 vertical degrees.

Turntables write `orbit.0001.png`, `orbit.0002.png`, and so on, with one
view per angle and no duplicate closing frame. Each image has the standard
capture and telemetry sidecars. The queue checks every planned image and
sidecar before rendering. Jobs with existing or duplicate destinations
fail while the other jobs can run. Ctrl+C cancels the active job and keeps
completed frames. The queue then advances to the next job and returns 130
when it finishes. For a retry, choose an unused destination or move the
completed frames and their sidecars before rendering that job again.

Add `video` to a PNG job to encode the verified images after the full job
renders. For H.264, the `video` block accepts `encoderBackend` and
`encoderDevice` with the same values as direct video export jobs. The queue
uses the capture dimensions and excludes editor overlays.
It keeps the stills and sidecars alongside the finished movie. Its video
receipt preserves the render queue frame index and camera node or orbit angle.
