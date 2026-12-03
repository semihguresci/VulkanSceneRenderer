# Renderer Diagnostics

Renderer telemetry captures per-frame CPU timing, GPU pass timing, render graph
state, synchronization state, workload size, culling counters, and resource
capacity. It is intended for live debugging first, with enough structure to be
useful in automated smoke runs.

## Runtime view

Open **View → Renderer Diagnostics** or press **Ctrl+Shift+D**. Open
**Actions** to choose **Float panel**, **Dock panel**, or **Expand panel**.
**Restore panel** returns an expanded panel to its previous dock or floating
size and position. These commands also appear in **View** and keep the
current section, filters, and selected pass. Floating panels fit inside the
editor after a resize or display scale change. In a narrow dock, use the
section picker beside **Actions** to switch sections.

**Overview** shows which renderer and viewport display are active. Use
**Inspect viewport** to choose a debug view, or **Return to Lit** or
**Return to Beauty** when a debug view is active. **Frame performance** shows
CPU frame time, CPU p95, graphics span from the latest completed GPU frame
with timing, and active and skipped pass counts. **Inspect timing** opens the
full timing history. **Attention** links to recent warnings and errors,
blocked passes, and workload warnings. You can also resume a frozen culling
camera here. Wide panels place frame performance and CPU history beside the
viewport and attention controls. Narrow panels place viewport and attention
first so you can reach their controls before scrolling to frame history.

Use **Actions** in any section to copy frame or window details to the clipboard,
or save a local text report.
**Save diagnostics report…** captures the frame when you open the dialog.
**Save as…** opens the system file picker and proposes `renderer-diagnostics.txt`.
The report includes window dimensions, display scale, Vulkan presentation,
device and build details, timing coverage, and pass states. You can also include
up to 40 recent warnings and errors from the current run. Review these messages for local file paths
before sharing the report.

- **Viewport** lists debug views supported by the active rendering technique.
  Use **Return to Lit** or **Return to Beauty** to restore the regular viewport.
  Inspect camera culling and the active technique here.
- **Window** compares the live framebuffer with the last submitted Vulkan
  back buffer. Its summary shows window mode and visibility, client and buffer
  sizes, window and editor scales, the active display and refresh rate, and
  the Vulkan present mode. It wraps into fewer columns in a narrow dock. Open
  **Monitor details** for display resolution, work area, and native window DPI
  on Windows. Open **Vulkan presentation** for swapchain generation, surface
  format, color space, and image count, or **Device and session** for the GPU,
  driver, build revision, and validation status. **View changes** takes you from
  the latest event to **Recent changes**. It keeps up to 12 observed changes to
  the swapchain, window mode or visibility, display, or DPI. Rebuilds from a
  continuous resize can share an entry. Use **Back to summary** to return to the
  top.
  **Copy window details** includes these sections and their history even when
  their headers are closed.
- **Timing** shows frame history, CPU phases, GPU timing availability, profiler
  status, swapchain and synchronization details, culling, workload and GPU
  hardware sensors. It shows the latest retired graphics frame with its GPU
  timestamp span, measured pass sum, and result latency when available. The CPU
  snapshot shows how many graphics submissions were pending at submit. Use
  **Pause timing** to hold the current frame data and
  history for inspection while rendering continues. **Resume live** returns to
  the latest data. Hardware sensors, logs and frame reports continue to use
  current data.
- **Passes** searches pass names and dependency messages and filters by effective
  state. Select a row to see its full name, execution reason, CPU record time,
  and any GPU result. Details appear beside the list in a wide panel, below it
  in a tall, narrow panel, and in a popup in a short panel. **Options** contains
  filter reset and bulk enable or disable controls. When the status filter
  moves into **Options**, it keeps its current value. A blocked pass keeps its
  requested setting and can resume when its required pass becomes active again.
  Protected passes stay enabled.
- **Asset streaming** shows memory and staging peaks, geometry LOD, texture
  residency, and pending copies. It also controls the viewport markers.
  [Derived asset cache and streaming diagnostics](derived-asset-cache.md)
- **Logs** retains recent Renderer and Vulkan messages in memory, including
  validation warnings and errors when validation is enabled. Search by source or
  message, filter by severity and source, and group consecutive identical messages.
  A wide floating or docked panel shows UTC time and source in the list and
  opens the full message in a separately scrollable pane. In a narrow panel,
  open **Filters** to change the visible messages. In a
  short dock, **Options** also contains follow, jump and copy controls so the
  list has more room. Select a row for the full message and timestamps. Short
  docks open the message in a popup. Scrolling or selecting an entry pauses
  **Follow latest**. **Jump to latest** takes you to the most recent match.
  **Copy filtered** keeps each matching occurrence. The history holds up to 384
  messages from the current run.

## Hardware video

`cameraPlayer.tiles[].decodeHardware` describes the backend that produced the
visible frame. `liveCameras[].decodeHardware` reports the latest decoded RTSP
frame. Each record includes `backend`, `device`, `reason`, and `surfaceLimit`.
`vulkanDeviceUuid` identifies the Vulkan adapter opened by FFmpeg when the
driver supplies its UUID. It can be present in a fallback result after a
successful device open. Use `backend` to identify the codec that ran.
The fields can be absent or null until a codec has delivered a frame. An RGB
snapshot has no decode step. `gpuBytes` in Camera player covers Vulkan preview
uploads and images, so it excludes FFmpeg decoder working memory.

Video export receipts and encoded camera segment receipts include
`encodeHardware`. An H.264 segment copied from the original packet stream has
no encoder. Compare the selected backend in each receipt before attributing
timing or memory measurements to a hardware device.
[Configure decode and encode](bim-live-robot-sensors.md#enable-hardware-video)

## Code Ownership

Telemetry is split across focused components:

- `RendererTelemetry` stores frame snapshots, history, summary statistics, pass
  timing, culling data, resource data, and profiler status.
- `RenderPassGpuProfiler` owns Vulkan query pools for pass-level GPU timing.
- `FrameRecorder` wraps active render graph passes with CPU timing hooks and GPU
  query begin/end hooks.
- `RendererFrontend` records frame-level CPU phases, collects previous-frame GPU
  results after the relevant fence wait, and publishes telemetry to the GUI.
- `GuiManager` renders the live telemetry window.

Native Forward and Deferred raster retire the current CPU frame slot before
acquire and the acquired image before reusing its writable resources. Forced
serialization, reference path tracing, vendor upscaling, and hardware performance
queries use the all-frame fence policy. Telemetry reports the policy and the
observed pending graphics frame count separately.

## GPU Timing Backends

`RenderPassGpuProfiler` tries backends in this order:

1. `VK_KHR_performance_query`
2. Vulkan timestamp queries
3. No pass-level GPU timing

The performance query backend is used only when all of these are true:

- The physical device exposes `VK_KHR_performance_query`.
- `performanceCounterQueryPools` is supported and enabled.
- Required extension entry points are available.
- The graphics queue family exposes performance counters.
- A nanosecond counter is present.
- The selected counter requires exactly one counter pass.
- The profiling lock can be acquired.
- The performance query pool can be created.

If any requirement fails, the profiler falls back to timestamp queries when the
graphics queue family has valid timestamp bits and a timestamp query pool can be
created.

The selected backend and fallback reason are visible in the telemetry window and
logged at startup, for example:

```text
GPU pass profiler: using timestamp queries; performance queries unavailable: device does not expose VK_KHR_performance_query
```

Performance query readback uses `vkGetQueryPoolResults` without availability,
wait, partial, or 64-bit result flags, because those flags are not valid for
`VK_QUERY_TYPE_PERFORMANCE_QUERY_KHR`. Timestamp readback uses 64-bit results
with availability flags.

## Data Latency

GPU pass timings are collected after the fence for the recorded submission
signals. The GUI reports the collection latency in frames. With serialized
graphics this normally takes one frame. The overlapping policy can collect
later, depending on completion and slot reuse.

The selected-pass details distinguish between missing GPU data and a valid
zero-duration query result.

## Validation

Build and run focused checks:

```powershell
cmake --build out/build/windows-release --target VulkanSceneRenderer renderer_telemetry_tests render_graph_tests --config Release
ctest --test-dir out/build/windows-release --output-on-failure -R 'renderer_telemetry_tests|render_graph_tests|rendering_convention_tests'
```

Run a bounded hidden smoke test that exercises Vulkan startup, frame submission,
query backend selection, screenshot readback, and shutdown:

```powershell
.\out\build\windows-release\VulkanSceneRenderer.exe `
  --hidden --no-ui `
  --model models\basic_triangle.gltf `
  --width 320 --height 240 `
  --warmup-frames 2 --capture-frame 3 `
  --screenshot out\build\windows-release\telemetry_smoke.png
```

On hardware that does not expose `VK_KHR_performance_query`, this command should
still complete through the timestamp-query fallback.

## Adding New Metrics

Prefer adding metrics at the owner of the data:

- Frame lifecycle CPU timing belongs in `RendererFrontend::drawFrame`.
- Pass CPU and GPU timing belongs in `FrameRecorder` hooks or
  `RenderPassGpuProfiler`.
- Render graph status belongs in `RenderGraph` and is copied into
  `RendererTelemetry::setRenderGraph`.
- Resource capacities should be sampled in `RendererFrontend` after the resource
  owner has been updated for the frame.
- GPU readback counters should be staged by the resource owner and collected
  only after the frame fence that protects the readback has completed.

Keep the telemetry snapshot plain-data oriented. GUI labels and table layout
belong in `GuiManager`, not in the telemetry storage type.

## Current Limits

- `VK_KHR_performance_query` is hardware and driver dependent. Unsupported
  devices use timestamp queries automatically.
- Multi-pass performance counters are intentionally skipped for now; supporting
  them requires multiple submissions per frame with
  `VkPerformanceQuerySubmitInfoKHR::counterPassIndex`.
- The profiler selects the first nanosecond performance counter. More detailed
  vendor counters can be added later as named metrics.
- Wall-clock CPU frame time includes waits and presentation. Use the individual
  phases to compare CPU processing and synchronization costs.
