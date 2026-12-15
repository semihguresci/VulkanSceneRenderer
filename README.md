# VulkanSceneRenderer

A C++23 scene renderer and editor built on Vulkan 1.4, with forward and deferred
PBR rendering, native Vulkan ray tracing, progressive path tracing, and
glTF/GLB and IFC/IFCX loading.
Inspect complex scenes, edit materials and transforms, play animation, and save
portable glTF or GLB assets.

Browse the [illustrated workflow guides](docs/README.md) or check the
[capability map](docs/capabilities.md) for supported APIs, tested
configurations and the contents of published previews.

## Editor workspace

![Path-traced Tekla House with floor-plan linework and docked Scene Controls](docs/images/readme/editor-docked.png)

The Dear ImGui workspace lets you dock Scene Controls, Folder Assets, telemetry,
and robot tools around the viewport. Drag a panel tab to rearrange it. Use
**View → Reset workspace layout** to return to the default arrangement.

Use **File → Open file…** to pick a model or **File → Open folder…** to scan a
folder and its subfolders. Filter the results in **Folder Assets**, then open a
model or merge a glTF or GLB into the current glTF scene. **File → Open by path…**
is also available.

Select a glTF surface and open **Material** in Scene Controls. Drag the metallic
and roughness sliders to preview changes, or Ctrl+click a slider to enter an
exact value. Releasing a drag records one undo step. The inspector groups the
core factors, texture bindings, and advanced shading controls. [Editor controls](docs/current-editor-controls.md)

## Gallery

Six native 1920 × 1080 renders from VulkanSceneRenderer. Sponza and the BIM
views use path tracing with 512 samples and OptiX display denoising; A Beautiful
Game uses forward PBR with TAA, two studio area lights and its original 2K textures. See the
[model credits and capture notes](docs/images/readme/README.md) for sources,
licenses, scene preparation and reproducible settings.

![Sponza](docs/images/readme/sponza-daylight.jpg)

**Sponza — daylight courtyard, 262,267 triangles**

| Sponza — opposite courtyard | A Beautiful Game — 1.5 million triangles |
| --- | --- |
| ![Sponza](docs/images/readme/sponza-arcade.jpg) | ![A Beautiful Game](docs/images/readme/a-beautiful-game.jpg) |

| A Beautiful Game — material detail | Tekla House — native STEP IFC, 10,042 represented products |
| --- | --- |
| ![A Beautiful Game](docs/images/readme/a-beautiful-game-detail.jpg) | ![Tekla House](docs/images/readme/bim-tekla-native-ifc.jpg) |

![Tekla House structural detail](docs/images/readme/bim-tekla-detail.jpg)

**Tekla House — structural detail from the full native IFC model**

### BIM plans and elevations

![Ray-traced pavilion cutaway with floor-plan linework at the source storey heights](docs/images/readme/bim-section-ray.png)

The pavilion cutaway uses native Vulkan ray tracing and draws the plans at their
source storey heights. The path-traced orthographic views show the plan from
above and the service room from the front, with cyan plumbing and amber
electrical centerlines at their modeled heights. All three viewport captures are
1920 × 1200 with OptiX denoising.

| Orthographic floor plan | Orthographic service elevation |
| --- | --- |
| ![Path-traced orthographic plan through the pavilion's upper storey](docs/images/readme/bim-level-plan-path.png) | ![Path-traced service-room elevation with cyan water and amber electrical centerlines](docs/images/readme/bim-services-elevation-path.png) |

[BIM capture settings and sample models](docs/images/readme/README.md#traced-bim-plans-and-elevations)

### Belval district in 3D

The 1.5 × 1.5 km Belval workspace places the IFC entrance design in its
surrounding district with surveyed LiDAR terrain, draped aerial imagery, and
816 selectable buildings. It keeps a 0.5 m elevation grid around the campus.
The textured aerial model shows about 2.1 km across, including the former
steelworks, neighbouring streets, and ponds.

| Path-traced BIM and terrain | Textured aerial photomesh |
| --- | --- |
| ![Belval campus and district with selectable buildings over LiDAR terrain and aerial imagery](docs/images/readme/belval-district-path-traced.jpg) | ![Textured aerial 3D map of the Belval campus and former steelworks](docs/images/readme/belval-aerial-photomesh.jpg) |

[Open or reproduce the offline Belval 3D map](docs/belval-district-map.md)

| [Campus and steelworks](docs/belval-district-map.md#walk-through-the-campus) | [Street view toward the tower](docs/images/belval/tower.png) |
| --- | --- |
| ![The Belval furnaces, red façades and campus roofs in an oblique view](docs/images/belval/overview.png) | ![The red tower framed by textured façades at pedestrian height](docs/images/belval/tower.png) |

The street views use the original aerial survey textures on 6.19 million
triangles. For terrain review, the [Gaussian flight](docs/gaussian-tile-manifest.md#reproduce-the-belval-flight)
streams a separate 0.5 m ground layer with 8,736,795 full-resolution splats.

## Rendering and scene tools

- **Lighting:** HDR environments, directional and local lights, LTC area lights,
  shadow maps, optional ray-query shadows and dynamic diffuse GI.
- **Rendering:** forward and deferred raster, transparency, GPU culling, MSAA,
  TAA, and optional FSR or DLSS Super Resolution. Progressive reference path
  tracing provides sample diagnostics, scene-linear EXR output, and optional
  display denoising with OptiX or DLSS Ray Reconstruction.
- **Editing:** hierarchy and transform tools, material and texture editing,
  animation playback, authored cameras, undo/redo, glTF merging and portable
  glTF/GLB saving.
  [Collect Project](docs/collect-project.md) gathers a saved review, local models,
  textures, BCF references and optional recordings into a verifiable folder.
- **BIM:** native STEP IFC, IFCX and dotBIM loading, element/property inspection,
  spatial browsing, clipping, measurement, schedules and coordination tools.
  [IFC quantity takeoff](docs/ifc-quantity-takeoff.md) traces authored totals
  to individual products and exports CSV and JSON reports.
  [IDS validation](docs/bim-ids-validation.md#check-a-two-metre-wall)
  checks numeric requirements across IFC units and exports failed elements as BCF viewpoints.
- **Inspection:** material, normal, depth and lighting views; renderer telemetry;
  shader reload; display grading; viewport PNG and raw scene-linear EXR export.

The runtime requires a Vulkan 1.4 GPU and driver. Ray queries, reconstruction and
denoising depend on hardware and enabled build options; the application reports
availability and supported fallbacks. Physics, OpenVDB/NanoVDB tools and the
TinyUSDZ importer are optional integrations. USD format coverage depends on that
importer: builds without it retain a limited ASCII USD/USDA and stored text-root
USDZ fallback. See [build options](docs/build-and-test.md) and
[IFC coverage](docs/ifc-import.md) for limits.

The headless `BimRoboticsUsd` tool exports BIM geometry, semantic IDs and
collision proxies as a metre-based OpenUSD stage. [Robotics OpenUSD export](docs/robotics-openusd.md)

The dockable Robot Sensors panel shows live RGB, depth, LiDAR, and robot motion
alongside the BIM rendering view. [Run the live sensor demo](docs/bim-live-robot-sensors.md)

![Path-traced inspection room beside live RGB and depth in the docked Robot Sensors panel](docs/images/readme/robot-sensors-docked.png)

The optional ROS 2 adapter connects the headless BIM simulator to Nav2 and
publishes calibrated RGB-D, odometry, and simulated time. [ROS 2 Jazzy bridge](docs/bim-ros2-bridge.md)

Use **Scene Controls → Go to**, **Selection**, or **Material** to find a tool.
The [current editor controls guide](docs/current-editor-controls.md) describes
the available workflows. Rendering uses dynamic rendering and synchronization2,
Vulkan-Hpp RAII, VMA allocations, and Slang shaders compiled to SPIR-V 1.6.
See [the architecture](docs/architecture.md#vulkan-14-rendering) for the frame
flow and ownership model.

## Build and run

For project persistence, dataset tools and robotics libraries on a machine
without a graphics SDK, use the [CPU component build](docs/build-and-test.md#cpu-components).
To link those operations into a C++ application, see the
[installed CPU SDK and example](docs/cpu-sdk.md).

To render indexed meshes into RGBA images from a C++ application, use the
[offscreen scene runtime and example](docs/build-and-test.md#offscreen-scene-runtime).
The shared library owns its Vulkan device and runs without a window, GLFW
or Dear ImGui. Its first public pass shows opaque objects in diagnostic colors.

Use a Visual Studio Developer Command Prompt with CMake, Ninja, the Vulkan 1.4
SDK and `VCPKG_ROOT` set to your vcpkg checkout:

```powershell
cmake --preset windows-release
cmake --build out/build/windows-release --target VulkanSceneRenderer --config Release
.\out\build\windows-release\VulkanSceneRenderer.exe --model "C:\Models\scene.glb"
```

Keep the complete supplied asset folders, including external buffers and
textures beside `.gltf` inputs. Load an IFC or IFCX model directly:

```powershell
.\out\build\windows-release\VulkanSceneRenderer.exe --model "C:\Models\building.ifc"
```

Forward and Deferred raster can also display GraphDeco PLY and uncompressed
glTF Gaussian splats alongside meshes and BIM. [Gaussian splat import](docs/gaussian-splats.md)

In **Scene Controls**, use **Go to → Rendering / display / overlays** to find the
**Rendering Engine** picker. Choose **Vulkan ray tracing** for the native
`VK_KHR_ray_tracing_pipeline` backend or **Path tracing** for inline Vulkan ray
queries. Both modes progressively accumulate samples. The first native pipeline
compile can take a few minutes. [Ray tracing and path tracing controls](docs/reference-path-tracing.md#native-vulkan-ray-tracing-pipeline)

Try raster TAA with `--taa --msaa 1`. Lighting controls expose environment,
directional and area-light settings. `Bounce Intensity` is an artistic fill
approximation. Set it to zero when inspecting direct-light occlusion.

By default the renderer prepares glTF textures on demand without an aggregate
size cap. Use `--texture-memory-mb 2048` to limit decoded textures to 2 GiB
per load, or `--texture-memory-mb 0` to restore the default. CPU memory,
per-image decoder limits, device capabilities and available Vulkan memory
still apply. Geometry, mipmaps and render targets share that GPU memory.

```powershell
ctest --test-dir out/build/windows-release --output-on-failure
```

[Build and Test](docs/build-and-test.md) covers exact dependency selection,
optional backends, Linux presets, validation and Windows packaging. Keep local
toolchain paths in an untracked `CMakeUserPresets.json`.

## Published Windows preview

The gallery and features above describe the current source branch. The
[v0.2.0 TAA preview](https://github.com/semihguresci/VulkanSceneRenderer/releases/tag/v0.2.0-taa-preview)
is an **older published prerelease** for testing and feedback; it does not
contain all current branch features. New local validation builds are not a
published release.

Download `VulkanSceneRenderer-0.2.0-taa-preview-windows-x64.zip` under **Assets**.
Extract the entire archive and keep its DLLs and asset folders beside the
executable. It includes precompiled shaders, local sample scenes and the default
HDR environment; Visual Studio, the Vulkan SDK, Slang and Python are not needed
to run that package.

Requirements are Windows 10/11 x64, a Vulkan 1.4 GPU and current driver, and the
[Microsoft Visual C++ v14 Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe).
The renderer checks required Vulkan features at startup. The executable is
unsigned; verify the archive against the release's `SHA256SUMS.txt` using
`Get-FileHash`.

```powershell
.\VulkanSceneRenderer.exe --taa --msaa 1 --display-mode lit
.\VulkanSceneRenderer.exe --model "C:\Models\scene.glb"
```

See the preview's [TAA results and limits](docs/taa-validation.md). Report issues
with the build/release identity, GPU, driver, launch command and console output.

## BIM robotics preview

Record a synchronized RGB-D dataset on Windows or drive the simulated robot
through a BIM doorway with Jazzy Nav2 on Ubuntu. The preview guide links the
workflow downloads, clean-install recipes, and measured results. [BIM robotics preview builds and evidence](docs/bim-robotics-preview-release.md)

## Documentation

| Topic | Guides |
| --- | --- |
| Start here | [Editor controls](docs/current-editor-controls.md), [Build and test](docs/build-and-test.md), [Architecture](docs/architecture.md), [Project overview](docs/project-overview.md) |
| Rendering | [Reference path tracing](docs/reference-path-tracing.md), [Screen-space reflections](docs/screen-space-reflections.md), [Ray-query shadows](docs/ray-query-rendering.md), [Diffuse GI](docs/ddgi-probe-foundation.md), [LTC area lights](docs/ltc-area-lighting.md), [MSAA](docs/msaa.md), [TAA](docs/temporal-rendering.md) |
| Reconstruction and images | [FSR](docs/fsr-upscaling.md), [DLSS](docs/dlss-upscaling.md), [Display grading and image export](docs/display-and-image-export.md), [Telemetry](docs/renderer-telemetry.md), [GFXReconstruct](docs/gfxreconstruct.md) |
| glTF scenes | [Capabilities](docs/gltf-capabilities.md), [Scene export](docs/gltf-scene-export.md), [Edit history](docs/editor-history.md), [Animation](docs/gltf-animation.md), [Camera authoring](docs/gltf-camera-authoring.md), [Skin/morph deformation](docs/gltf-deformation.md) |
| Materials and assets | [Extended materials](docs/gltf-extended-materials.md), [Texture data](docs/texture-image-data.md), [Instancing](docs/gltf-instancing.md), [Material variants](docs/gltf-material-variants.md), [Interactivity](docs/gltf-interactivity.md) |
| BIM and optional tools | [IFC import](docs/ifc-import.md), [BIM performance](docs/bim-performance.md), [Physics](docs/physics-integration.md), [BIM navigation training](docs/bim-navigation-training.md), [OpenVDB](docs/openvdb.md), [OpenVDB feature status](docs/openvdb-feature-status.md) |
| Model coordination and sensors | [Coordination, survey, sensor and rendering replays](docs/model-coordination-replay.md) |
| Site review | [Belval entrance section](docs/belval-site-section.md), [Belval district 3D map](docs/belval-district-map.md) |
| Development | [Development guide](docs/development-guide.md), [Coordinate conventions](docs/coordinate-conventions.md), [Model-loading validation](docs/model-loading-validation.md), [Third-party notices](docs/third-party-notices.md) |

The CMake project is `VulkanSceneRenderer`; public headers and source namespaces
retain `include/Container` and `container::`.
