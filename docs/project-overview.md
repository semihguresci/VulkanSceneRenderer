# Project Overview

VulkanSceneRenderer is a C++23 editor for glTF scenes, BIM coordination,
surveyed sites and robot camera simulation. Start with the
[workflow index](README.md) or [build the desktop app](build-and-test.md).

![Tekla House in the docked workspace, with IFC floor lines drawn at the model elevations](images/readme/editor-docked.png)

In this path-traced view, the colored lines follow the IFC floor levels.
Open [Scene Controls](current-editor-controls.md) to switch renderers.
Move the camera to compare the same levels from above or from the side.

## What to try

| [Inspect a building section](images/readme/README.md#traced-bim-plans-and-elevations) | [Review ground coverage](scan-to-bim-replay.md#move-and-inspect-the-workspace) |
| --- | --- |
| ![Vertical cut through the pavilion and its teal storey lines](images/readme/bim-section-ray.png) | ![Surveyed terrain below separate white IFC building shells in Belval](images/gaussian/district-visible.png) |
| Follow the cut through the slabs. The plan lines preserve the authored storey elevations. | Hide the Gaussian capture to separate the surveyed surface from the building shells. For textured elevations, [walk through the campus](belval-district-map.md#walk-through-the-campus). |

Use [Save As](gltf-scene-export.md) for glTF content edits. Save a
[review project](review-project-format.md) to preserve viewpoints,
measurements, notes and the links to the source assets.

## Features

- Vulkan renderer using GLFW, Vulkan Memory Allocator, and Slang shaders
  compiled to SPIR-V.
- glTF scene loading with generated local test assets and optional Khronos
  glTF sample models.
- Sidecar loading for `.bim`, STEP IFC tessellation and swept-solid samples,
  IFC5 IFCX JSON meshes, USD/USDA/USDC/USDZ mesh content, and glTF/GLB
  fallback content through a dedicated BIM render path.
- Forward and deferred rasterization, order-independent transparency,
  [Vulkan ray tracing and progressive path tracing](reference-path-tracing.md).
- PBR material support, normal maps, alpha masks, emissive textures, and
  MaterialX integration.
- Reverse-Z depth, negative-height scene viewports, cascaded shadows, tiled
  point lighting, GTAO, bloom, and HDR environment loading.
- GPU frustum and occlusion culling with indirect draw paths.
- Render graph scheduling for frame passes and an EnTT-backed ECS bridge for
  renderables, active camera data, and point-light queries.
- Separate BIM depth and G-buffer passes that write into the existing scene
  depth and deferred lighting inputs without merging BIM geometry into the main
  glTF scene buffers.
- Debug views for wireframe, normals, geometry, light volumes, depth, cascades,
  tiled lighting, and post-process output.

## Repository Layout

- `include/Container/` - public headers for app, renderer, scene, ECS,
  geometry, and utility systems.
- `src/` - implementation split into renderer, geometry, utility, ECS, and app
  libraries.
- `shaders/` - Slang shader sources and shared shader includes.
- `materials/`, `models/`, `hdr/` - runtime assets and source assets copied,
  generated, or downloaded by CMake.
- `cmake/` - dependency grouping, shader compilation, model generation, and
  asset-copy targets.
- `docs/` - illustrated workflows, architecture, reference formats and validation results.
- `tests/` - CTest/GTest test targets.

## Naming

The repository identity and CMake targets use `VulkanSceneRenderer`. Existing
include paths and namespaces still use `Container` / `container::`; treat those
as stable code API names unless a deliberate API-wide rename is planned.
