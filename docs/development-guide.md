# Development Guide

Before changing rendering, shader, coordinate, culling, or projection logic,
read [coordinate-conventions.md](coordinate-conventions.md). It is the source
of truth for right-handed coordinates, reverse-Z depth, viewport orientation,
front-face selection, UV/NDC conversion, and matrix upload rules.

## Find the implementation

- [architecture.md](architecture.md) for current ownership and frame flow.
- [msaa.md](msaa.md) for deferred raster multisampling, resolve behavior, and
  render graph boundaries.
- [Resource lifecycle](resource-lifecycle.md) for allocation, publication and
  retirement. The [refactoring record](refactoring-plan.md) tracks outstanding
  measurements from the library split.
- [PBR](pbr-implementation.md), [area shadows](area-shadows.md) and
  [environment generation](environment-generation.md) for lighting and shadow
  behavior. Check the [lighting validation record](lighting-system-improvement-plan.md)
  before quoting a performance target as a result.
- [Build and test](build-and-test.md) for build profiles and test commands.
  The [capability map](capabilities.md) links tested configurations to their
  source revisions.

## Renderer Conventions

- Scene passes use a negative-height viewport and glTF-native counter-clockwise
  front faces.
- Shadow passes use a positive-height viewport and shadow-specific UV mapping.
- Depth is reverse-Z: near maps to `1.0`, far maps to `0.0`, and depth clears
  to `0.0`.
- Projection matrices must not hide a Vulkan Y flip.
- Fullscreen passes should derive UV from `SV_Position` or clearly document any
  NDC/UV conversion.

## Inspect topology and winding

The editor uses the rendered triangle data for wireframe inspection. Check
both the [native line shader](../shaders/wireframe_debug.slang) and the
[barycentric fallback](../shaders/wireframe_fallback.slang) when changing
vertex fetch, displacement, clipping or depth. **Overlay** keeps the shaded
image beneath the edges. **Full** isolates the edges. Test both depth modes
and the one-pixel path for devices without wide lines.

[Normal validation](../shaders/normal_validation.slang) colors the expected
raster facing blue and the opposite facing red. Account for inverted winding
and double-sided draws when interpreting the colors. For a winding check,
inspect the [face normal lines](../shaders/surface_normals.slang). The geometry
shader takes the normalized cross product of the two world-space edges and
places a line at the triangle centroid, offset toward the camera. Degenerate
faces and clipped centroids produce no line. A normal map changes shading
independently of these geometric normals.

Use the [rendering convention tests](../tests/validation/rendering_convention_tests.cpp),
[forward wireframe replay](../tests/validation/forward_wireframe_runtime_regression.py)
and [MSAA overlay replay](../tests/validation/msaa_wireframe_overlays_runtime_regression.py)
to check changes in both raster paths.

## Test viewport input

The [interaction controller](../src/renderer/picking/RenderSurfaceInteractionController.cpp)
routes viewport gestures. Verify that scrolling a widget leaves the camera
still, typing in a field suppresses shortcuts and Escape cancels a drag.
Test orbit and pan in both navigation profiles. Check that dragging empty
space leaves the selected object in place, moving a handle follows its
projected axis, and snapping uses the transform at the start of the drag.
Use [editor controls](current-editor-controls.md) for bindings and
[editor history](editor-history.md) for undo and save behavior.

## Compare rendered images

The [fixture manifest](../tests/fixtures/rendering/realistic_visual_regression.fixtures.json)
records scene inputs, camera, lighting, comparison thresholds and reference
images by platform. The planned material grid, exposure steps, area lights,
cascade stability, Cornell lighting and two shadow blocker scenes still need
separate qualification. Check each fixture's status before counting coverage.

For the [GPU comparison](../tests/validation/visual_regression_gpu_tests.cpp),
set `CONTAINER_RUN_GPU_VISUAL_REGRESSION=1` and choose a manifest bucket with
`CONTAINER_VISUAL_REGRESSION_PLATFORM`. Use `CONTAINER_VISUAL_REGRESSION_SCENE`
to focus on one case. The harness skips planned scenes by default.
`CONTAINER_VISUAL_REGRESSION_ALLOW_MISSING_GOLDENS=1` lets a new platform
generate candidate images. Review the candidates and differences before
using `CONTAINER_VISUAL_REGRESSION_PROMOTE_GOLDENS=1` to fill missing
references or `CONTAINER_VISUAL_REGRESSION_OVERWRITE_GOLDENS=1` to replace
existing ones. Record the device, driver and revision with the comparison.

## Shader and C++ Layout Contracts

`shaders/lighting_structs.slang` and `include/Container/utility/SceneData.h`
together define GPU layout contracts. Keep field order, alignment, and array
sizes synchronized.

Shader structs duplicated across passes, such as scene `ObjectBuffer` data,
must remain compatible with the descriptor data written by C++. Prefer shared
shader includes for common logic and document any deliberate duplication.

## Commenting Guidance

Add comments where code depends on renderer conventions, Vulkan layout state, or
shader/C++ data layout coupling. Good comment targets include:

- viewport orientation and front-face assumptions
- reverse-Z depth reconstruction or comparison
- descriptor and push-constant layout coupling
- GPU-driven draw-list fallbacks
- barriers and image layout transitions
- pass dependencies in `FrameRecorder`

Avoid comments that only restate simple local code.
