# Monitor live robot sensors in the BIM viewport

Launch `VulkanSceneRenderer` with an IFC model and `--robot-sensors FILE` to
open the **Robot Sensors** panel in the editor. The panel displays synchronized RGB, axial depth,
and robot motion from the latest camera tick. LiDAR appears when a scan was
sampled at the same tick. The viewport shows the robot's base position, heading,
and the first 3 m of the camera viewing volume when the active BIM source
matches the sensor feed. **Robot Sensors** and **BIM Twin Replay** share the
right column when both are active.

Use **Inspector** to show or hide Scene Controls. Use the menu bar to open a
model, find scene tools, or change render mode. The shared command bar holds the
selection and transform tools. Open **Tool settings** for coordinate space,
axis constraints, navigation, and snapping. The camera menu next to the
orientation cube switches projection and selects top, bottom, and side views.

![Green robot marker and blue camera volume in the inspection room, with RGB, depth and LiDAR readings in the right dock](images/readme/robot-sensors-docked.png)

Follow the blue camera volume through the opening to see which surfaces the
robot faces. In **Split**, the two images on the right show those surfaces in
color and axial depth. In this sample, 64 of 96 LiDAR rays returned a hit and
the nearest was 1.52 m away. That minimum spans the scan, so it can differ
from the depth at the center of the image.

The [gallery capture](images/readme/README.md#docked-editor-captures) uses
256 path-traced samples per pixel for the room. The demo below uses deferred
rasterization. Both display the simulator's RGB and depth in the dock.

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
Use **Range** to adjust the depth preview scale. **Use calibrated range** restores
the camera calibration limits.

**Pause view** holds the displayed sample while the simulator continues.
**Resume live** jumps to the latest sample. **Scene overlay** hides or restores
the robot pose and camera volume. The panel keeps the last complete sample
when updates stop and marks the feed as stale. If the editor temporarily cannot
read a new snapshot, **Feed issue** stays visible until the file becomes
readable. The panel then updates the camera images and telemetry together.

## Monitor independent live cameras

Launch with `--live-cameras FILE` to open **Camera player**. The panel works
with an ordinary scene and accepts up to eight explicitly configured feeds.
Each `robotId` and `cameraId` pair identifies a camera across reconnects and
address changes. The configuration is a local launch input. The editor keeps
it outside the review project and excludes endpoints from telemetry.

```json
{
  "version": 1,
  "feeds": [
    {
      "robotId": "inspection",
      "cameraId": "front",
      "source": "rtsp",
      "url": "rtsp://127.0.0.1:8554/front",
      "staleMs": 600,
      "openTimeoutMs": 5000,
      "readTimeoutMs": 2000,
      "retryMs": 500
    },
    {
      "robotId": "inspection",
      "cameraId": "wrist",
      "source": "ros2",
      "snapshot": "wrist.rgb",
      "opticalFrame": "camera_optical_frame",
      "staleMs": 600
    }
  ]
}
```

Save the options in `cameras.json`. Snapshot paths are relative to that file.
The RTSP feed requires `ENABLE_VIDEO_DECODER=ON`. Use H.264 with RTP
interleaved over RTSP/TCP at a numeric IPv4 or bracketed IPv6 address. Numeric
addresses allow bounded connection attempts without blocking in DNS. Each
endpoint supplies one H.264 video stream. For authenticated endpoints and
any URL containing secrets, replace `url` with `urlEnv` and set that named
environment variable to the full URL in the launch environment. The RTSP
worker reports sanitized errors without printing the address or credentials.
[FFmpeg RTSP transport](https://ffmpeg.org/ffmpeg-protocols.html#rtsp)

```powershell
& "$build/VulkanSceneRenderer.exe" --live-cameras cameras.json
& "$build/VulkanSceneRenderer.exe" --probe-live-cameras cameras.json 20 camera-health.jsonl
```

The probe writes one JSON row every 100 ms to a new file without opening a
graphics window. The editor and probe expose the decoded dimensions, stream
PTS and rational time base, host receive time, media generation, reconnects,
and the last sample's age. A disconnected camera retains its last image with
a stale label while other cameras keep updating.

The RTSP host timestamp comes from packet receipt where FFmpeg can associate
the packet with its decoded frame. Older backends can report decoder receipt.
When a sender report is available, the RTCP clock maps the RTP sample to Unix
time. This describes the sender's sample timing. Exposure timing may differ.
Before a report arrives, the acquisition field is unset.
ROS acquisition comes from the matched ROS header and stays in the ROS clock
domain. ROS telemetry also records adapter receipt and viewer snapshot read
time. ROS freshness follows the snapshot publication time so opening a
previously published file displays its existing age.

Each worker holds one latest preview. The **Unseen** count tracks previews
replaced before the viewer consumed them. A separate ROS source drop count
tracks adapter drops and skipped snapshot sequences. The receiver cannot
infer an equivalent source count from an ordinary RTSP stream. Preview sizes
are capped at 1280 × 720 while the panel reports the decoded dimensions.
Reconnections, stream PTS resets, resolution changes, and calibration changes
start a new media generation. A ROS clock reset also starts a new generation.
The probe counts backward steps in acquisition time. Steps in the RTCP sender
clock leave the stream's PTS timeline intact.

The renderer can read snapshots with both FFmpeg and ROS disabled. Run the
[optional ROS snapshot adapter](bim-ros2-bridge.md#view-a-ros-2-camera-in-the-renderer)
in a ROS environment on your workstation or simulator host and give both
processes access to the snapshot file.

Use these same configured feeds to [record and reopen a camera session](bim-twin-replay.md#record-a-camera-session).

## Play live and recorded cameras together

Open **View → Camera player** beside **Robot Sensors**. **Sources** adds
configured live cameras, local MP4 or Matroska recordings, and camera session
directories. When the workspace opens with cameras already configured, expand
**Sources** to add more. Each tile shows its preview above its controls. Use
**Columns** to change the grid and **Pin** to enlarge one tile. **Remove**
releases its preview and stops its decoder or live connection. Add the source
again to reopen it.

Capture telemetry reports `cameraPlayer.previewUpload.copies` and `rgbaBytes`
for submitted staging-to-image transfers in the current camera workspace.
When a frame stays unchanged, each in-flight preview slot uploads it once and
the following frames reuse its image.

Live tiles show frame age and connection status. **Hold** keeps one displayed
frame while the camera keeps receiving. **Return to live** shows the newest
frame. **Reconnect** starts a fresh connection. A stale tile keeps its last
frame and age while the other tiles and the viewport continue.

Recording tiles have play/pause, previous and next frame, playback speed, and
exact seek. Play resumes from the paused position or the last seek time at
the current speed.
Enter signed nanoseconds to seek. A local file selects the latest frame
at or before the requested time on its rounded nanosecond timeline. A request
before the first frame shows the first frame. The tile displays the original
request separately when it differs from the frame time. An independent archive
tile uses the media timeline of its playable segments. In a gap, **Previous
frame** and **Next frame** select the frames immediately before and after the
gap. **Follow session** uses the authored session clock and preserves gaps,
late starts, and unsynchronized tracks.
Turning it off converts the shared cursor to the tile's independent media
time. A gap that was compressed in the recording resumes at the next mapped
frame. An independent archive that finishes playing keeps the last image and
end time when you save and reopen the review project. Play restarts the track
from its first frame. Seeking directly to the end clears the preview until you
seek again or restart playback.
Use the shared **Session timeline** to scrub, play, or seek all following
archive tiles. A linked live tile keeps presenting its newest frame and
reports skew against the timeline when its robot/camera identity and ROS or
RTCP acquisition clock match a declared archive mapping. With a session
open, a live tile without a usable clock and a standalone video file show
**Unsynchronized**. [Session indexes and clock mappings](bim-twin-replay.md#record-a-camera-session)

Use Tab or Shift+Tab to reach playback controls and Enter to activate or
submit. Both launch options can be used together. The same sources can also
be added from the panel.

```powershell
& "$build/VulkanSceneRenderer.exe" --live-cameras cameras.json --camera-session out/site-session
```

Capture telemetry includes `cameraPlayer` with per-tile presentation counts,
rate, frame time, skew and lateness. `gpuBytes` accounts for the Vulkan
preview images and their staging buffers across in-flight slots.
`retainedRgbaBytes` tracks displayed or held preview pixels. Decoder working
memory is measured separately in the native regression. Previews fit within
1280 × 720 in decoded pixels. Camera tiles and positioned video panels use
the source display aspect and rotation when they fit the image.

<details>
<summary>Inspect a recording gap beside a live camera</summary>

![Camera player with three numbered test charts and a blank robot-a front tile marked Gap](images/robotics/camera-session-gap.png)

At 2.385 s on the session clock, **robot-a/front** has no covering frame.
Its tile is blank and reads **Gap**. **robot-a/rear** still has an image.
The live **robot-b/front** chart and the recorded **robot-b/survey** tile
are **Unsynchronized**. Their frame numbers cannot establish exposure
times relative to the session clock.

This capture comes from the [Windows camera workspace test](../tests/validation/camera_workspace_windows_runtime_regression.py)
at revision `1e51857f`. It uses local test patterns. To repeat it, use a
Visual Studio developer PowerShell with a Ninja Release build configured
with `ENABLE_VIDEO_DECODER=ON` and `ENABLE_VIDEO_ENCODER=ON`. Install the
Vulkan validation layer and Python's Pillow package. Put MediaMTX, FFmpeg
with `libx264`, and ffprobe on PATH.

```powershell
python -B tests/validation/camera_workspace_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/camera-player-proof `
    --mediamtx (Get-Command mediamtx.exe).Source --ffmpeg (Get-Command ffmpeg.exe).Source `
    --ffprobe (Get-Command ffprobe.exe).Source
```

In the generated `camera-workspace-*` directory, compare
`archive/editor/archive-gap.png` with `archive.healthInGap` and
`archive.unsynchronizedStatus` in `results.json`.

</details>

### Enable hardware video

Hardware media processing is optional and software remains the default. Build
with `ENABLE_VIDEO_DECODER` for playback or RTSP preview, and with
`ENABLE_VIDEO_ENCODER` for export or camera session transcoding. Set the two
preferences independently before launching the app. Each accepts `software`,
`auto`, `vulkan`, or `cuda`. `auto` tries Vulkan Video and NVIDIA hardware
through FFmpeg before falling back to software. Use the `*_DEVICE` variables
to select a backend device ordinal when more than one device is available.

```powershell
$env:CONTAINER_VIDEO_DECODE = 'vulkan'
$env:CONTAINER_VIDEO_DECODE_DEVICE = '0'
$env:CONTAINER_VIDEO_ENCODE = 'software'
& "$build/VulkanSceneRenderer.exe" --camera-session out/site-session
```

The Vulkan path checks the selected device's queue, profile, coded extent and
transfer format separately for decode and encode. It supports progressive
8-bit 4:2:0 H.264 and uses H.264 High for encoding. FFmpeg and the CUDA driver
negotiate the NVIDIA path with the actual stream or encoder profile. Unsupported
paths fall back independently before encoding begins. An encoding failure after
output starts leaves the unfinished stage unpublished.
ROS RGB snapshots already contain pixels, and packet-copy session recording
preserves the original compressed bytes. FFV1 encoding uses software.

The codec worker owns its FFmpeg device, frame pool and queues. Decode transfers
device pictures to host memory before the existing YCbCr-to-RGBA conversion.
The editor uploads that RGBA preview using its normal Vulkan staging and
frame-fence lifetime. Encoding converts host RGBA to BT.709 NV12 and uploads
to a bounded input pool. FFmpeg manages synchronization on its media queues.
No images or semaphores cross into the renderer's device. The decode budget is
32 outstanding frame references per stream and encoding uses up to 8 application
input surfaces per encoder. The codec also manages its own reference pictures
within the video profile. Codec reference and output memory sit outside the
preview-image telemetry. Closing or replacing a source releases its codec and
device after the worker finishes. Seeks and stream changes stay on the worker.
The camera recorder retains one successful Vulkan encode device per track
between ordinary checkpoints. Each segment opens a new codec and frame pool
and rechecks its video profile. When a capability query rules out a profile,
the recorder reuses that result for the same profile at later checkpoints and
releases the unsupported device. It keeps the adapter UUID and fallback
reason. A format change, discontinuity, failure, quota limit, or stop clears
the retained state. Transient errors opening a codec on a retained device
still trigger a fresh attempt.
For a live RTSP format change at an IDR, the decoder checks the new profile
before it submits that access unit to Vulkan. If the profile requires software,
it returns the delayed Vulkan frames and then decodes the retained IDR in
software. The worker releases the hardware codec and its frame pool and keeps
the Vulkan device for that camera. When a later IDR has a compatible profile,
the worker drains the software decoder and opens a new hardware codec on that
device. The RTSP connection stays open and the recorder receives each access
unit once. A hardware error releases the retained device and returns the
stream to software.
If the opening profile requires software, the worker can also keep an
opened Vulkan device that supports H.264 decode and try it at a later
compatible IDR. Automatic mode still tries CUDA during startup. A successful
CUDA decode releases the unused Vulkan device.

If hardware decode fails before the first live frame or the first frame after
an H.264 parameter-set change, the decoder can retry from a buffered IDR in
software. It holds up to 64 access units and 8 MiB of packet payload. Replay
retains the original timestamps and arrival times and does not send the
packets to the recorder again. If there is no complete retry buffer, software
decode resumes at the next IDR.

**Stream details** in Camera player and the local video player show the actual
backend, device and fallback reason. If local playback opens a Vulkan device
and falls back on the first frame, the hardware diagnostics retain that
adapter's UUID when available. Export receipts and encoded camera segment
receipts record the selected encoder. After setup, an encoder or output failure
records the selected encoder in `failedEncodeHardware` alongside the failure
detail. `encodeHardware` in the track status describes the most recently
committed segment.

Reencoded RTSP segment receipts record the source decoder in
`sourceDecodeSpans`. Each span starts at a committed
`firstFrameId` and applies until the next span or the end of the segment.
A stream can switch decoders within a single segment. The track status's
`sourceDecodeHardware` describes its most recently committed source frame.
Older receipts, packet-copy tracks, and ROS RGB tracks can be read without
source decoder metadata.

When sampling a saved session, `sourceDecodeHardware` identifies the decoder
that produced the recorded frame. With PNG output requested, the track you
decode also reports `playbackDecodeHardware` for the decoder that opened the
saved clip. For example, a clip recorded after an RTSP source falls back to
software can still use Vulkan Video for playback.
[Hardware video diagnostics](renderer-telemetry.md#hardware-video)

Run the four-track Windows comparison from a Visual Studio developer shell
with a Ninja Release build.
Point `$x264` to an FFmpeg executable with the `libx264` encoder for generating
the numbered fixtures. `$ffmpeg` and `$ffprobe` independently check the output.

```powershell
cmake --build $build --config Release --target VulkanSceneRenderer video_hardware_probe
python tests/validation/video_hardware_runtime_regression.py --build-dir $build `
  --output-dir out/video-hardware-comparison --x264 $x264 --ffmpeg $ffmpeg --ffprobe $ffprobe
```

Use `--backend cuda` for the NVIDIA backend or `--api-only` to run the codec
comparison without the editor. The report records frame IDs, PTS, color
differences, throughput, process memory, and latency for each selected backend.
For a recording that switches from 8-bit to 10-bit HEVC, use
`--cuda-coded-format-seek DEVICE_ORDINAL` with `--build-dir`, `--output-dir`,
`--ffmpeg`, and `--ffprobe`. Supply FFmpeg with `libx265`, or pass that
executable separately via `--x265`. The probe compares the software and CUDA
frames on both sides of the switch, including the last 8-bit frame after an
exact seek and the 10-bit frame returned next.

For Vulkan H.264, run the focused format-change check with the decoder device
ordinal from `vulkaninfo --summary`.

```powershell
python -B tests/validation/video_hardware_runtime_regression.py --build-dir $build `
  --output-dir out/video-hardware-format-changes --x264 $x264 --ffmpeg $ffmpeg --ffprobe $ffprobe `
  --vulkan-format-changes 0
```

Each fixture keeps one track and changes its coded parameters at a keyframe
after a segment with B-frames. The resolution switch must stay on Vulkan.
The 4:2:0 to 4:4:4 switch must start on Vulkan and fall back to software with
a format rejection reason. Delayed 4:2:0 frames can be recovered by software
when the decoder sees the new profile. The test checks every frame against
independent FFmpeg output, including frame IDs, exact presentation timestamps,
pixel format, dimensions and RGB patch colors. An exact seek across each
boundary checks both the selected frame and its successor.

Vulkan H.264 decode also checks the stream's advertised level against the
maximum for that device and profile. A level above the supported maximum uses
software decoding and reports the requested level, device limit, and adapter.
File playback preserves frame order through a level change. The live decoder
can return to Vulkan at a supported H.264 IDR on the same connection.
Use `--vulkan-file-levels DEVICE_ORDINAL` in the same file probe command to
compare clips at levels 4.0 and 6.0 on a device with a limit between them.
[Vulkan H.264 decode capabilities](https://docs.vulkan.org/refpages/latest/refpages/source/VkVideoDecodeH264CapabilitiesKHR.html)

A separate left-cropped H.264 clip verifies the opening decoder and every
frame against forced software decoding. When a Vulkan transfer cannot preserve
the crop, the clip must fall back while keeping the attempted adapter UUID.

On the RTX 2080 SUPER, all 24 frames in the 384 × 224 to 576 × 336 clip
used Vulkan. In the 4:4:4 clip, ten frames used Vulkan and the remaining
fourteen used software, including two delayed 4:2:0 frames. Both runs preserved
all timestamps and frame IDs.

Run the live counterpart with a MediaMTX executable and the FFmpeg tools above.
It publishes one TCP stream with a reordered 4:2:0 sequence followed by a
4:4:4 IDR. It compares every decoded frame around the change with software and
with an independent decode of the received stream. A second camera keeps
decoding through Vulkan while the first falls back.

```powershell
python -B tests/validation/rtsp_video_hardware_regression.py `
  --media-probe "$build/tests/video_hardware_probe.exe" --mediamtx $mediamtx `
  --ffmpeg $x264 --ffprobe $ffprobe --output out/rtsp-video-profile-switch `
  --renderer "$build/VulkanSceneRenderer.exe" --include-in-order
```

With `--renderer`, the test records the stream and checks that the stored
frame colors and timestamps match independent FFmpeg decoding. It verifies
that the delayed 4:2:0 frames retain Vulkan source provenance and that the
blue 4:4:4 IDR starts the software span in the same segment. Native sampling
opens recorded frames with software playback and checks both decoder records.
The default archive uses Vulkan H.264 MP4. Pass
`--record-encoding ffv1Matroska` to test source provenance with a software
encoder on a machine that has Vulkan decode but lacks Vulkan encode.

Run with `--profile-recovery` to test the full switch from 4:2:0 to 4:4:4 and
back to 4:2:0 on one connection. The test checks delayed frames at both
boundaries, the independent Vulkan camera, and the exact decoder spans in the
recorded session when `--renderer` is set.
Use `--level-recovery --vulkaninfo PATH` to check a level-only 4.0 → 6.0 → 4.0
sequence and confirm the recovery against the device's reported level limit.

Run with `--startup-profile-recovery` to start the RTSP publication in 4:4:4
and switch to 4:2:0. The test compares the timed frames in forced Vulkan,
Automatic and software modes and checks the independent CUDA selection.
Pass `--no-video-icd FILE` to include a Vulkan implementation without video
extensions in the same test.

The parameter-set replay checks a return from interlaced H.264 to an earlier
progressive SPS/PPS pair without repeating the headers. Its loopback fixture
keeps the incoming access units fixed so the probe can compare tapped bytes,
timestamps, and decoded pictures across Vulkan and software.

```powershell
python -B tests/validation/rtsp_h264_parameter_set_recovery_runtime_regression.py `
  --media-probe "$build/tests/video_hardware_probe.exe" `
  --ffmpeg $x264 --ffprobe $ffprobe --output out/rtsp-video-parameter-sets
```

To test a pixel aspect change at fixed coded dimensions, replace
`--include-in-order` with `--aspect-ratio vulkan`.
With `--renderer`, the test also checks the recording segment boundary and
the aspect and timestamps on both sides. Use `--aspect-ratio software` for
the software path and add `--record-encoding ffv1Matroska --ffv1-near-square`
to test exact near-square aspect ratios in the camera archive.

For the four-feed recording comparison, use MediaMTX and the same FFmpeg tools.
The test reencodes the same four H.264 inputs under software and Vulkan Video,
checks archived frames while recording continues, and reports recorder CPU,
memory, throughput, and playback latency.

```powershell
python -B tests/validation/camera_session_video_hardware_regression.py `
  --renderer "$build/VulkanSceneRenderer.exe" --mediamtx $mediamtx `
  --ffmpeg $x264 --ffprobe $ffprobe --output out/rtsp-recording-comparison
```

Run again with `--verify-checkpoint-device-reuse` and a fresh output directory
to count device creation in the recorder's Vulkan loader trace. Compare
performance using the uninstrumented run.
Use `--verify-fallback-checkpoint-device-reuse` on a device whose Vulkan H.264
encoder rejects 128 × 96 to verify one capability probe across the recording's
software checkpoints.

Pass `--no-video-icd FILE` with a driver manifest that exposes no Vulkan
Video extensions to add the fallback check to a hardware comparison. To run
the fallback check on its own, build `video_hardware_probe` and use:

```powershell
cmake --build $build --config Release --target video_hardware_probe
python -B tests/validation/video_hardware_runtime_regression.py --build-dir $build `
  --output-dir out/video-without-extensions --x264 $x264 --ffmpeg $ffmpeg --ffprobe $ffprobe `
  --no-video-only --no-video-icd $icd
```

Set `$icd` to the driver manifest path and keep `vulkaninfo` on PATH. The
standalone check compares four concurrent H.264 tracks under software and
forced Vulkan policies. It verifies the missing video extension in both
fallback diagnostics and independently checks the exported video. SwiftShader
can supply the Vulkan device for this check.

#### Verify Vulkan encoder teardown

For Vulkan H.264 encoding, build against FFmpeg 9.1 or a shared SDK that
includes the queued image-view cleanup.
Set `CONTAINER_FFMPEG_ROOT` to that SDK when configuring the Release build so
the headers, import libraries, and runtime are selected together. For Windows,
the qualification SDK is `ffmpeg-n9.1-10-g918444b930-win64-lgpl-shared-9.1.zip`
from the pinned release below. It provides Vulkan H.264 and OpenH264. Its
published SHA-256 is `a10520afb9358a049ced472f598f4bbefbdf57ae38e0c49e6474518375e264cd`.
[FFmpeg 9.1 release](https://ffmpeg.org/download.html#release_9.1) ·
[Upstream cleanup](https://github.com/FFmpeg/FFmpeg/commit/ddfa842088cd86bd48bc4533f10a4b5badcbd02d) ·
[Windows SDK and checksums](https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/tag/autobuild-2026-12-04-12-45) ·
[FFmpeg source revision](https://github.com/FFmpeg/FFmpeg/tree/918444b930d1a89176b21e131d013d26c53748c9) ·
[Package the matching runtime and sources](build-and-test.md#package-optional-ffmpeg-video-support)

When an export is cancelled, the renderer drains pending Vulkan encoder
packets and discards them. Retrieving the packets releases FFmpeg's queued
bitstream buffers before the device closes.

Use the directory containing the Khronos validation manifest as `$layer`.
Point `$vkLoader` to the Vulkan loader that the build stages beside the renderer.

```powershell
python -B tests/validation/video_export_runtime_regression.py `
  --renderer "$build/VulkanSceneRenderer.exe" --ffmpeg $ffmpeg --ffprobe $ffprobe `
  --output out/vulkan-encode-teardown --validation-layer-dir $layer --vulkan-teardown-validation

python -B tests/validation/camera_session_video_hardware_regression.py `
  --renderer "$build/VulkanSceneRenderer.exe" --mediamtx $mediamtx `
  --ffmpeg $x264 --ffprobe $ffprobe --output out/vulkan-encode-checkpoints `
  --strict-vulkan-checkpoints --validation-layer-dir $layer --vulkan-loader $vkLoader
```

The export check independently decodes three completed H.264 exports and
cancels a fourth while the Vulkan encoder is active, verifying that neither
the movie nor its receipt is published. The recorder check decodes the published
segments and checks that one Vulkan encode device per track serves successive
checkpoints after the first RTP timestamp. Both checks require Vulkan encoding
and reject validation errors, including errors during device shutdown.

#### Four-track Windows results

The Release test on an RTX 2080 SUPER used four progressive 8-bit 4:2:0
H.264 clips, each 120 frames at 768 × 448. The media API ran four concurrent
decode-and-encode jobs. Camera Player presented four tiles while four MP4
exports ran in separate processes.

| Measurement | Software | Vulkan Video |
| --- | ---: | ---: |
| Media API total throughput | 1,322 frames/s | 182 frames/s |
| Media API CPU time and peak working set | 1.56 s, 74 MiB | 3.66 s, 743 MiB |
| Open decoder to first frame, per track | 7–8 ms | 749–753 ms |
| Mean work per remaining frame, per track | 2.8–3.0 ms | 10.0–10.9 ms |
| Camera Player open to first presentation | 526–599 ms | 668–962 ms |
| Camera Player exact seek after open | 605–676 ms | 601–603 ms |
| Camera Player presentations across four tiles | 52.8 frames/s | 65.6 frames/s |
| Camera Player CPU time per wall second and peak working set | 0.37 s/s, 652 MiB | 0.60 s/s, 770 MiB |
| MP4 export throughput per job | 160–167 frames/s | 62.5–63.5 frames/s |
| MP4 export CPU time and peak working set, per job | 0.64–0.73 s, 28 MiB | 1.13–1.25 s, 124 MiB |

Remaining-frame work includes opening and flushing the encoder. Camera
Player timings include editor actions and polling. Frame IDs and exact
PTS matched. The largest media API color-patch difference was 2 levels
per RGB channel. The independently decoded MP4 exports matched at all
checked color patches. Software completed these short transcodes faster
and used less CPU time and memory. Vulkan Video presented more tile frames
per second during its longer concurrent export interval. The Vulkan path
includes device setup, decoded-frame download and preview upload.

#### Decode-only device checks

The RTX comparison exercised Vulkan decode with software export selected
and with an unavailable Vulkan encode device. A separate physical
decode-only adapter remains to be verified. The dedicated test uses the
same physical adapter ordinal for both Vulkan requests and requires
hardware H.264 decode. It compares the adapter UUID in FFmpeg's decode and
encode diagnostics with the VulkanInfo inventory. The inventory must confirm
H.264 decode support and the absence of a required H.264 encode extension or
a compatible physical encode queue. The encoder must then report the matching
reason for falling back to software. A second run decodes and encodes the
same four inputs in software. The test independently decodes both sets of
exports and checks frame IDs, exact presentation times, and RGB color patches.
Each export must match the chart palette within 24 levels per RGB channel.
The paired exports must agree within 28 levels per channel. The report keeps
the measured deltas, sampled patches, and both runs' timing and memory.
Build `video_hardware_probe` from the developer shell and choose the physical
adapter ordinal shown by `vulkaninfo --summary`.

```powershell
python tests/validation/video_hardware_runtime_regression.py --build-dir $build `
  --output-dir out/video-hardware-physical-decode-only --x264 $x264 --ffmpeg $ffmpeg --ffprobe $ffprobe `
  --physical-decode-only $decodeOnlyOrdinal
```

Use `--physical-decode-only-icd FILE` to select an installed ICD manifest
and `--vulkaninfo PATH` to select a different VulkanInfo executable. Run
the physical test with the adapter's unmodified capability reporting.

The separate Profiles-layer simulation exercises real hardware decode
with encode extensions hidden on that same adapter. Some Profiles versions
mask adapter UUIDs too. The simulation verifies the unmasked UUID and checks
the masked UUID when available. It requires a unique adapter name when the
masked UUID is zero. Each Vulkan track runs in its own process in this
simulation. The unmasked and masked exports both undergo the independent
comparison against the software reference. The four-track comparison above
measures concurrent throughput. Point the test at the Khronos Profiles layer
directory.
Optionally select an adapter with `--simulated-decode-only-device DEVICE_ORDINAL`
(default `0`).

```powershell
$profilesLayers = Join-Path $env:VULKAN_SDK 'Bin'
python tests/validation/video_hardware_runtime_regression.py --build-dir $build `
  --output-dir out/video-hardware-simulated-decode-only --x264 $x264 --ffmpeg $ffmpeg --ffprobe $ffprobe `
  --simulated-decode-only-layer-dir $profilesLayers
```

[Khronos Profiles Layer](https://github.com/KhronosGroup/Vulkan-Profiles/blob/main/layer/TUTORIAL.md)

### Save camera layouts and place recorded video

Use **File → Save Project As…** to store the **Camera player** columns, pinned
tile, tile order and identities, shared session clock, and independent
playback positions in a `.vsrproject`. **File → Open Project…** restores the
layout and opens recordings paused at their saved positions. Save records the
current playback time for playing and paused recordings, including positioned
video panels. On reopen, the preview shows the covering frame or stays blank if
the saved position is in a gap. Live tiles store their robot and camera IDs.
Connection settings and credentials stay outside the project. Start the renderer
with your local `--live-cameras FILE` configuration to reconnect them. A tile
whose profile is missing keeps its identity and shows **Disconnected**.

Once a recording tile is displaying a frame, choose **Place in scene**.
A tile following the session starts its panel at the shared cursor when the
displayed frame covers that time. During buffering the panel starts at the
displayed frame. The panel starts centered in the visible viewport and fits
between the docks while keeping the recording's display aspect ratio. In
**View → Authored objects**, adjust its size and placement or use
**Occurrence attachment** to bind it to a selected model occurrence.
Use **Recorded video** to play, pause, or seek the panel independently of
its Camera player tile.

Move the project together with its video files and complete session
directories. Keep the session manifest, committed media, and receipts at
their recorded relative paths. If a location changes, choose **Relink media**
on its tile, browse to the matching video file or session directory, and choose
**Relink matching media**. The project verifies the saved content hashes and
updates the shared asset reference. Choose **Save Project** to keep the new
location. For a positioned panel, you can also use **Relink shared asset**
in **Authored objects**, inspect the replacement, and choose
**Relink matching asset**.

You can review committed portions of an active session in Camera player.
Finish recording and reopen the finalized session before saving it in a
portable project.

The Camera player dock is operator UI. A positioned video panel is an editor
review overlay. Both can appear in screenshots that include the editor UI.
Calibrated RGB, depth, and label outputs exclude both.
[Review overlays and calibrated capture](sensor-camera-datasets.md#review-overlays-and-dataset-geometry)
