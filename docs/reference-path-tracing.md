# Progressive reference path tracing (#47)

The progressive Vulkan reference backend is available in the application
viewport through the Rendering Engine selector. It supports the material/light
subset documented below and reports unsupported paths separately from raw
radiance. Sample counts, a standard-error view, deterministic raw EXR checkpoints
and optional display denoising are implemented. The
[reference calibration workflow](reference-calibration.md) compares independent
sample series with matched forward and deferred raster captures.

## Application use and presentation

Choose **Rendering Engine → Path tracing** in Scene Controls. Vulkan inline ray
queries, acceleration structures, device addresses and bindless descriptors must
be enabled. This compute implementation requires neither a ray-tracing pipeline
nor floating-point image atomics. Unavailable ray queries select deferred raster;
resource-allocation failure also selects the complete deferred graph with a reason.

**Adaptive ray surface budget** in **Scene Controls** admits new ray metadata
uploads against available Vulkan memory. When the driver exposes live heap
budgets, the renderer checks the heap for each new metadata buffer and reserves
half its remaining space for other allocations. Already-admitted geometry stays
active while its draw and transform data are unchanged. The adaptive ceiling is
one eighth of the GPU's largest device-local heap, up to 2 GiB.

On devices without live budgets, automatic mode uses the GPU-sized startup
cap. To select a fixed cap, edit **Ray surface budget (MiB)** and press Enter,
or launch with `--ddgi-surface-memory-mb`. Presets retain the chosen mode.
Presets saved before adaptive mode use their fixed cap.
Both reference engines and DDGI share this setting. Each buffer still has to
fit the device's storage-buffer limit. [Belval district example](belval-district-map.md)

For deterministic captures, use `--render-technique path-tracing --path-spp 4
--path-samples 512 --path-bounces 8 --path-seed 1`. Samples per frame are bounded
to 1–64, the sample limit to 1–16,777,216, and bounce levels to 1–32. The defaults
are 1, 65,536, 8 and seed 1. Capture sequences can switch to `path-tracing`.

### Checking the camera and indirect light

![Front view of the one-block Cornell room with the red wall at left, green wall at right and a rectangular ceiling light](images/lighting/cornell-front-1024.png)

*Native 1024 × 1024 beauty capture of `models/validation/cornell_box_local_light.gltf`
on a GeForce RTX 2080 SUPER. The Release build reported `e8c8a023` and the
inline ray-query backend. No display denoiser was active.*

The camera looks down −Z from `(0, 1, 2.65)` with +Y up. The indexed vertices
put the **red wall at X = −1** on the left and the **green wall at X = +1**
on the right. The ceiling light and the block resting on the floor give a
second check on image orientation. Look at the neutral ceiling beside the
light for reflected red and green light. The room has one rectangle light,
with the environment and directional light turned off.

To reproduce the framing, run this from the repository root in PowerShell.

```powershell
& ./out/build/windows-release/VulkanSceneRenderer.exe `
  --model models/validation/cornell_box_local_light.gltf --import-scale 1 `
  --width 1024 --height 1024 --hidden --no-ui --msaa 1 --no-taa --no-bloom `
  --camera-position 0 1 2.65 --camera-target 0 1 0 --camera-fov 64 `
  --directional-intensity 0 --environment-intensity 0 --bounce-intensity 0 --no-ddgi `
  --render-technique path-tracing --path-bounces 5 --path-seed 17 --path-spp 8 `
  --path-samples 1024 --path-oidn off --path-firefly-clamp 0 --exposure 0.25 --tone-map aces `
  --capture-frame 128 --screenshot cornell-front.png
```

Open `cornell-front.png.capture.json` and check `referencePath`. This run
reached 1,024 attempts per pixel with zero rejected and unsupported samples.
The PNG shows the tone-mapped result. Use the [calibration workflow](reference-calibration.md)
to measure error in linear light with the separate two-block fixture.

### Native Vulkan ray-tracing pipeline

Choose **Vulkan ray tracing** in **Rendering Engine** or start the app with
`--render-technique ray-tracing` to use the native Vulkan pipeline. The mode
requires `VK_KHR_ray_tracing_pipeline`, acceleration structures, buffer device
addresses, and bindless material descriptors. The ray-generation, any-hit,
closest-hit, and miss shaders use the same scene and progressive light
transport as the inline ray-query backend. `--no-ray-query` can disable inline
queries while the native pipeline remains available.
[Vulkan ray-tracing pipeline specification](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_ray_tracing_pipeline.html)

The first pipeline compile can take a few minutes, depending on the Vulkan
driver. When selected in the viewport, the current engine stays active during
compilation, and **Cancel switch** keeps it selected. A successful compile is
reused during that session while the shader generation and layouts match.
Command-line startup and scripted captures wait for the pipeline before
rendering their first native frame. Closing the window may leave the process
running until the driver finishes compiling.

Sample controls, raw EXR capture, viewport diagnostics, and BIM floor plans
work in both modes. A capture reports the active backend in
`referencePath.backend`. Optional spatial denoising uses inline queries to
replay guides, and DLSS Ray Reconstruction is available in **Path tracing**.

`--path-target-ms 8` enables adaptive batching against the previous completed
reference Lighting pass on the GPU. The budget accepts 0.1–1000 milliseconds.
`--path-spp` supplies the first batch after an accumulation reset and the
fallback when a GPU timing is unavailable. Each adjustment stays in 1–64 samples
and changes by at most a factor of two. The budget covers the reference pass. Presentation, other passes
and one-sample cost can limit the overall frame rate. Sample addresses and the
exact accumulation limit stay deterministic. Telemetry records the scheduled
batch, submitted sample count and timing used for the adjustment. Omit
`--path-target-ms` when exporting a fixed `--path-sample-series`.

Open **Reference camera lens** to set the perspective aperture radius and focal
plane distance in scene units. The same controls are `--path-aperture` and
`--path-focus-distance` for captures. The focal plane is perpendicular to the
camera axis, and the active perspective clip planes still apply. Zero aperture
uses the original pinhole ray. Orthographic cameras keep their original ray
generation. Effective lens changes restart accumulation. Reference capture
metadata records the aperture radius and reports a null focus distance when the
lens is inactive.

**Autofocus at viewport center** measures the nearest visible mesh or analytic
ground surface along one pinhole ray. The probe honors camera and scene clipping, alpha masks,
and a fixed 50% threshold for blended opacity. The next retired-frame
result updates the perspective focal plane if the camera, geometry, and
manual focus are still current. A miss leaves focus in place. A capture
sequence can request the same action with `"referenceAutofocus": true`.

`--path-firefly-clamp 4` or **Firefly clamp** limits each completed sample
to a peak RGB value of four. It scales all channels equally before updating
the mean and moments. The default of zero retains unclamped transport.
Changing the clamp resets accumulation. EXR metadata records the effective
limit, since a positive limit biases the accumulated result.

### Experimental ReSTIR direct lighting

The **Direct light sampling** menu in **Path tracing** selects the reference
sampler, fresh ReSTIR candidates, temporal reuse, or spatiotemporal reuse.
For scripted captures, use `--path-restir off`, `candidates`, `temporal`,
or `spatiotemporal`. The prototype uses a pinhole camera and a fixed batch
of one sample per frame (`--path-spp 1`). Aperture blur, shadow matte and
spatial denoising use the reference sampler. The reference sampler is the
default. [ReSTIR benchmark](reference-restir-benchmark.md)

The prototype resamples local analytic lights at opaque primary hits in
the inline ray-query path. It evaluates a fresh visibility ray for the
selected light. Environment, directional, area and mesh emission, along
with indirect bounces, use the reference transport. The reservoir pass
checks the current hit's depth, normal, material and surface identity
before accepting prior data. It starts with eight uniform light proposals
and reprojects into the previous camera for temporal reuse. The spatial
stage tests four nearby pixels in the current temporal buffer. It uses
those results to shade the current frame without feeding them into the
next temporal pass.

Camera cuts (at least one scene unit of translation or over 20° of rotation
in one frame), changed projection or clipping, scene topology, material
revisions and local-light moves or removals reset reservoir history.
Moving geometry can still reveal a surface, so rejected correspondence
falls back to fresh candidates and shadows are calculated against the
current geometry. The prototype uses a bounded reuse history. Native
Vulkan ray tracing and configurations without the required resource
capacity use the reference sampler.

The `referencePath.restir` telemetry and EXR capture metadata include the
requested and active modes, history memory and resets, the last GPU
prepare and trace timings, and retired counters for candidate generation,
accepted and rejected temporal or spatial history, shadow rays, and
fallback samples. [Original ReSTIR paper](https://research.nvidia.com/labs/rtr/publication/bitterli2020spatiotemporal/)

### Persistent native pipeline cache

The desktop app stores Vulkan pipeline-cache data under
`%LOCALAPPDATA%/VulkanSceneRenderer/native-ray-tracing` on Windows or
`$XDG_CACHE_HOME/VulkanSceneRenderer/native-ray-tracing` on Linux. Linux defaults
to `$HOME/.cache` when `XDG_CACHE_HOME` is unset. It checks the file format,
checksum, Vulkan cache header, vendor and device IDs, driver version, and
pipeline cache UUID before passing a payload of up to 32 MiB to Vulkan. The
renderer starts with an empty cache if saved data fails validation or Vulkan
rejects it. Atomic writes preserve compatible data published by another process
since the current process loaded its cache. [Khronos Vulkan pipeline cache guide](https://docs.vulkan.org/guide/latest/pipeline_cache.html)

- `--native-ray-cache-dir PATH` overrides the per-user directory.
- `--no-native-ray-cache` bypasses persistent cache reads and writes.
- `--reset-native-ray-cache` clears the cache for the selected device and driver
  at startup. The next native compile can populate it again.

Native capture sidecars and telemetry report the load status, byte counts,
pipeline creation time, and driver-reported application cache hit when available
in `referencePath.nativePipelineCache`. Compile time also depends on the driver's
separate caches.

Run `persistent_pipeline_cache_tests` through CTest for cache-file checks on the
CPU. Set `CONTAINER_RUN_GPU_NATIVE_RAY_CACHE=1` and run
`native_vulkan_ray_pipeline_cache_gpu_regression` on a device with native
Vulkan ray tracing. It starts fresh processes for the cold, warm, corrupted,
and disabled cache cases and compares the scene-linear images.

In a Windows run on an RTX 2080 SUPER with NVIDIA driver 610.88, all five
fresh processes used the same scene, shaders, capture settings, and device.
The decoded scene-linear EXRs were pixel-identical. The stored file was
2,675,319 bytes including its envelope.

| Application cache state | Vulkan pipeline creation | Driver-reported application cache hit |
| --- | ---: | --- |
| Cold | 155,310.122 ms | No |
| Warm | 32.334 ms | Yes |
| Corrupted and repaired | 205.883 ms | No |
| Disabled | 38.401 ms | No |
| Reset and rebuilt | 223.802 ms | No |

The NVIDIA driver cache and its settings were inherited across all launches.
The later disabled run also compiled quickly, so the cold-to-warm timing
includes effects from the driver's separate caches. The driver-reported hit
confirms reuse of the application cache in the warm launch.

### BIM floor-plan overlay

With a BIM model that contains floor-plan linework, open **BIM** in Scene
Controls and enable **Floor plan overlay**. **Projected on ground** draws the
ground projection. **Source elevation** draws each plan at its source height.
Use **Floor plan depth test** to hide lines behind opaque scene geometry, or
turn it off to show the full plan over the model. Set the line color, opacity,
and width in the same panel. Devices without wide-line support use a one-pixel
stroke.

In both raster engines, depth-tested plan lines sort with transparent surfaces
in **Lit** and in Overview's **Lit** tile. A transparent surface in front of a
line attenuates it. A transparent surface behind the line leaves it visible.
Overview's Transparency and Revealage panels show scene geometry without the
plan lines.

Path tracing, Deferred raster, and Forward raster draw the linework in the
viewport, Viewport PNG and Window PNG. Scene EXR exports the raw linear image
without the linework.
Changing floor-plan settings updates the Path tracing display while keeping
the accumulated samples. Section clipping and camera changes affect the
rendered scene and can restart sampling.

The floor-plan and annotation regressions exercise these renderer bindings
using fixed cameras and paired viewport and scene-linear captures.

| Viewport route | Deferred raster | Vulkan ray tracing and Path tracing | Forward raster |
| --- | --- | --- | --- |
| Floor-plan linework | Drawn | Drawn | Drawn |
| Section-plane grid, cap fill, hatching and section markers | Drawn when enabled and geometry is available | Drawn when enabled and geometry is available | Drawn when enabled and geometry is available |
| Issue and clash markers | Drawn when enabled and geometry is available | Drawn in **Lit** when enabled and geometry is available | Drawn when enabled and geometry is available |
| BIM elevation contours in Hidden line or Technical style | Drawn | Drawn in **Lit** | Drawn |
| Triangle-mesh selection outlines | Drawn | Drawn for selected BIM and primary glTF geometry in **Lit** | Drawn |
| Triangle-mesh hover outlines | Drawn | Drawn for unselected BIM and primary glTF geometry in **Lit** | Drawn |
| Native BIM points, line curves, and filled metric strokes | Drawn, including hover and selection | Drawn in **Lit**, including selection and supported hover highlights | Drawn, including hover and selection |
| Styled point and curve placeholder overlays | Drawn when enabled | Missing | Drawn when enabled |

Vulkan ray tracing and inline ray-query path tracing apply scene clipping to
rays. Both show the section graphics in the viewport and PNG exports. The
graphics use resolved opaque depth for occlusion. The raw scene-linear EXR
excludes them, and toggling their visibility preserves accumulated samples.
Changing the clip plane changes the traced scene and restarts accumulation.

In both reference engines, positioned issue pins and scripted clash markers
use resolved opaque depth. Component-derived pins use X-ray so their anchors
remain visible inside the referenced elements. Selected computed clash markers
also use X-ray. Both styles follow the scene's clipping planes. The markers
appear in **Lit** in the viewport, Viewport PNG, and Window PNG. Scene EXR
retains the raw scene-linear image, and toggling markers preserves accumulated
samples.

Interactive hard-clash detection is tracked in
[#155](https://github.com/semihguresci/VulkanSceneRenderer/issues/155).

Both reference engines show the selection outline for BIM and primary glTF
triangle meshes in the **Lit** viewport, Viewport PNG, and Window PNG. The
outline follows scene clipping planes and remains visible through foreground
geometry so you can locate an occluded selection.
The **Standard error** view and raw scene-linear EXR omit selection outlines.
Selecting or deselecting a mesh preserves accumulated samples when the camera
and scene geometry stay fixed.

Hovering over an unselected BIM or primary glTF triangle mesh draws a cyan
outline in both reference engines' **Lit** viewport, Viewport PNG, and Window
PNG. Moving the pointer off the mesh clears the cyan outline. Selected meshes
keep the orange selection outline. The cyan outline follows scene clipping
planes and uses resolved depth from opaque and alpha-masked geometry. Blended
transparent surfaces leave its opacity unchanged. Raster OIT dims hover
outlines behind blended transparent surfaces. The **Standard error** view and
raw scene-linear EXR omit hover outlines. Changing only the hovered mesh
preserves accumulated samples.

Both reference engines show native BIM point clouds, line curves, and filled
metric strokes in the **Lit** viewport, Viewport PNG, and Window PNG. They
follow the point-cloud and curve layer visibility settings, BIM filters, box
and section clipping, point size, and line width. Ordinary point clouds use
the layer tint. Survey deviation and coverage points use per-point RGB.
Authored point opacity modulates the layer's display opacity. Curves retain
their authored colors and opacity, and filled strokes retain their model-space
widths.

Both reference engines show orange highlights for selected native points,
line curves, and filled strokes in the **Lit** viewport and PNG captures.
Select a point cloud or line curve in **BIM Elements**. Hovering over a
visible authored IFC metric stroke shows a cyan highlight. The base geometry
and highlights use resolved reverse-Z depth from opaque and alpha-masked
geometry and remain visible through blended transparent surfaces.
**Standard error** and raw scene-linear EXR omit these overlays. At a fixed
camera and traced scene, changing native layer visibility, selection, or
hover preserves raw pixels and accumulated samples.

Both reference engines show **Hidden line** and **Technical** elevation
contours in the **Lit** viewport, Viewport PNG, and Window PNG. **Hidden line**
always uses depth. In **Technical**, turn off **Depth-tested lines** for X-ray
contours. The depth test uses resolved depth from opaque and alpha-masked
geometry, so contours remain visible through blended transparent surfaces.
Both styles retain their line settings and follow the scene's clipping planes.
Changing only the elevation style at a fixed camera preserves raw scene-linear
EXR pixels and accumulated samples.

Issue pins, BIM mesh hover outlines, native point and curve highlights, section-cap
and cut-plane previews, and depth-tested elevation contours in Technical and
Hidden line styles use their scene depth for transparency in both raster engines'
**Lit** view and in Overview's **Lit** tile. Transparent foreground surfaces dim
them. A transparent surface behind them leaves them visible. The cut-plane grid
is visible from either side.

A capture sequence can set the floor-plan display for a fixed camera. Each
`bimFloorPlan` event supplies all settings and applies them until the next
event. RGB channels use `[0, 1]`, opacity uses `[0.05, 1]`, and width uses
`[1, 8]` pixels. The other elevation value is `projected-ground`.

```json
{
  "schemaVersion": 1,
  "frames": 8,
  "events": [{
    "frame": 4,
    "bimFloorPlan": {
      "enabled": true,
      "elevation": "source-elevation",
      "depthTest": false,
      "color": [0.1, 0.7, 1.0],
      "opacity": 0.85,
      "lineWidth": 2.0
    }
  }]
}
```

Enable `CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1` and run the opt-in regressions
on a Vulkan device with validation layers. The Path tracing test also requires
ray queries. The floor-plan tests check elevations, style, depth, live
technique switching, and raw EXR equality. The raster annotation test checks
issue and clash markers, section previews, hidden lines, and hover outlines.

```text
ctest --test-dir out/build/windows-release -C Release -R '^bim_(floor_plan(_forward)?|annotation)_gpu_regression$' --output-on-failure
```

Run the section graphics comparison on a device with both reference backends.
It checks the grid, fill, and hatching individually, including occlusion,
stable accumulation, and exact scene-linear EXR equality.

```text
python -B tests/validation/bim_annotation_runtime_regression.py --renderer <exe> --output <new-folder> --reference-sections-only
```

Run the native primitive and elevation contour comparisons on a device with
both reference backends. The primitive test checks IFCX point and curve
visibility and the filled interior of a clipped IFC stroke. The elevation test
checks Hidden line, depth-tested Technical, and Technical with depth testing
off. Both check opaque occlusion and unchanged raw EXRs. The point-opacity run
compares zero, quarter, and full authored opacity. Add `--raster-msaa 4` and
use a fresh output directory to repeat it with 4× raster sampling.
The native highlight run checks point and line selection and metric-stroke
hover and selection against fixed-camera depth and raw EXR controls.

```powershell
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
$validationLayerDir = 'C:/VulkanSDK/<version>/Bin'
$env:CONTAINER_RUN_GPU_BIM_FLOOR_PLAN = '1'
python -B tests/validation/reference_bim_native_primitive_runtime_regression.py --renderer $renderer --output out/reference-bim-native --layer-dir $validationLayerDir
python -B tests/validation/reference_bim_native_primitive_runtime_regression.py --point-opacity-only --renderer $renderer --output out/reference-bim-opacity --layer-dir $validationLayerDir
python -B tests/validation/reference_bim_native_primitive_runtime_regression.py --native-highlight-only --renderer $renderer --output out/reference-bim-highlights --layer-dir $validationLayerDir
python -B tests/validation/bim_technical_transparency_runtime_regression.py --reference-elevation --renderer $renderer --output out/reference-bim-elevation --layer-dir $validationLayerDir
```

Run the focused marker checks with Vulkan validation layers on a device that
supports both Vulkan ray-tracing pipelines and ray queries. The checks cover
depth-tested issue pins and scripted clash markers, plus X-ray for computed
clashes. Use a fresh output directory for each run.

```powershell
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
$env:CONTAINER_RUN_GPU_BIM_FLOOR_PLAN = '1'
python -B tests/validation/bim_annotation_runtime_regression.py --renderer $renderer --output out/reference-bim-marker-depth --reference-markers-only

$env:CONTAINER_RUN_GPU_BIM_HARD_CLASH = '1'
python -B tests/validation/bim_hard_clash_runtime_regression.py --renderer $renderer --output out/reference-bim-marker-xray --reference-xray-only
```

Run the BIM and primary glTF selection checks on a device with Vulkan
ray-tracing pipelines, ray queries, and validation layers. Each command checks
both reference engines and needs a fresh output directory.

```powershell
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
$env:CONTAINER_RUN_GPU_BIM_SELECTION = '1'
python -B tests/validation/bim_selection_outline_runtime_regression.py --renderer $renderer --output out/reference-bim-selection --reference-only

python -B tests/validation/selection_outline_runtime_regression.py --renderer $renderer --output out/reference-gltf-selection --reference-only
```

Run the focused hover checks on the same device with validation layers and
fresh output directories. Set `CONTAINER_RUN_GPU_BIM_FLOOR_PLAN=1` for the BIM
check.

```powershell
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
python -B tests/validation/selection_outline_runtime_regression.py --renderer $renderer --output out/reference-gltf-hover --reference-hover-only

$env:CONTAINER_RUN_GPU_BIM_FLOOR_PLAN = '1'
python -B tests/validation/bim_annotation_runtime_regression.py --renderer $renderer --output out/reference-bim-hover --reference-hover-only
```

### Standard-error view

Choose **Standard error** under **Reference display**, use
`--path-display standard-error`, or add `"referenceDisplay": "standard-error"`
to a capture sequence event. The view and viewport PNG captures show the
estimated sampling error of the raw mean. Switching between this view and
**Beauty** preserves sample count and history. Raw EXR captures always contain
the accumulated scene-linear mean. Use `--display-mode lit` with a headless
EXR capture in either reference display mode.

The diagnostic computes the RMS of the three RGB standard errors using each
channel's Welford M2 divided by `n × (n − 1)`, where `n` is the number of
accepted samples at that pixel. It displays that error relative to the RMS
RGB mean with a denominator floor of 0.01 scene-linear units. Black means
zero estimated error, cyan means 1%, yellow means 10%, and red means 100% or
higher. Gray marks pixels with fewer than two samples. Path fault colors
retain priority. This measures sampling noise, so a stable pixel can still
have transport bias or differ from the raster renderer.

The view bypasses exposure, tone mapping, bloom, and display denoising.
Shadow matte keeps its normal display because it accumulates a visibility
ratio instead of RGB radiance.

### Analytic ground and shadow matte

**Reference ground** enables a one-sided, infinite Y-up plane at an editable
world height. Surface mode shades it with an editable linear base color,
metallic factor, and roughness. It participates in primary, bounced, and
visibility rays and honors scene and camera clipping. No mesh is added to
the scene. The equivalent flags are `--path-ground surface`,
`--path-ground-height`, `--path-ground-color`, `--path-ground-metallic`, and
`--path-ground-roughness`.

`--path-ground shadow-matte` exports a grayscale direct-light shadow mask.
The tracer accumulates blocked and unoccluded direct irradiance separately,
then resolves their ratio weighted by visible plane coverage. Visible
foreground geometry and rays missing the plane contribute zero coverage.
The matte includes the environment, punctual, analytic area, and emissive
mesh proposals and follows the tracer's existing transparency and visibility
limits. It is a compositing mask for direct shadows. Use an EXR export for
the linear 0–1 values. The firefly clamp applies to radiance captures only.
The sidecar identifies the output as
`path-trace-shadow-matte` with color space `linear-mask`. Ground mode and
effective placement or material changes reset accumulation.

### Optional Vulkan OIDN display denoising

Enable **Reference display denoising** in Scene Controls, or pass
`--path-oidn fast`, `balanced`, or `high`. The default is off. Set the refresh
interval with `--path-oidn-interval N` from 1 to 1,024 attempted samples per
pixel. The backend refreshes at the interval and at the exact sample stop.
It can reuse the last filtered image from the same accumulation between updates.
Camera, scene, and viewport changes discard that image and its accumulation.
Changing spatial backend or OIDN quality preserves the raw mean, variance, and
sample count. The new filter publishes when its guides cover the same samples
as the mean. Enabling a filter after accumulation has started can replay guide
samples in bounded batches, including after the exact sample stop.

The SDK reads the scene-linear mean with first-hit albedo and world-normal
guides. The shader averages guides with the same accepted samples and camera
rays as radiance. Misses use zero guides. These are first-surface guides,
including for glass. Filtering runs in the graphics command buffer before
display grading. It preserves diagnostic pixels and bypasses shadow mattes.
PNG shows the filtered display when ready. EXR still exports the raw float32
mean. Capture telemetry records the guide and displayed sample counts, image
and network memory, and the last retired denoising GPU duration. Capture sequences can
set `"referenceOidn": "off"`, `"fast"`, `"balanced"`, or `"high"`.

The backend requires the pinned [vk_oidn 0.2.0 SDK](https://github.com/nvpro-samples/vk_oidn/releases/tag/v0.2.0).
Extract the official archive and configure with `-DENABLE_REFERENCE_OIDN=ON`
and `-Dvk_oidn_DIR=<sdk>/lib/cmake/vk_oidn`. The Windows x64 archive SHA-256 is
`5077a0fce672f0e4933b5bf2241a4e31192401c996a9a803f3b012a75836f0c7`.
The library links statically with its shaders and weights. Packaging includes
its LICENSE and NOTICE. Vulkan storage-image push descriptors and the SDK's
16-bit compute features must be available. Cooperative matrices are optional.
If setup is unavailable, the raw display continues and reports the reason.

The validation entry point is `tests/validation/reference_oidn_runtime_regression.py`.

### Optional NVIDIA OptiX display denoising

Select **OptiX guided HDR** in the reference display denoising controls or
pass `--path-optix`. Select one spatial filter for the reference viewport.
Set `--path-denoise-interval N` from 1 to 1,024 attempted samples (default
8). Use `"referenceOptix": true` or `false` in a capture-sequence event to
switch OptiX on or off. The existing `referenceOidn` quality event selects
Vulkan OIDN and accepts `"off"` for the raw display.

OptiX uses the same sample-aligned HDR radiance, albedo and normal guides as
OIDN. Its spatial HDR model receives normalized camera-space normal X/Y.
Vulkan stages the completed inputs and uploads the filtered result on the
following frame. The viewport stays raw until the first filter result is
ready. For an exact frame capture with OptiX active from the start, allow one
additional frame after the requested accumulation count. Camera, scene, and
extent changes invalidate the filtered result. Switching spatial backends
also retires any pending filter work and preserves the raw linear mean for
reference EXR capture. The reference telemetry reports guide and displayed
sample counts. Capture metadata records the displayed sample count.

On Windows x64, install CUDA development headers and extract NVIDIA's
OptiX 9.1.0 header archive. Configure with `-DENABLE_REFERENCE_OPTIX=ON` and
`-DCONTAINER_OPTIX_SDK_ROOT=<extracted-directory>`. The official source ZIP
SHA-256 is `1899c049bfe523755eade3aa24aa3dc975eb40d022160536aa32841f69ce3d08`. The pinned
commit is `f1f6dd803f3159992d248178f6e09421c6eb8b6d`.
OptiX 9.1 requires a Turing (compute capability 7.5) or newer NVIDIA GPU.
The NVIDIA R590 or newer display driver supplies the CUDA and OptiX runtime
libraries. The Vulkan and CUDA adapter UUIDs must match. A missing SDK or an
incompatible device or runtime leaves the raw reference viewport available
and reports a capability reason. [NVIDIA OptiX 9.1.0 release](https://github.com/NVIDIA/optix-dev/releases/tag/v9.1.0)

Run `tests/validation/reference_oidn_runtime_regression.py --backend optix`
to exercise filter quality, raw EXR identity, glass, camera and object motion,
resize, and backend switching before and after the sample limit. The `referencePath.optix` telemetry reports
OptiX GPU time for HDR intensity and filtering, and allocated bytes including
guide images, host staging and CUDA working buffers. The GPU time excludes
host staging and transfers.
Run it with `--expect-unavailable` to verify the unfiltered fallback build.

The earlier OptiX 8.1.0 run at 256×192 on the RTX 2080 SUPER reduced the four-sample Cornell-box
display RMSE from 0.11174 to 0.02150 against a 256-sample reference. The
measured filter dispatch took 5.04 ms. The backend used 31.5 MiB, including
guides and staging. The enabled and raw captures had identical linear EXR
pixels.

The OptiX 9.1 enabled renderer passes 24 native captures across seven processes
on the RTX 2080 SUPER with driver 610.88. Its four-sample display RMSE is
0.11174 before filtering and 0.02150 after filtering against the 256-sample
reference. Raw EXRs retain identical encoded bytes and decoded float bits.
Eighteen history frames cover camera/object motion, resize, disabling and
re-enabling the backend, and sample-limit completion. All logs are free of
Vulkan validation and synchronization errors. Eleven isolated SDK pin and
fallback checks also pass. Local evidence is under
`build/codex-gltf-validation/optix-9.1-acceptance/results.json`, for renderer
SHA-256 `b35059a7320d27ce333587e28e8e603464d1c079d6995c7ceb9815031bff519c`.
This is a quality/lifecycle check, not a steady-state timing benchmark or a
proof of missing-driver/pre-Turing runtime behavior.

CUDA and OptiX entry points are resolved from the installed display driver.
No CUDA Toolkit runtime or SDK-provided OptiX DLL is redistributed. The SDK's
Windows stubs additionally use the operating system's CfgMgr32 and registry
APIs to find the driver.

### Reference denoiser handoff

In **Reference display denoising**, enable the handoff to start with DLSS Ray
Reconstruction and transition to OptiX or Vulkan OIDN as full-resolution
samples accumulate. The editor starts with a target of 64 samples per pixel.
Choose the two backends and target in Scene Controls, or pass their settings
together on the command line.

```text
--render-technique path-tracing --path-dlss quality --path-optix --path-denoiser-handoff 64
```

Use `--path-oidn high` in place of `--path-optix` for Vulkan OIDN. The target
accepts 0 through 16,777,216 samples. Zero uses exclusive display selection.
A positive target requires both a Ray Reconstruction preset and one spatial
filter. The spatial result blends in once its guides and the mean cover the
same samples. The blend weight increases with the displayed spatial sample
count and reaches one at the target or the exact sample limit, whichever is
lower. Ray Reconstruction dispatches stop while the spatial filter supplies
the full display. A camera or scene reset starts the transition again.

If one backend is unavailable, the available backend can supply the display
as soon as it produces a result. The raw mean supplies the display until a
requested backend produces a valid result, and remains the source of every
scene-linear EXR. The `referencePath.denoiserHandoff` telemetry reports
`targetSamples` and `spatialWeight`. [DLSS Ray Reconstruction](dlss-upscaling.md#reference-ray-reconstruction)

A capture sequence can select both backends in one event by setting a
positive `referenceDenoiserHandoffSamples` alongside `referenceDlss` and
one of `referenceOptix` or `referenceOidn`.

```json
{
  "schemaVersion": 1,
  "frames": 12,
  "events": [
    {"frame": 2, "referenceDlss": "quality", "referenceOptix": true, "referenceDenoiserHandoffSamples": 64},
    {"frame": 7, "referenceDenoiserHandoffSamples": 32},
    {"frame": 10, "referenceDenoiserHandoffSamples": 0}
  ]
}
```

An event can update an existing pair's target by itself. During the handoff,
an omitted backend keeps its selection, and turning off one backend leaves
the other active. An event with only a zero target ends the handoff and keeps
the spatial filter. A zero target with a single explicit backend returns to
exclusive selection for that backend.

### Accumulation and export

The technique shares the forward graph's depth, picking, editor overlays and HDR
presentation. Surface generations are requested independently of DDGI, including
transparent candidates so unsupported materials are diagnosed rather than omitted.
The reference Lighting callback runs after the shared scene build. Its RGBA32F
display image is published to runtime resource bindings for exposure and bloom;
the native raster attachment remains owned by the frame-resource manager.
Explicit barriers transition display GENERAL → SHADER_READ_ONLY → GENERAL around
presentation. TAA jitter and resolve, DDGI, ray-shadow filtering and raster OIT
are disabled for reference transport. Exposure, bloom and tone mapping remain
display operations and do not invalidate the accumulated means. Changing the
raster local shadow layer budget also preserves the reference samples. Changes
to the authored light still restart accumulation.

EXR export reads the raw RGBA32F mean directly through the existing linear-capture
storage buffer. It does not round through the raster RGBA16F color attachment.
Capture metadata includes attempted samples, history epoch and diagnostic counts;
PNG uses the separate diagnostic display image. Attempts are not a guarantee that
every pixel accepted that many samples. Magenta marks unsupported paths and yellow
marks numerical rejection; these colors never enter raw mean or M2 storage.

Separate inverse view/projection matrices come from the active navigation or
authored glTF camera. The current application viewport is the complete framebuffer
at origin zero, with negative height. Resizing recreates reference resources after
reader retirement. Camera, clipping, scene/material/texture, lighting, environment
and pipeline changes reset history; display exposure and tone mapping do not.
Switching away and back explicitly invalidates history. Submission advances sample
addresses; recording alone does not. Per-image diagnostic epochs prevent retired
slots from adding counts from an older history.

The environment manager retains the unfiltered radiance cube alongside its IBL
filters and retires graphics readers before replacement. The cube uses the existing
environment bake precision; extreme HDR environment precision remains a limitation.
An explicit background-only shader variant handles empty scenes without statically
accessing acceleration-structure descriptors. A nonempty scene whose surface
generation is unavailable produces an unsupported diagnostic. BIM semantic coloring,
enabled OpenVDB media, active raster froxel fog, atmosphere and solar transport, and
the material capabilities listed below also produce unsupported diagnostics in this mode.

Two viewport-scale GPU regressions also cover floating-point boundaries. Shared
closest-hit color interpolation uses affine differences and its vertex-value hull,
preserving constant white/alpha exactly instead of rounding white above one.
The alpha-coverage helper uses the same constant-preserving form. Primary subpixel
coordinates are kept inside their owning pixel when float32 addition would round
onto the next row or column. Neither change clamps path radiance. A 1280×800
point-lit fixture retains all 13 attempted samples at every pixel and matches an
independently authored constant-alpha-mask representation exactly, including at
the cutoff. The graph's readiness policy also prevents shared UI enable flags from
reactivating raster transport, DDGI or temporal filtering in reference mode.

## Transport building blocks

The optional glTF retroreflection and thin scattering profiles use matched
reference BSDF proposals. See [experimental material controls](gltf-extended-materials.md#experimental-retroreflection-and-scattering).

`shaders/path_transport_common.slang` is an engine-owned Slang include, kept
separate from raster BRDF approximations, LTC, DDGI feedback and display curves.
It provides:

- Diffuse plus isotropic GGX reflection with Schlick Fresnel, height-correlated
  Smith masking and a complete diffuse/specular mixture PDF. Perceptual
  roughness is squared to obtain alpha; exact zero roughness is a discrete mirror
  event. Positive roughness has no implicit floor.
- GGX visible-normal sampling. Below-surface outcomes retain their null
  probability rather than being resampled. Invalid/unrepresentable numerical
  inputs have a separate rejection flag; callers must report them rather than
  quietly counting them as converged black samples.
- A stable power-heuristic MIS weight and throughput-compensated Russian
  roulette with an explicit minimum depth. Roulette changes path survival, not
  physical radiance or material parameters.
- Counter-addressed random values keyed by pixel, sample index, bounce,
  dimension and seed. GPU readbacks verify identical sequences after dispatch
  reordering and batch-size changes. This is not a cross-vendor bit-exact
  rendering guarantee.
- Scene-linear float32 Welford mean and second central moment, capped at
  16,777,216 samples so integer sample counts remain exactly representable.
  Initialization ignores old storage. Invalid samples, moment overflow and the
  sample limit reject without mutating accepted state. No exposure, denoising
  or firefly/radiance clamp is applied.

BSDF directions point away from the surface in a right-handed orthonormal
frame with normal +Z. The caller must supply evaluated material parameters and
orient a permitted double-sided surface before sampling. This library does
not yet resolve glTF textures, layered materials, alpha, transmission, emission
or material capability diagnostics.

## Camera rays

The camera helper consumes separate column-major inverse projection and inverse
view matrices. It maps viewport-local subpixel positions to NDC using the
negative-height Vulkan viewport and reverse-Z near/far values 1/0. Subpixel
sampling is applied once, without an extra half-pixel or projection Y flip.
Perspective rays originate at the camera and include the near/far distance
interval. Orthographic rays originate on the near plane. Infinite-far
perspective projection uses the largest finite float as its maximum distance.

Direction construction occurs in view space before rotation into the world;
it avoids subtracting almost identical large world positions. GPU fixtures
verify perspective, orthographic, camera roll, finite/infinite far planes,
near/far clipping intervals and world translation up to 300 million units.
Invalid matrices, zero extents and out-of-viewport coordinates reject before
unsafe homogeneous division. See `coordinate-conventions.md`.

## Transport-core checkpoint

Build `path_transport_gpu_tests`, set `CONTAINER_RUN_GPU_PATH_TRANSPORT=1`, and
run its CTest executable. The test executes the actual Slang include on Vulkan
with synchronization validation and CPU readback. It requires a Vulkan compute
device; it does not exercise acceleration structures or scene traversal yet.

Twenty cases compare BRDF/PDF values and sample throughput with independent
double-precision formulas, verify reciprocity and probability measures, and
exercise invalid input, exact delta reflection, small positive roughness,
roulette, unclamped HDR moments, random sequences and camera conventions.
The unit-environment rough-white-metal fixture at roughness one measures
**0.306951882** over 131,072 samples, against analytic **1 - ln(2) = 0.306852819**.
Separate paired environment/BSDF MIS estimates match analytic Lambert/metal
results and numerical mixed-BSDF quadrature within measured sampling tolerances.

Sixteen independent seeds produce the following observed Lambert-environment
MIS RMS errors; these are estimator measurements, not rendered-image quality:

| Samples per seed | RMS error |
| ---: | ---: |
| 64 | 0.018990539 |
| 256 | 0.010170139 |
| 1,024 | 0.005681992 |
| 4,096 | 0.002178011 |
| 16,384 | 0.001594961 |

The earlier transport-core checkpoint compiled all 103 existing engine shaders and passed
**236 cases / four executables / three Vulkan executables**, without failures,
disabled or skipped tests. This includes existing DDGI transport/material and
rendering convention regressions. At that checkpoint, the renderer executable
and engine shader hashes were identical to the accepted #119 build. Evidence:
`out/feature-parity/path-transport-acceptance/results.json`, preserved test
executables, SPIR-V, XML results and build/component logs. Physics is enabled
and OpenVDB is disabled in this validation configuration.

## Shared-scene compute backend

`ReferencePathTracePass` and `reference_pathtrace.slang` now consume the existing
immutable `RaySurfaceGpuBindings`, shared material/texture descriptors and shared
light buffers. The backend uses inline ray queries, alpha-mask and stochastic
alpha-blend candidate tests,
section/box clipping, actual surface reconstruction and single/double-sided
normal orientation. Material evaluation includes base/vertex color, metallic and
roughness textures, specular strength/color/IOR, normal maps, emissive textures
and thin-walled transmission factors/textures.
Ray cones (Akenine-Möller et al. 2019) start from the angular spacing between
neighboring perspective samples or the world-space pixel width for orthographic
projection. Scattered rays inherit the slant-corrected footprint of the surface
they leave. Straight-through segments keep the cone's cross section. At each hit,
the world diameter gives a gradient for each UV set, and the texture transform's
linear part maps the gradient into the sampled texture. A degenerate or
overflowing footprint uses the base mip for that UV set. Coverage and volume
boundary tests also use the base mip. BSDF paths and direct-light connections carry
matching cones through transparent sheets so their tint and MIS probabilities
agree. Normal mapping uses the interpolated shading frame with geometric
hemisphere rejection, without a separate shading-normal energy correction.

Paths combine diffuse/GGX scattering with next-event sampling and power-heuristic
MIS. Environment sampling uses a constant scene-linear color or a borrowed
radiance cube, including orientation and intensity. Directional and point/spot
lights retain authored units and range/cone rules; point falloff uses the actual
inverse squared distance. Rectangle/disk emitters have matching area/solid-angle
PDFs and analytic ray intersections, so both camera and BSDF rays can see them.
Emitters with zero intensity or an all-zero RGB tint are invisible to camera
and visibility rays. They contribute zero when the light sampler selects them.
Emissive and unlit meshes use a separate next-event proposal. It selects an
emitting instance, a triangle, and a uniform point on that triangle. The
world-space area, facing, and selection probabilities define the solid-angle
PDF for both direct connections and BSDF hits. The direct proposal uses the
same clipping, mip-zero coverage, ray-cone emission filtering, and transparent
visibility rules as traced hits. Solid volume emitters are reached by BSDF
paths. The last allowed bounce uses full next-event weight because there is no
continuing BSDF proposal.
The transport uses no raster bounce term, LTC, DDGI feedback, TAA, or denoising.
The optional firefly clamp applies only after the complete path is evaluated.

The supported surface subset currently diagnoses sheen, iridescence and active
height displacement. Unsupported paths do not enter
raw moments. Magenta display pixels identify unsupported paths and yellow identifies
invalid/unrepresentable numerical input. Display diagnostics remain separate
from accepted raw scene-linear means and moments. Unlit surfaces contribute
textured base and authored emission, respect opacity coverage, and terminate
scattering.

Authored `KHR_materials_pbrSpecularGlossiness` inputs feed the reference BSDF
directly. The diffuse RGB factor multiplies the diffuse texture and vertex color.
The specular RGB factor multiplies the packed texture's RGB, and glossiness
multiplies its alpha. Both texture RGB values decode from sRGB. Alpha stays
linear. Each texture retains its own UV set and `KHR_texture_transform`.
The diffuse coefficient is the resolved diffuse color times one minus the
largest specular component. The resolved specular color supplies F0, and
roughness is one minus glossiness. Evaluation and sampling use the existing
Schlick-weighted Lambert and GGX lobes. This follows the archived extension's
input mapping and the historical Khronos renderer's BRDF.
[Archived extension](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Archived/KHR_materials_pbrSpecularGlossiness/README.md),
[Khronos reference shader](https://github.com/KhronosGroup/glTF-Sample-Renderer/blob/69faaea3e75900baf4e9b7b92f5d01d2c9db9f4a/src/shaders/pbr.frag)

The CPU material retains authored diffuse and specular RGB alongside the raster
conversion. Its existing alpha and glossiness fields remain authoritative.
Animation, numeric edits, and history publish those values together. SG
surfaces support normal maps, emission, and alpha coverage. Active clearcoat,
transmission, volume thickness, anisotropy, diffuse transmission, retroreflection,
and scattering combined with SG produce unsupported-path diagnostics.

The SG acceptance run passed 489 cases across eleven focused suites with zero
skips, including 70 transport-math and 86 production Vulkan cases. Raster,
DDGI, ray-shadow, import, animation, authoring, and capture checks exercise the
shared 1216-byte material layout. Twenty native captures across seventeen
processes verified authored factors, linear glossiness alpha, UV1 transforms,
animation, edit history, and exact portable glTF/GLB reloads after removing
the generated source folder. The constant-texture comparison propagates a
half-source-code sRGB sampling interval. Its literal linear-color control
retains the independent analytical check.

Seven affected shader modules passed Vulkan 1.4 validation, including compiled
denoising and reconstruction variants. Their SDKs were disabled in the native
build. Evidence is in
`build/codex-gltf-validation/reference-sg-native-verified/results.json`,
`build/codex-gltf-validation/reference-sg-checks/results.json`, and
`build/codex-gltf-validation/reference-sg-shaders.json`.

Clearcoat uses its red-channel factor, green-channel roughness, and independent
normal map and scale. Its normal defaults to the interpolated surface normal
before the base normal map. The layer follows the Khronos view-Fresnel operator
with IOR 1.5. The coating weight is its factor times Schlick Fresnel at the
outgoing direction. That weight selects a unit-Fresnel GGX coating, while the
remaining weight carries the base BSDF and emission. The infinitely thin
layer keeps each material's existing refraction and medium boundaries.
This model omits refraction and scattering between coating and base.
[Khronos clearcoat model](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_clearcoat/README.md)

The coating has matched evaluation, sampling, and mixture PDFs for continuous
and smooth delta events. Coincident smooth base and coating reflections combine
their event masses. Straight-through light connections include the same
coating attenuation and null-event probability as traced paths. Emissive-mesh
next-event sampling applies the outgoing coating weight. A zero factor
delegates to the ordinary material transport.

The clearcoat acceptance run passed 65 transport-math and 79 production Vulkan
cases, including independent energy integrals, coated mesh emission, smooth
sheet light connections, shader reloads, and resource retirement. Fourteen
native captures verified textured factors, independent normals, material
history, and raw EXR identity through portable glTF and GLB reloads.
At 192×144 with four samples per batch and a thirteen-sample stop, the captured
Lighting intervals were 1.52–2.44 ms on the RTX 2080 SUPER. The reference pass
owned 2,360,592 VMA bytes in both control and coated captures. These measurements
describe the fixture and capture configuration. Evidence is in
`build/codex-gltf-validation/reference-clearcoat-native/results.json` and
`build/codex-gltf-validation/reference-clearcoat-final-ctest.log`.
The denoising and reconstruction shader variants passed compilation and
SPIR-V validation with their SDKs disabled in the native acceptance build.

Anisotropic reflection uses the mip-filtered strength and the rotated mesh
tangent projected onto the final shading normal. Its elliptical GGX
distribution, Smith visibility and visible-normal sampling share the same two
roughness axes. Thin specular transmission retains its isotropic lobe. A
perfectly smooth surface with active anisotropic reflection has a singular
perpendicular axis and produces an unsupported-path diagnostic. [Khronos
anisotropy](https://raw.githubusercontent.com/KhronosGroup/glTF/main/extensions/2.0/Khronos/KHR_materials_anisotropy/README.md)

Diffuse transmission splits the remaining diffuse energy after specular
transmission. The authored alpha factor and independently sampled tint feed a
cosine-weighted lobe on the opposite hemisphere. Its PDF enters both direct
lighting MIS and continuation weights. On a sheet with both diffuse and specular
transmission, the straight-through visibility probability multiplies the specular
null probability by the probability of selecting the non-diffuse branch.
Active anisotropic refraction and
diffusely transmitting volume boundaries remain diagnosed. [Khronos diffuse
transmission](https://raw.githubusercontent.com/KhronosGroup/glTF/main/extensions/2.0/Khronos/KHR_materials_diffuse_transmission/README.md)

KHR_materials_dispersion is transported spectrally: after the first dispersive
refractive interface, one uniformly sampled RGB channel carries the path with a
3x weight, and refraction, Fresnel, absorption and every later boundary use
that channel's IOR from the same channel mapping the raster transmission
shading uses. Thin sheets have no refraction and keep the authored IOR; the
emission of the dispersive interface itself stays full RGB.

Closed homogeneous glass volumes support refraction and absorption, including
properly nested media and cameras inside them. See the solid-volume checkpoint
below for explicit topology, clipping, capacity and caustic limits.

### Material and transport coverage

The component GPU tests check the production shader and the transport math
against independent references. The application regression checks the same
renderer through model import, the render graph, capture export and capability
fallback.

| Material or path | Reference behavior and coverage |
| --- | --- |
| Metallic-roughness and unlit | Lambert and GGX energy, exact mirror events, textured base and emission, and alpha mask and blend coverage. |
| Specular-glossiness and clearcoat | Authored specular-glossiness lobes and textures. Separate base and coat normals, Fresnel, mixture PDFs, and coated emission. |
| Normal maps and filtered textures | Geometric hemisphere checks, independently sampled UV sets and transforms, and primary and secondary ray-cone footprints. Alpha coverage and volume-boundary classification use mip zero. The shading frame uses the documented energy approximation above. |
| Thin transmission and layered light paths | Tint, rough and straight-through specular transmission, opposite-hemisphere diffuse transmission, and transmission through multiple panes. The light and BSDF proposals agree on the footprint and probability through a minified sheet. |
| Closed homogeneous material volumes | Ray distance absorption, inside and nested glass, Snell refraction, total internal reflection, and RGB dispersion. Open and overlapping volumes and unsupported caustic connections are diagnosed. |
| Unsupported surface models | On lit materials, active sheen, iridescence, height displacement, and incompatible layered combinations are diagnosed at surface hits and visible emissive-mesh light connections. Occluded emissive endpoints leave the result determined by visible contributions. |
| Raster-only scene media | Active OpenVDB media, including static and sequence volumes, and positive-density froxel fog produce a scene diagnostic. Turning the medium off restores ordinary reference accumulation. |

Unsupported samples stay out of the raw EXR mean. The viewport marks affected
pixels in magenta, and telemetry records unsupported sample counts. An enabled
scene-wide unsupported feature also publishes its name in the reference
status. Turning that feature off starts fresh accumulation.

```powershell
cmake --build out/build/windows-release --target VulkanSceneRenderer path_transport_gpu_tests reference_path_trace_gpu_tests
$env:CONTAINER_RUN_GPU_PATH_TRANSPORT = '1'
$env:CONTAINER_RUN_GPU_REFERENCE_PATH_TRACE = '1'
$env:CONTAINER_RUN_GPU_REFERENCE_MATERIAL_PARITY = '1'
ctest --test-dir out/build/windows-release --output-on-failure -R '^(path_transport_gpu_tests|reference_path_trace_gpu_tests|reference_material_parity_gpu_regression)$'
```

The native test needs NumPy, OpenCV with EXR support, a display, and the
Khronos Vulkan validation layer. It writes capture images, Vulkan logs and
telemetry under `test_results/reference-material-parity/run-*`. An
OpenVDB-enabled build also runs the static-volume fixtures using its
`OpenVdbTool` executable. Build that target before running the tests in
that configuration.

On the RTX 2080 SUPER, 73 transport-math tests and 90 production backend
tests passed with Vulkan synchronization validation. In a 192×144 capture
at 32 samples per pixel, a visible sheen emitter originally contributed
center RGB (0.03417, 0.01220, 0.00366) and reported zero unsupported samples.
The updated shader classified all 884,736 samples as unsupported, left the raw EXR at zero,
and marked the viewport magenta. An opaque blocker kept the unsupported
count at zero. The supported control matched the independent rectangle
integral within 0.37%. Its last eight-sample Lighting interval took
3.19 ms and the reference pass owned 2,360,592 VMA bytes.

The UV1 checker and normal-map captures agreed with their analytic
controls within 0.00249 scene-linear units in both perspective and
orthographic projection. Enabling raster fog in the reference viewport
produced the scene diagnostic. Disabling it restored the original raw
EXR after a fresh accumulation. Forced raster fallback rendered fog
with a maximum channel error of 0.00045 against analytic attenuation.

The native suite passed 12 captures in the standard build and 14 with
OpenVDB 12.0.1 enabled. The enabled static volume reported
`OpenVDB volume transport` and its disabled control was pixel-identical
to the reference scene. The OpenVDB validation build used MSVC's `/bigobj`
option for the template-heavy object files.

The pass owns three explicit RGBA32F storage images: mean/count, second central
moment/diagnostic flags, and display. Typed image formats avoid requiring storage
image reads/writes without a format. Resources require the existing Vulkan 1.4
engine baseline with synchronization2, ray queries and compatible bindless
material/light layouts. The minimal bindings need ten storage buffers, three
storage images and 4,097 sampled images across the compute pipeline. Image
dimensions, storage ranges, sampling settings and the default 1024 MiB image
payload budget are checked before use. Empty scenes use a separate background
shader without statically accessed acceleration-structure descriptors.

Use one ordered graphics-queue producer: prepare a fence-retired input slot,
record, submit, then commit before preparing another frame. Successful submission
alone advances sample addresses and image-layout state. Discarded recordings do
not advance them. Camera/clipping data, immutable scene bindings, an explicit
material/light/environment content revision, environment handles, transport
settings and pipeline identity determine history compatibility. Batch-size and
increased sample-stop changes preserve the sequence; lowering the stop below
the current count starts a new sequence. Source descriptors/AS generations remain
borrowed through the graphics submission. Recreation/destruction requires all
readers to retire.

`attemptedSamples()` reports global sample addresses. Actual accepted counts
are stored per pixel in mean alpha; unsupported/rejected paths can make them
smaller. Moment RGB stores Welford M2, so sample variance is M2/(count-1) for
count greater than one. Read diagnostic counters only after the slot's fence
retires. `allocatedBytes()` measures owned VMA image/input allocations, excluding
borrowed scene resources, driver pipeline/descriptor storage and CPU state.

Application integration obtains surface bindings after the image's
`RayShadowManager::recordBuild`, then prepares/records the reference pass before
post-processing. The current backend extent describes the whole camera image;
future docked viewport offsets/cropping need an explicit presentation contract.
The backend traces triangle surfaces, emissive meshes and analytic lights.
Closed homogeneous material volumes use surface boundaries and distance
absorption. Raster media and atmosphere requests use scene diagnostics.

### Backend validation checkpoint

Twenty additional real Vulkan scene/readback cases exercise the production pass,
shared AS builds and bindless descriptors under synchronization validation.
They cover sky HDR, textured closest hits, actual shadow blockers/restoration,
directional/point/spot units, finite range, rectangle/disk MIS, visible analytic
emitters, emissive-mesh indirect bounces, alpha coverage, facing, buffer bounds,
history resets, exact batching/stops, discarded recordings and allocation retirement.

| Fixture | GPU result | Independent target |
| --- | ---: | ---: |
| Lambert under unit environment, 512 samples | 0.4999761 | 0.5 |
| Point light at distance 2, averaged ROI | 0.3170859 | 0.3170733 |
| Point light at distance 4, averaged ROI | 0.0795007 | 0.0794999 |
| Parallel rectangle emitter, 512 samples | 0.2384790 | 0.2394565 |
| Parallel disk emitter, 512 samples | 0.1992372 | 0.2 |
| Emissive mesh reached by a second bounce, 1,024 samples | 0.2404175 | 0.2394565 |

The Cornell-style fixture has colored walls, a diffuse box, a rough metal box and
a ceiling emitter. At **128×128, 512 accepted samples per pixel, eight bounce
levels and 16 samples per batch**, all raw means/moments are finite, every pixel
retains its complete sample count, and diagnostic flags are zero. The warmed
median is **9.81600 ms per batch** on the RTX 2080 SUPER with validation enabled.
Owned VMA allocations total **787,232 bytes**. These are backend component costs,
excluding AS construction, CPU extraction, presentation and unrestricted
interactive frame scheduling. The median is a single device/run measurement.

Renderer `4e0b7929050794aaa35a93211c66266961f08582afc3c4ce3cc0dd7823a5c752`
builds with the new backend and 104 engine shader assets. The coordinated run
passes **331 cases / ten executables / eight Vulkan executables**, with no
failures, disabled or skipped cases. Seventy-two fresh native captures in eight
strict-clean process logs additionally verify existing forward/deferred raster,
GPU hierarchy switches, MSAA, resize, scene replacement and hard-ray/async-GI
execution. All 36 CPU/GPU image pairs are pixel-identical. These application
captures do not claim viewport path-tracing integration.

Evidence: `out/feature-parity/reference-path-acceptance/results.json`, preserved
component/renderer executables, SPIR-V, XML, source snapshots and logs;
`reference-path-verified-artifacts` contains raw float means/moments/display
images. Preview PNGs use exposure one, Reinhard mapping and sRGB encoding;
they do not modify raw radiance. Physics is enabled and OpenVDB is disabled.

## Application viewport checkpoint — 2026-11-05

Renderer `a78f4ed4e93eebbec0fe99ee951d0fd34668a01137784d595d6aca1354247331`
builds with **105 engine shader assets**. The coordinated run passes **574 cases
in 15 executables**, including **eight Vulkan executables**, with no failures,
disabled or skipped cases. The backend now has 24 scene/readback cases alongside
the 20 transport-math cases. Its repeated 128×128 / 512-sample Cornell fixture has
a warmed GPU median of **9.85834 ms per 16-sample batch** and **787,232 owned VMA
bytes** on the RTX 2080 SUPER with validation enabled; these remain component costs.

**36 full-application captures in 16 clean process logs** verify exact sample
stopping, camera/material resets, material/light/gizmo undo and redo, renderer
switches, resize, GPU hierarchy, the complete UI, empty scenes, HDR environment
sampling, capability fallback and unsupported diagnostics. EXR captures retain
RGB radiance **200,000 / 100,000 / 50,000**, independent of display exposure,
tone mapping and bloom. A point light matches **1/π** at distance two, doubles
with intensity, and falls to one quarter at distance four. Replayed light/gizmo
and material states reproduce identical images. The full UI records zero rejected
samples and keeps DDGI, ray-shadow filtering and TAA inactive in reference mode.

An additional **72 raster/ray-query regression captures in eight clean process
logs** exercise both existing renderers, CPU/GPU hierarchy paths, instancing,
MSAA, resize, replacement and asynchronous GI. All **36 CPU/GPU pairs are
pixel-identical**. Together this is **108 native captures / 24 process logs** on
the same renderer binary. The checks reject VUIDs and synchronization hazards;
ordinary unused-vertex-attribute notices are not presented as validation failures.

Evidence: `out/feature-parity/reference-viewport-acceptance/results.json`, preserved
renderer/component executables, SPIR-V, XML, source snapshots, logs, raw backend
images and native PNG/EXR captures. Reproduce with the archived build/validation
scripts and `tests/validation/reference_path_runtime_regression.py`. Physics is
enabled and OpenVDB is disabled. The issue remains in progress for the full material,
medium, quality/comparison and performance matrix. Changes remain local/uncommitted.

## Camera and raw capture checkpoint — 2026-11-05

The navigation camera passes a 900-pose yaw/pitch grid against its actual forward
direction and camera origin. Independent full-application emissive-quadrant
fixtures validate identity and rotated/rolled cameras, finite/infinite perspective,
orthographic projection and near/far clipping. The camera suite produces 18 native
captures, including four raster comparisons with bounds for half-float storage.

Raw scene-linear raster captures now omit editor selection strokes, wireframe,
normal/geometry diagnostics, technical elevation and BIM inspection annotations.
Native point/curve geometry remains part of the scene. Display captures retain
the selection stroke; all 14 outline regression captures measure five pixels,
including MSAA 4×. This fixes orange outlines contaminating raw EXR reference data.

Renderer `35336c56c5530c91320e8e4665428c9eddb64a47e7c7c73adb5559bfe00bde4d`
with the pre-transparency shader set passes **591 cases / 16 executables / eight
Vulkan executables**. Six native cohorts total **156 captures / 72 process logs**;
all 36 CPU/GPU raster/ray image pairs are exact. The immutable evidence is
`out/feature-parity/reference-camera-checkpoint/results.json`. Its shader hashes
identify this checkpoint separately from the following shader-only fix.

## Alpha transparency checkpoint — 2026-11-05

Alpha-blend surfaces now use stochastic coverage on primary, secondary and
shadow rays. Coverage multiplies material alpha, vertex alpha, opacity factor,
base-color texture alpha and the selected opacity-texture channel. Alpha zero
passes through exactly, alpha one preserves opaque results, and alpha masks keep
their cutoff rule. Double-sided masked surfaces use the oriented shading frame.
Ignored candidates consume no scattering bounce. Emissive blend surfaces follow
the same coverage rule, including indirect paths.

Coverage decisions are addressed by pixel, absolute sample index, bounce, ray
kind and stable instance/triangle identity. Unspecified candidate traversal order
cannot advance a random stream. Shadow decisions use a separate ray-kind address.
Sample batches and retired input-slot changes reproduce identical means and M2.
This implements alpha coverage; optical transmission, refraction and volume
absorption remain explicit unsupported material paths.

Six additional production Vulkan cases cover coverage endpoints, two emissive
layers, partial point-light shadows, double-sided masks, vertex/texture opacity
channels and exact batching. At 4,096 samples, the two-layer emission fixture
measures **(0.995788, 0.748993, 0.376556)** against **(1, 0.75, 0.375)**.
The backend now passes 30 scene cases, with 21 separate transport-math cases.

The user's original `ACCA Building/esempio_01 edificius.ifcx` was loaded directly
from the Debug models directory. At 640×360 / 128 samples / eight bounce levels,
unsupported samples fall from **35,559 to zero**, with **zero rejected samples**.
Its opacity values include 0.01, 0.13 and 0.8. Two additional 64-sample captures
before/after shader reload are pixel-identical; the reload increments the pipeline
generation and resets accumulation. The original model is referenced by path/hash
and is not copied into the acceptance archive.

The coordinated run passes **597 cases / 16 executables / eight Vulkan executables**,
with zero failures, disabled or skipped cases. **39 native captures / 18 process
logs** cover the updated viewport suite, the original ACCA scene and shader reload.
Renderer SHA remains `35336c56c5530c91320e8e4665428c9eddb64a47e7c7c73adb5559bfe00bde4d`;
the acceptance archive records the updated SPIR-V hashes. No new comparative GPU
timing is claimed while the user's editor also runs.

Evidence: `out/feature-parity/reference-alpha-acceptance/results.json`, preserved
executables/SPIR-V/XML, source snapshots, logs and raw/native images. The failing
ACCA baseline is retained separately as comparison evidence, excluded from the
accepted capture counts. Use **Reload Shaders (F5)** in the running editor or
restart this build to load the fix. No new UI or dependency was added.

## Thin-walled transmission checkpoint — 2026-11-05

`PtThinBsdf` extends the reflection/diffuse transport with a GGX lobe in the
opposite hemisphere. The reflection model stays unchanged; transmission reduces
the diffuse base and carries the base-color/vertex/texture tint. A fully metallic
surface has no transmitted lobe. Thin sheets retain the same surrounding medium
on both sides: smooth transmission travels straight through. Roughness spreads
the transmitted directions, with the IOR scaling used by the Khronos sample
renderer. This follows the thin-wall distinction in
[KHR_materials_transmission](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_transmission/README.md)
and its [sample roughness mapping](https://github.com/KhronosGroup/glTF-Sample-Renderer/blob/main/source/Renderer/shaders/functions.glsl).
The reference kernel uses the existing height-correlated Smith GGX convention
for both hemispheres; it has no multiple-microfacet-scattering compensation.

Sampling uses the complete reflection/diffuse/transmission mixture density.
Zero-roughness transmission is a discrete event, excluded from continuous PDFs.
Ordinary below-hemisphere VNDF outcomes remain null samples, not numerical faults.
Transmission zero delegates to the original opaque kernel exactly.

Smooth sheet crossings preserve the last real scattering point and multiply its
BSDF proposal density by each null-choice probability. Light connections integrate
sheet tint and use that same probability chain in MIS. Rough sheets require actual
scattered paths; they are not replaced by straight shadow transparency. Smooth
crossings do not consume scattering bounces or invoke roulette. Vertex addresses
still advance, so choices on successive panes use distinct random values.
Up to **64 smooth crossings per path/connection** are supported. Exceeding the
bound reports unsupported paths instead of silently discarding transmitted light.

Six new Vulkan math cases verify independent double-precision evaluation/PDFs,
reciprocity, full mixture sampling and deltas, furnace energy, sphere quadrature,
invalid-input rejection and exact opaque compatibility. At 131,072 samples, the
rough white-sheet BSDF estimator gives **0.306856132**, and the environment MIS
estimator gives **0.306703369**, against analytic **1 − ln(2) = 0.306852819**.

Ten additional production scene cases cover exact tint through multiple panes,
colored point shadows, opposite-side point lighting, rough environment MIS,
transmission texture channels/backfaces, alpha plus optical transmission, metallic
inactivity, exact batching/M2, the crossing bound and two-pane area-light MIS.
The rough point fixture measures **0.079320996** against **0.079319480**.
The two reflective-pane area fixture measures **0.134172648** with MIS and
**0.134180805** with light sampling alone, against independent quadrature
**0.134318610**. Tolerances and sample counts are recorded in the tests.

The coordinated suite now passes **613 cases / 16 executables / eight Vulkan
executables**, zero failures/disabled/skips: 40 production scene cases and 27
transport-math cases. **46 native captures / 22 process logs** cover the viewport,
thin-sheet loading/export/reload/history and the original ACCA model. Raw EXR
preserves exact **(1.6, 0.6, 0.2)** radiance through two tinted sheets at one allowed
scattering bounce. Reload and transmission-edit undo/redo reproduce identical
images. All 35 scene-only captures from the prior alpha viewport suite are
pixel-identical; the full-UI capture is validated separately. ACCA remains
pixel-identical to its prior fixed image at 128 samples, with zero diagnostics.

The renderer executable SHA is still
`35336c56c5530c91320e8e4665428c9eddb64a47e7c7c73adb5559bfe00bde4d`.
Only the two reference SPIR-V assets change from the alpha checkpoint; the other
103 engine shader hashes remain unchanged. The image/input allocation contract
is unchanged. No additional UI, resource binding or dependency was introduced.
No comparative GPU performance claim is made during concurrent editor use.
Evidence: `out/feature-parity/reference-thin-acceptance-v2/results.json`, source/XML,
executables, SPIR-V, raw float images and native captures/logs. Failed diagnostic
attempts are excluded. Physics is enabled; OpenVDB is disabled.

Solid volumes with active transmission, active dispersion and other unsupported
layers still produce diagnostics. These require the refractive dielectric and
medium-tracking work described by
[KHR_materials_volume](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_volume/README.md).
This checkpoint does not claim their completion or close #47.

## Solid-volume refraction and absorption checkpoint — 2026-11-05

The application now marks frames containing volume materials, so ordinary scenes
skip primary-medium inference. Inline queries retain both sides of a volume
boundary independently of `doubleSided`. An oriented boundary probe determines
the initial enclosing media even when an opaque object is hit before the volume's
exit. The probe is independent of primary near/far geometry tests. Compatible
homogeneous medium definitions can span several mesh primitives/material rows.

Each ray carries a bounded stack of enclosing media. Entry uses the current
medium's IOR and the new medium's IOR; exit restores the enclosing medium instead
of assuming air. Surface tint, transmission textures/factors, metallic/diffuse
mixtures and roughness remain part of boundary scattering. The conductor and
dielectric BSDFs use separate, weighted values and proposal densities. Coincident
smooth reflection deltas merge their probability masses. TIR preserves conductor
color, and transmitted light receives the dielectric fraction once per boundary. The dielectric kernel
uses Snell refraction, the refractive half-vector Jacobian, complete mixture PDFs,
glTF Schlick exit-angle handling and unscaled total internal reflection. Radiance
throughput includes the squared IOR ratio; roulette uses a compensated IOR scale.
Index-matched transmission is a straight-through null event even for rough surfaces.

Absorption uses actual traced world distance between surface/light points,
including transformed geometry, and applies to camera, secondary and finite-light
segments. A baked thickness texel does not change a solid into a sheet or replace
its measured path length. Black attenuation, zero distance and infinite attenuation
distance preserve their limits without a color clamp. These choices follow the
[KHR_materials_volume distinction between geometry and baked thickness](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_volume/README.md).

The current bounds are **eight concurrent media**, **128 boundary hits for initial
containment inference**, and the existing **64 null crossings**. Open volumes,
incompatible non-nested overlaps, volume coverage holes, inspection-clipped volume
scenes and excess capacity are diagnosed. Primary clipping that removes a required
entry can also produce an unsupported boundary transition. Bending specular
connections from point/directional lights need caustic connection work; a direct
shadow query that encounters such a smooth refractor reports unsupported rather
than returning a misleading opaque reference. Index-matched shadow connections,
finite lights inside a medium and rough scattering paths are supported. Dispersion,
participating scattering and the remaining material layers are still pending.

Fourteen additional Vulkan math cases, sixteen production scene cases and three
managed-pipeline lifecycle cases raise the coordinated run to **646 cases / 17
executables / nine Vulkan executables**, with
zero failures, disabled or skipped cases. The backend has **56 scene cases** and
**41 transport-math cases**. Independent Snell-predicted interior emitters verify
actual bent rays and total internal reflection with specular scale zero. Nested
IOR factors cancel exactly with roulette disabled. A 25% metallic surface under
TIR gives **(3.208192, 1.703072, 0.950512)** from its colored conductor/dielectric
mixture, and an index-matched two-boundary shadow retains **0.375²** of the clear
light in the authored test. These catch conductor whitening and double metallic
attenuation. Rough BTDF evaluation, PDFs,
weights and radiance reciprocity agree with independent double-precision math;
environment MIS agrees with sphere quadrature on both sides of an interface.

| Fixture | GPU mean RGB | Independent target RGB |
| --- | --- | --- |
| Camera and finite-light absorption | (0.083690018, 0.327844026, 0.626906812) | (0.083680815, 0.327812551, 0.626850928) |
| Index-matched shadow interval | (0.064458269, 0.094084260, 0.112593654) | (0.064460663, 0.094085629, 0.112594081) |

**160 native captures / 68 process logs** additionally validate imported glTF
volumes, material edits/undo/redo, reload, both camera types, prior viewport cases,
both raster renderers, CPU/GPU hierarchy, ray-query regression and the user's
original ACCA IFCX. The 24 solid-volume captures include nonuniform world scaling,
mirroring, nested/camera-inside media, Snell/TIR emitters and invalid topology.
At 64 samples, application roulette makes deeper nested-interface results
stochastic; their image means match the target while component cases separately
verify exact IOR cancellation. Baked-zero thickness still gives the traced
two-unit absorption result **(1, 0.125, 1)**. Absorption edits produce **(2, 0.5, 1)**;
undo/redo and shader reload reproduce identical images. All 35 preceding scene-only
viewport images, all 36 CPU/GPU raster/ray pairs and the fixed 128-sample ACCA image
remain exact. ACCA has zero unsupported or rejected samples; its source is referenced
by path/hash without copying it into the archive.

Renderer SHA is
`2a51954b23744615fac8fbfe481e4ffab83d76229f86c96a271c8f10db256b47`.
The other 103 engine shader assets are unchanged; two reference SPIR-V assets
change from the thin-sheet checkpoint. The application now supplies the volume
frame flag, so **restart the current executable** to use this milestone in an
editor that was already open. Subsequent shader edits can still use F5.
No new UI or dependency was added. The image/input allocation contract is unchanged;
the Cornell fixture still owns **787,232 VMA bytes**. Its current timing is retained
in the component log, without a comparative GPU performance claim during concurrent
editor/build activity. Physics is enabled; OpenVDB is disabled.

Evidence: `out/feature-parity/reference-volume-mixture-acceptance/results.json`, preserved
binaries, SPIR-V/XML, selected implementation snapshots, logs and raw/native images.
Failed diagnostic attempts and the superseded 636-case checkpoint are excluded. The implementation remains local pending
its incremental publication; the mathematical foundation is already published.
This milestone does not close #47 or the full tracker.

## Acceptance and supported limits

Original #47 acceptance covers the supported progressive diffuse/GGX and
transmission modes. Unsupported materials, topology and connection types remain
explicit diagnostics. Extending sheen/iridescence, arbitrary overlapping or
clipped solids, participating media and bending delta-caustic connections is
possible future work beyond that supported subset.

The immutable Cornell, area-light, blocker, roughness and interior matrix passes
95 captures across 40 processes at 256×192. Four seeds at 32/128/512 spp are
compared with two independent 4096-spp references, retaining measured target
uncertainty. Every scene passes the declared error/variance bounds, exact sample
counts, finite radiance and strict synchronization validation. The gate records
matched camera/display state, GPU timing and owned memory. See
[calibration workflow and measured limits](reference-calibration.md).

Use the standard-error view to inspect sampling noise, not transport bias.
Compare raw linear EXRs for energy differences and matched display views for
presentation. The calibration guide records which raster approximations are
active so differences in indirect light or area visibility can be interpreted.

Optional #116 Vulkan OIDN, OptiX and DLSS Ray Reconstruction backends are
implemented with their documented SDK/hardware requirements and raw fallback.
Their individual acceptance receipts remain tied to their recorded applications
and do not replace raw-transport convergence evidence.

## Mathematical references

- [Heitz, Sampling the GGX Distribution of Visible Normals, JCGT 7(4), 2018](https://jcgt.org/published/0007/04/01/).
- [PBRT 4e: microfacet distributions, masking and BSDF probability densities](https://pbr-book.org/4ed/Reflection_Models/Roughness_Using_Microfacet_Theory).
- [PBRT 4e: path throughput, light/BSDF MIS and Russian roulette](https://pbr-book.org/4ed/Light_Transport_I_Surface_Reflection/A_Better_Path_Tracer).
- [Khronos: Vulkan ray-query foundation](https://docs.vulkan.org/samples/latest/samples/extensions/ray_queries/README.html).
- [Khronos: explicit Slang storage-image formats and synchronization](https://docs.vulkan.org/guide/latest/storage_image_and_texel_buffers.html).
