# DDGI device validation matrix

Run the matrix on a desktop Vulkan 1.4 device with a Release renderer and its
staged shaders. Build with tests enabled and build the CTest targets for DDGI,
ray-scene, and the raster lighting recorders in the same build directory. The
runner reports missing registrations or missing test binaries as failures.
Use Python 3.10 or newer with NumPy and Pillow, CTest, and a Vulkan SDK with
`vulkaninfo`, `spirv-val`, and Khronos validation.
Native correctness on devices with active DDGI also uses OpenCV with OpenEXR
support to read the queue lifecycle captures. The CPU and Release timing
modes can run without OpenCV.

On Developer PowerShell, for a Ninja Release build, run this from the
repository root.

```powershell
python -B tests/visual-regression/ddgi/run_device_matrix.py `
    --build-dir out/build/windows-release `
    --validation-layer "$env:VULKAN_SDK/Bin/VkLayer_khronos_validation.json" `
    --select-device 0 --output out/ddgi-device-matrix/adapter-0
```

On Linux, pass the installed validation layer manifest, for example
`/usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json`. Override
`--exe` for a staged runtime and `--vulkaninfo`, `--spirv-val`, or `--ctest`
when the preferred SDK or build tool is outside `PATH`. Use a new output
directory for each run.

`--select-device` accepts a `vulkaninfo` index, full UUID, or exact device name.
The matrix resolves it to a physical-device UUID and passes it through
`CONTAINER_VULKAN_DEVICE_UUID` to the renderer and GPU contract executables.
The renderer records the selected UUID in capture telemetry. GPU contract logs
must also identify that UUID for the matrix to count their results on a system
with multiple adapters. Use the full UUID or index when devices share a name.

`--device` still checks the adapter selected by the renderer's normal policy
against an expected index, UUID, or exact name. Without a UUID pin, the matrix
leaves GPU contract coverage untested if several adapters are visible. Use the
Vulkan loader's driver selection environment to restrict which ICDs are visible.
[Vulkan driver discovery and selection](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderDriverInterface.md)

## Coverage

| Phase | Evidence |
| --- | --- |
| CPU contracts | Registered CTest commands for probe placement, scheduling, scene transitions, ray scene, debug controls, captures, and both raster paths. |
| SPIR-V | CTest contract validation plus validation of the staged DDGI update, trace, and debug shaders for Vulkan 1.4. |
| GPU contracts | Production update, lookup, transport, material, and ray-visibility suites, including switching between fixed and adaptive ray surface budgets. The report preserves each GoogleTest result and skip reason. |
| Native correctness | Khronos synchronization validation for Forward and Deferred raster. Cases check native DDGI availability and forced no-ray-query fallback in both techniques, plus surface-budget rejection, TAA, probe overlays, async and serialized queue routes, resize, model reload, and thin and thick glass policies. |
| Release timing | Both raster techniques with GI off, paused, and low, default, and full-volume update budgets. The default uses 120 warmup frames, six settling frames, 90 measured frames, and three independent launches per mode. |

`--mode correctness` runs the contracts and validated images. `--mode timing`
runs the repeated Release sweep separately. `--mode cpu` runs CPU and shader
checks without opening a Vulkan device. Ordinary CPU CI still runs the existing
DDGI Python contracts without launching the matrix or requiring a GPU.

For a shorter smoke run, use `--warmup 48 --samples 4 --repeats 1 --width 240
--height 180`. The output records that workload separately from the default
repeated measurements. Capture readback affects GPU duty cycle, so the timing
report describes the measured render passes and allocations for that workload.

## Read the evidence

Start with `matrix.json`. It records the build, staged shader and model hashes,
arguments, relevant device environment, validation layer, per-phase outcomes,
and capture adapter matches. Model hashes include local buffers and images
referenced by glTF and GLB files. Native correctness records its built-in
Cornell scene even when startup and timing use a custom `--scene`. The matrix
checks the recorded inputs again before reporting a pass, including in CPU-only
mode. Keep the other files alongside it.

- `vulkaninfo.txt` retains the raw device report. `vulkan-inventory.json`
  indexes versions, feature flags, formats, sampler and descriptor limits,
  and queue families. Review its warnings when a tool omits a capability.
- `cpu/`, `contract-spirv/`, `production-spirv/`, and `gpu/` preserve commands'
  output and fresh GoogleTest XML where applicable. GPU contract receipts
  include the build-tree shader hashes even when the renderer runs from a
  separate stage.
- `correctness/` retains renderer logs, captures, telemetry, actual queue
  routes, and the reasons for unsupported paths. Capability fallback requires
  a raster capture with a device-specific reason and zero DDGI work. The
  `--no-ray-query` case reports that ray queries were disabled by configuration.
  Descriptor failures name the Vulkan limit and show its reported and required
  values. The raster read layouts require 4,143 resources per fragment stage.
  For async DDGI, an availability frame with an empty probe batch qualifies
  when it records a prior publication and exactly one update in flight.
  The fallback uses a flat sky, and every sampled runtime PNG must show spatial contrast
  within a color channel.
- Validated launches use private Khronos layer settings and discard inherited
  validation overrides. The startup, GPU contract, and native correctness
  checks require the layer to report synchronization validation as enabled.
- `correctness/thin-glass/` retains matched captures with indirect intensity
  on and off for both raster techniques. The open control and a single pane
  measure transmission. The disabled pane, an opaque wall behind the pane,
  the nine-sheet traversal limit, and thick glass measure blocked light.
- `timing/performance-results.json` contains raw samples and launch settings.
  `timing/timing-summary.json` records medians, percentiles, memory totals,
  and paired lighting comparisons. Each timing capture must match the pass sum
  of a retired GPU submission. Timing serials must advance within each launch,
  and the result latency must fit within the settling interval. Timing captures
  require validation off and reject loader logs that show Khronos validation
  was inserted.

The startup probe, native runtime sequences, and timing sweep decode each PNG
and check its capture sidecar against the telemetry before accepting the
sample. The matrix retains the paths and SHA-256 hashes of both files.

A test with skipped cases carries those cases and their reasons. Mixed coverage
is marked `partial`. If native DDGI is unavailable, Forward and Deferred must
each produce a valid fallback capture. Successful fallback checks still leave
the native correctness phase `partial` because active DDGI cases were skipped.
If the adaptive surface budget hits its device ceiling or heap headroom, the
availability record keeps `supported` true and reports `active` false. The
matrix checks the affected engine against a flat sky and reports which paired
active DDGI cases were skipped. It records when DDGI recovers in that replay.
A timing-only run exits with status 2 when the startup capture shows a valid
DDGI fallback. The timing report includes the reason from that capture.
Missing artifacts, wrong adapters, wrong validation modes, and execution errors
fail the selected phase. A device absent from the run has no result. Published
renderer validation on the RTX 2080 SUPER does not establish results for AMD,
Intel, or newer NVIDIA devices. [Cross-device tracking issue](https://github.com/semihguresci/VulkanSceneRenderer/issues/80)

### Checking the probe overlay result

Open `correctness/correctness-results.json` and look for `probeOverlays`.
The [native Cornell pair](ddgi-probe-foundation.md#reading-the-irradiance-probes)
shows the two Deferred raster inputs to this check. Both have active GI.
The matrix switches the overlay from off to irradiance and counts pixels
where any 8-bit RGB channel changes by more than 8.

| Native run at 400 × 360 | Changed pixels |
| --- | ---: |
| Deferred raster | 29,170 |
| Forward raster | 29,172 |

These counts come from the RTX 2080 SUPER correctness run at revision
`a553bf63`. The matrix requires more than 20 changed pixels in each pair.
That check detects an absent overlay. It cannot establish irradiance accuracy
or a performance improvement. A skipped pair on an unsupported adapter has
no measured count.

## Simulated descriptor boundary

On a DDGI-capable device, use the Khronos Profiles layer to limit
`maxPerStageResources` to 4,142 and then 4,143. The paired run verifies raster
fallback and active DDGI in both raster techniques under synchronization
validation. It records the limits reported by `vulkaninfo`, renderer logs,
captures, and telemetry. This is separate from the native device matrix.

```powershell
python -B tests/validation/ddgi_descriptor_runtime_regression.py `
    --renderer out/build/windows-release/VulkanSceneRenderer.exe `
    --revision (git rev-parse HEAD) --output out/ddgi-descriptor-boundary `
    --validation-layer "$env:VULKAN_SDK/Bin" --profiles-layer "$env:VULKAN_SDK/Bin"
```

Add `--verify-auto-queue` to check automatic queue selection in the same run.
It records the GPU's physical queue families and timeline support. At the lower
limit, the fallback must leave the DDGI async route inactive. At the required
limit, DDGI must publish probe updates using the route supported by that device.
A capture with no new work can qualify when a previous async batch is published
and exactly one more update is in flight.

Use `--verify-forward-reflections` for the Forward screen-reflection boundary.
It checks the limit and the value immediately below it for the DDGI read
layout (4,147) and the base raster layout (4,142). It also checks that
Deferred reflections and DDGI stay active at 4,146.
