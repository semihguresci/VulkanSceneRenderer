# VulkanSceneRenderer Windows x64 Preview

New packages include optional capture launchers in `tools` and a
`GFXRECONSTRUCT.md` guide. Vulkan API capture/replay requires a separate
GFXReconstruct installation and Python 3; normal rendering needs neither.

New source-built packages also include optional ray shadows:
`VulkanSceneRenderer.exe --ray-shadows soft --ray-shadow-samples 8`.
Use `--ray-shadows hard` for hard visibility, or `--no-ray-query` to force raster
shadows. The Shadows panel reports support, memory and build/query/filter
timings. Transparent receivers retain raster shadows; blended/transmissive
blockers do not cast binary ray shadows. Height-displaced meshes trigger raster
fallback.

Use `VulkanSceneRenderer.exe --screen-reflections high --display-mode lit` for
screen-space reflections in either raster engine. Add `--render-technique forward-raster`
to select Forward raster or `--screen-reflections-ray-query` to reflect off-screen
geometry on compatible devices. See the included
[reflection guide](screen-space-reflections.md) for quality settings,
diagnostics, and capture examples.

Rectangular and disk lights use LTC integration when the packaged lookup tables
are valid. Compare the integration modes from the extracted directory:

```powershell
.\VulkanSceneRenderer.exe --area-lighting ltc
.\VulkanSceneRenderer.exe --area-lighting sampled --area-light-samples 25
```

`--area-light-samples` accepts 9, 25 or 64 for sampled integration and LTC
fallback; it is independent of shadow quality and ray sample counts. Keep
`materials/ltc` beside the executable. Missing or invalid tables automatically
select sampled lighting; Lighting Settings and capture telemetry report the
effective mode and fallback reason. See the included
[LTC guide](ltc-area-lighting.md)
for approximation limits and measured GPU costs.

Try temporal anti-aliasing with `VulkanSceneRenderer.exe --taa --msaa 1 --display-mode lit`.
Use `--render-technique forward-raster` for the forward path. TAA currently
supports native-resolution rigid surfaces at 1x samples; transparent and emissive
pixels use current color. Existing MSAA remains available with `--no-taa`.

Physics-enabled packages include Jolt rigid-body simulation. Run
`VulkanSceneRenderer.exe --physics-demo` for a floor and falling boxes, or attach
bodies through **Scene Controls → Physics**. Pause, single-step and reset are
available in that panel. See [the physics guide](physics-integration.md) for
collider choices and scene support; no separate physics runtime is required.

Try diffuse irradiance probes on the Cornell sample:

```powershell
.\VulkanSceneRenderer.exe --ddgi --ddgi-origin -1.05 -.1 -1.05 --ddgi-spacing .35 .35 .35 --ddgi-counts 7 7 7
```

Lighting Settings provides live DDGI enable/pause, budgets, volume controls and
irradiance/visibility/classification/relocation views. The field supports up to
four world-space volumes and needs ray-query support; unsupported devices retain
raster lighting and report the fallback. Coarse grids can leak light through
thin walls. See the included [probe guide](ddgi-probe-foundation.md) for limits,
controls and validation commands. All compiled probe and fallback shaders are
included; no capture SDK or additional runtime is needed.

From the extracted directory, this reproducible motion capture also works without
build tools:

```powershell
.\VulkanSceneRenderer.exe --hidden --no-ui --no-validation --taa --model models/validation/taa_scene.gltf --width 640 --height 360 --capture-sequence models/validation/taa_object.json --screenshot motion.png --fixed-dt 0.016666667
```

Selected frames produce PNGs and effective-setting/timing JSON sidecars. Debug
views include `taa-velocity`, `taa-age`, `taa-rejection`, `taa-blend`, and
`taa-reactive` through `--display-mode`.

Extract the entire ZIP before starting `VulkanSceneRenderer.exe`. Keep the DLLs,
`spv_shaders`, `materials`, `models`, and `hdr` folders beside the executable.

You need Windows 10 or 11 x64, a GPU with a Vulkan 1.4 driver, and the latest
Microsoft Visual C++ v14 Redistributable (x64):
https://aka.ms/vc14/vc_redist.x64.exe

Visual Studio, the Vulkan SDK, Python, and Slang are not required to run this
package. Install the Vulkan SDK only if you want optional `--validation` checks.
Update your GPU driver if startup reports missing Vulkan features. If Windows
reports missing `MSVCP140.dll` or `VCRUNTIME140.dll`, install the redistributable.
The application is unsigned; Windows may display a download warning.

Double-click the executable to open the Cornell box local-light sample.
From PowerShell in the extracted folder:

```powershell
.\VulkanSceneRenderer.exe
.\VulkanSceneRenderer.exe --model "C:\Models\scene.glb"
.\VulkanSceneRenderer.exe --render-technique forward-raster --msaa 4
.\VulkanSceneRenderer.exe --model models/validation/open_shadow_wall_blocker.gltf
```

For `.gltf` input, retain referenced textures and binary buffers. BIM and USD
files can be opened with `--model` or `--bim-model`. Large external model
collections shown in the project gallery are not included in this package.
The renderer performs startup checks for its required Vulkan 1.4 features;
the API version alone does not guarantee that a device supports every feature.

In **Scene Controls**, use **Go to → Rendering / display / overlays** to find
**Rendering Engine** and choose **Vulkan ray tracing**. You can also launch it
from PowerShell.

```powershell
.\VulkanSceneRenderer.exe --render-technique ray-tracing
```

**Vulkan ray tracing** uses `VK_KHR_ray_tracing_pipeline`. **Path tracing** uses
`VK_KHR_ray_query`. Both modes progressively accumulate samples and require
GPU and driver support for their respective extensions. The native pipeline can
run with `--no-ray-query` and can take a few minutes to compile on first use.
[Ray tracing and path tracing controls](reference-path-tracing.md#native-vulkan-ray-tracing-pipeline)

This is a preview for testing. Report bugs with the version and source commit
from `build-info.json`, your GPU and driver version, launch arguments, and any
console output or screenshot:
https://github.com/semihguresci/VulkanSceneRenderer/issues

The repository is MIT licensed. Dependency licenses are in
`THIRD_PARTY_LICENSES`; see `THIRD_PARTY_NOTICES.md` for asset attribution.
