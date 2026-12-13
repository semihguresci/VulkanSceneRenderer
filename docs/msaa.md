# MSAA

Forward and Deferred raster support multisample anti-aliasing (MSAA).
Both can preserve individual samples through order-independent transparency
(OIT). Resolved images feed single-sample consumers such as readback and
display processing.

## User Configuration

Use `--msaa` to select a sample count at startup.

```powershell
.\out\build\windows-release\VulkanSceneRenderer.exe --msaa 4
```

The renderer selects the highest supported count at or below the request.
For example, `3` selects 2× if available, otherwise 1×. The shared sample mask
intersects color, integer color, depth and stencil limits with support for
each attachment format used by the two raster techniques. Without a legal
depth/stencil resolve, only 1× is available.

[TAA](temporal-rendering.md) requires `--msaa 1`. Disable TAA before selecting
a higher sample count in the editor. Calibrated sensor capture requires
Deferred raster at 1× with TAA disabled.

At runtime, the scene controls panel exposes an `MSAA` combo box. It lists only
the sample counts supported by the current physical device. Changing the value
queues a renderer resource rebuild at the start of the next frame after the
device is idle.

## Ownership

MSAA sample discovery and conversion helpers live in:

- `include/Container/renderer/core/RendererMsaa.h`
- `src/renderer/core/RendererMsaa.cpp`

`RendererFrontend` owns the active sample count, supported GUI options, and
runtime recreation path. `FrameResourceManager` owns the actual multisampled
attachments. `RenderPassManager` owns render-pass attachment descriptions and
resolve wiring. `GraphicsPipelineBuilder` builds the matching pipeline variants.

## Resource Model

Downstream passes can use these single-sample images.

- scene depth/stencil
- HDR scene color
- albedo
- normal
- material
- material layers and sheen
- emissive
- specular
- pick ID

When MSAA is enabled, `FrameResourceManager` also creates the corresponding
multisampled attachments.

- `depthStencilMsaa`
- `sceneColorMsaa`
- `albedoMsaa`
- `normalMsaa`
- `materialMsaa`
- `materialLayersMsaa`
- `materialSheenMsaa`
- `emissiveMsaa`
- `specularMsaa`
- `pickIdMsaa`

The depth prepass target pairs multisampled depth with its single-sample
resolve. The scene and BIM G-buffer targets each bind eight multisampled
color attachments, multisampled depth and their single-sample resolves.

Forward opaque lighting targets contain multisampled HDR color and the original
multisampled prepass depth, followed by a single-sample color resolve target.
Using matching depth samples avoids rejecting sloped surfaces against the
nearest depth sample selected by a MAX resolve. A separate single-sample
scope prepares resolved depth for post-processing and handles transparency
when per-sample gathering is unavailable.

## Render Passes

The raster passes use Vulkan dynamic rendering. CPU attachment recipes supply
resolve views, layouts, and modes to `VkRenderingAttachmentInfo`. The renderer
records explicit synchronization2 transitions around each rendering scope.

Float/UNORM G-buffer targets and HDR color use average color resolves.
The [integer pick ID resolve](../src/utility/DynamicRendering.cpp) uses
sample zero. The later single-sample transparent-pick pass can clear and
repopulate the target from opaque and transparent draw plans.

Depth resolve mode is selected from device support. The preferred mode is
`VK_RESOLVE_MODE_MAX_BIT`, then `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` as fallback.
MAX selects the nearest sample under reverse-Z. If stencil resolve cannot
be disabled independently, both aspects must support the selected mode.

## Pipeline Sample Counts

Scene and BIM depth prepasses, G-buffer passes and Forward opaque lighting
use the active scene sample count. [`usesMultisampleOit`](../src/renderer/effects/OitManager.cpp)
checks each frame's technique, display mode, effects, resources and pipelines.
The per-sample path requires sample-rate shading and a multisampled HDR
target that the shader can read.

- [Deferred lighting](../src/renderer/deferred/DeferredRasterLightingPassRecorder.cpp)
  can read multisampled depth and G-buffer inputs and shade into multisampled
  HDR color. The fallback uses resolved inputs and a single-sample target.
- [Forward lighting](../src/renderer/forward/ForwardRasterLightingPassRecorder.cpp)
  can gather transparent fragments against the original multisampled depth.
- Both techniques can gather per-sample transparency and supported BIM and
  editor overlays. The [native MSAA composite](../shaders/oit_native_compose_msaa.slang)
  combines each sample's transparent layers with its opaque color before
  averaging scene-linear RGB. Incompatible combinations, such as a view
  with radiance fields, use single-sample OIT.

## Render Graph Boundary

[Frame resource bindings](../src/renderer/resources/FrameResourceManager.cpp)
expose sample counts and dedicated multisampled views to the techniques.
Attachment recipes describe hardware resolves within rendering scopes.
The graph also schedules OIT composition. Its selected path depends on
the active passes, including fog and volume effects that can composite
transparency themselves.

## Testing

Focused coverage lives in
`tests/renderer/core/resource_pipeline_registry_tests.cpp`:

- frame resource registry preserves image sample-count metadata
- sample-count conversion works for Vulkan sample flags and user values
- requested MSAA values clamp against color/depth device support
- supported sample counts are listed in ascending GUI order

Useful verification commands:

```powershell
cmake --build out/build/windows-release --target resource_pipeline_registry_tests --config Release
.\out\build\windows-release\tests\resource_pipeline_registry_tests.exe
```

For compile coverage of the app entry point and all renderer targets:

```powershell
cmake --build out/build/windows-release --config Release
```

The GPU regression test compares lit opaque surfaces at 1× and 4× MSAA:

```powershell
$env:CONTAINER_RUN_GPU_VISUAL_REGRESSION = '1'
.\out\build\windows-release\tests\visual_regression_gpu_tests.exe --gtest_filter=VisualRegressionGpu.ForwardMsaaPreservesOpaqueSurfaces
```

The [transparent edge regression](../tests/validation/msaa_transparent_edge_runtime_regression.py)
checks scene-linear output in both raster techniques at 4×. Its `--crossing`
case checks intersecting transparent sheets. The optional Vulkan Profiles
case disables sample-rate shading to reproduce the fallback edge artifact.
