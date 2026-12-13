# Architecture

This guide describes [main at 04857132](https://github.com/semihguresci/VulkanSceneRenderer/tree/048571322646f9c9cd2278e414f77f63f66217d9).
The [capability map](capabilities.md) links implementations to examples,
tested configurations, release artifacts and open qualification work.

## Entry points

| Consumer | What it owns | Dependencies and scope |
| --- | --- | --- |
| [CPU SDK](cpu-sdk.md) | The caller owns documents, selections, simulation ticks and drive state. | `cpu-release` builds Foundation, ReviewProject, Clock and Drive without the graphics toolchain. |
| [Scene host](adr/0002-vulkan-runtime-boundary.md) | The caller submits indexed meshes and a view projection. `SceneRuntime` owns the device, offscreen target and readback. | `runtime-release` exports `VulkanSceneRenderer::Runtime` for diagnostic geometry draws without GLFW or ImGui. |
| [Calibrated capture](local-capture-api.md) | `ContainerCapture` executes a recipe and commits verified sensor samples. | The C++ client, CLI and Python wrapper use the installed renderer for headless GPU work. |
| [Desktop](current-editor-controls.md) | `Application` drives the window, editor and frame loop. | The full renderer adds presentation, materials, lighting, BIM workflows, scene editing and Dear ImGui docking. |

The desktop and scene host share the runtime's scene providers, raster draw
planner, render graph, submission and readback. The Vulkan context owns the
device and queues. Presentation supplies the optional window and handles
acquisition and presentation. Offscreen execution omits the surface and
swapchain. The [runtime decision](adr/0002-vulkan-runtime-boundary.md)
defines the supported host API, thread affinity and lifetimes.

The desktop's `RendererFrontend` coordinates scene and frame state.
[RenderTechnique](../src/renderer/core/RenderTechnique.cpp) selects the
technique. [FrameRecorder](../src/renderer/core/FrameRecorder.cpp) records
the graph in execution order. The desktop provides an optional overlay for
drawing UI. Specialized managers own resources for lighting, shadows,
culling, transparency, post-processing and scene data. `BimManager` keeps
sidecar geometry and draw data separate from primary glTF buffers.

Geometry LOD uses additional index ranges on both providers for the interactive
raster viewports. [Geometry level of detail](geometry-lod.md)

Interactive model replacement streams candidate geometry before publishing it to
either provider. [Geometry streaming](geometry-streaming.md)

## Vulkan 1.4 Rendering

The desktop renderer requires Vulkan 1.4, dynamic rendering, synchronization2,
maintenance5/6, bindless descriptor indexing, buffer device addresses,
multi-draw indirect, and indirect draw counts. Startup rejects unsupported
loaders/devices before creating rendering resources. Slang is the shader source
language and emits SPIR-V 1.6, including helper-invocation demotion for discard.

`RenderingPass` and `RenderingTarget` are CPU attachment descriptions. They
replace Vulkan render-pass and framebuffer objects throughout the engine's
pass contracts, resource bindings, pipelines, picking, shadows, and UI.
`DynamicRendering.cpp` records `vkCmdBeginRendering`/`vkCmdEndRendering` and
explicit synchronization2 attachment transitions. Pipelines declare formats
with `VkPipelineRenderingCreateInfo`; secondary command buffers inherit the
same formats and sample count. Color and reverse-Z depth resolves preserve the
existing MSAA behavior. ImGui uses its dynamic-rendering backend.

Instance, device, surface, and debug-messenger lifetime use Vulkan-Hpp RAII.
`VulkanObjects.cpp` owns the remaining engine-created Vulkan objects with
`vk::raii` handles, grouped by device. Managers explicitly release them during
recreation; device teardown also releases surviving objects after waiting idle.
Borrowed C handles preserve interoperability with VMA and command recorders.
Buffers/images allocated by VMA retain their allocator's lifetime management;
descriptor sets and command buffers belong to their RAII-owned pools. The
bundled VMA uses its Vulkan 1.3 dispatch table on the Vulkan 1.4 device.

Forward opaque rendering now schedules frustum culling before its depth
prepass, builds Hi-Z from the resolved depth, and consumes occlusion-culled
indirect commands for lighting. The deferred path keeps the same existing
compute culling pipeline. Single-sided scene draws use GPU indirect counts;
mirrored/double-sided routes, transparency, and debug draws keep their explicit
draw routing. Culling outputs are optional lighting inputs: disabling frustum
or occlusion culling retains CPU or frustum-only draws. Both paths schedule
culling statistics readback, including fallback counts when a culling stage is
disabled. BIM retains its GPU visibility/compaction path.

The registry implements Deferred and Forward raster, native Vulkan ray
tracing and progressive path tracing. [Native ray pipelines](../src/renderer/pathtracing/NativeReferenceRayPipeline.cpp)
have separate device requirements from [inline ray queries](ray-query-rendering.md).
[Progressive path tracing](reference-path-tracing.md) uses compute and ray
queries. Inspect the active technique and any fallback reason when validating
a capture. Gaussian splatting and radiance fields have reserved technique
names. See [site captures](neural-site-captures.md) for the actual import
and visualization paths.

## Frame Flow

The following example shows selected stages of the Deferred raster graph.
Forward shades the opaque pass directly. Temporal reconstruction, when
enabled, operates on scene-linear color before display processing.

```text
GPU frustum cull
  -> Depth prepass
  -> BIM depth prepass
  -> Hi-Z / occlusion cull
  -> G-buffer
  -> BIM G-buffer
  -> shadow cascades
  -> tile light cull
  -> GTAO
  -> deferred lighting + transparent OIT
  -> bloom
  -> post-process + debug UI
```

## Ownership Boundaries

- `Application` owns window lifetime and drives the main loop.
- `VulkanContextInitializer` initializes the instance, device and queues.
  The context owns the optional surface created by the presentation window.
- [ReviewObjectSession](../src/utility/ReviewObjectSession.cpp) validates
  typed requests against the current document and selection. Inspector and
  replay share that command path. The renderer resolves live attachments and
  publishes visuals. [History and saving](editor-history.md) defines separate
  object, native scene and recipe histories and the two save destinations.
- `RendererFrontend` wires together managers, frame resources, pipelines, scene
  state, synchronization, and per-frame submission.
- `FrameRecorder` records passes in render-graph order and keeps Vulkan layout
  transitions near the passes that require them.
- `SceneController` owns the shared ECS `World`. Renderable draw extraction,
  active camera data, and generated point lights are mirrored through that
  registry for renderer-side queries.
- `FrameResourceManager` owns per-swapchain-image attachments, descriptor sets,
  samplers, and OIT storage.
- `SceneManager` owns model loading, scene descriptors, materials, texture
  resources, and draw data.
- `BimManager` owns `.bim`, `.ifc`, `.ifcx`, `.usd`, `.usda`, `.usdc`, `.usdz`, and
  fallback glTF sidecar loading, GPU buffers, sidecar object data, and BIM draw
  lists.
- `LightingManager`, `ShadowManager`, `GpuCullManager`, `EnvironmentManager`,
  `OitManager`, and `BloomManager` own their focused rendering resources.

Prefer adding new behavior to the narrowest manager that already owns the data
being mutated. Keep `RendererFrontend` as orchestration code rather than a home
for feature-specific Vulkan resources.

## Robotics and headless simulation

The C++23 robotics libraries start with the CPU BIM importer model. Semantic
scene extraction, collision geometry cooking, asset preprocessing, drive math,
and sensor models can run with Jolt disabled. The live collision world and
simulation link the optional Jolt wrapper through `VulkanSceneRenderer_physics_world`.
The editor's physics scene integration is a separate consumer of that wrapper.
The URDF parser and kinematics are independently optional. Their Jolt collision
bindings are available when both options are enabled.

`BimManager` owns renderer-side geometry and GPU state. `BimCollisionWorld`
owns its Jolt world, native shapes, body handles and door state. The two paths
share CPU import facts and match on stable semantic identities. Collision
recipes and the semantic manifest keep IFC GUIDs and occurrence identity so a
headless result can be compared with the imported model. The robotics frame is
right-handed REP-103 in metres, with +X forward, +Y left and +Z up. The renderer
works with −Z forward, −X left and +Y up. Preprocessing records the conversion
once from the importer's unit evidence.

Simulation advances on integer ticks. The simulation owner steps Jolt, commits
robot state and then samples sensors against that tick. Display frames can read
published values on their own cadence. Headless CLI targets run without a
window, a Vulkan device, ROS or Isaac. The desktop build discovers
the Vulkan SDK and Slang. Use the [CPU profile](cpu-sdk.md) for its selected
libraries on machines without graphics development packages. See the
[robotics architecture decision](adr/0001-robotics-module-boundaries.md) for the
library edges, frame and ownership contracts, and repeatable demo commands.

## Swapchain presentation lifetime

`SwapChainManager` owns each generation's swapchain and per-image render-finished
semaphores. Resize drains graphics work before rebuilding render targets. When
the device enables KHR or EXT swapchain maintenance1, the manager keeps retired
generations until the present fences for their enqueued operations signal. The
same fences are drained at shutdown.

With base WSI, a retired generation that submitted a present stays alive until
an acquire fence confirms reacquisition of a successfully presented image in a
newer generation. Repeated resizes can retain several generations until that
proof arrives. At shutdown there may be no future acquire, and base WSI offers
no portable proof of final presentation completion. Teardown uses device idle
for this case. See the [Khronos swapchain recreation sample](https://docs.vulkan.org/samples/latest/samples/api/swapchain_recreation/README.html)
and [swapchain semaphore reuse guide](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).

## MSAA

[TemporalManager](../src/renderer/temporal/TemporalManager.cpp) manages
motion and color history. [TAA](temporal-rendering.md) is opt-in with
`--taa --msaa 1` in both raster paths. It uses submitted-frame snapshots,
unjittered physical motion and scene-linear HDR history. See the
[measured limits](taa-validation.md). [FSR](fsr-upscaling.md) and
[DLSS](dlss-upscaling.md) have separate optional integrations with their
own build, device and runtime requirements.

For [MSAA](msaa.md), Forward shades opaque surfaces with matching
multisampled depth and HDR color. Deferred retains multisampled depth and
G-buffer data. When [per-sample transparency](../src/renderer/effects/OitManager.cpp)
is available, Deferred can light those samples individually and both
techniques gather transparent fragments against the original sample depths.
Unsupported combinations use the resolved transparency path. Single-sample
consumers still receive resolved images.

## BIM GPU Filtering

The BIM renderer uses GPU visibility masks and compacted indirect draw streams
for large model filtering and LOD. The safety and performance contracts are
documented in [BIM GPU Visibility And Draw Compaction](bim-gpu-visibility-compaction.md).
