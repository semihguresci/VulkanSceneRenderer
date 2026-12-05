# VulkanSceneRenderer Windows x64 Preview

## Install or extract

The Windows package includes the renderer, `ContainerCapture.exe`, and a
calibrated dataset example under `examples/dataset`. Use Windows 10 or 11 x64,
a GPU driver that exposes Vulkan 1.4 and the required device features, and the
[Microsoft Visual C++ v14 Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe).
If `build-info.json` records `portable_vulkan_loader: false`, install a system
Vulkan loader that supports Vulkan 1.4. For an offline machine, bring the
required runtime installers with the package and install them before starting.
Python 3.10 or newer is needed for the optional COCO and YOLO export. Dataset capture and
review use the packaged executables. Optional video playback and export
use the FFmpeg DLLs supplied with media-enabled packages. Visual Studio,
vcpkg, Slang, and Inno Setup are build-machine tools. The optional
`--validation` mode uses installed Vulkan validation layers.

Check the download with `Get-FileHash -Algorithm SHA256` and compare the
result with the supplied checksum file. Windows may show a download warning
because the package is unsigned.

- **ZIP**. Extract the entire archive into a fresh directory. Keep the DLLs,
  `spv_shaders`, `materials`, `models`, and `hdr` beside the executables.
- **Installer**. Run the release `-setup.exe` if supplied. Setup installs
  for the current Windows user and defaults to
  `%LOCALAPPDATA%/Programs/VulkanSceneRenderer`. Choose a new or empty
  folder for the first install. The Start menu group includes the renderer
  and this guide.

Store recipes, input assets, and capture outputs in a separate project
folder. Close the renderer and finish capture jobs before upgrading.
Run the newer installer against the registered application directory. During
an upgrade, Setup removes previously packaged DLLs and compiled shaders that
the new version omits when the installed bytes still match the old package.
When upgrading from the robotics preview to the ordinary package, Setup
also removes omitted preview tools, the preview guide, and the example IFC
when their installed bytes match the previous package inventory. Edited
preview files that remain in the application folder survive uninstalling the
ordinary package. If the uninstaller cannot restore a file to its original
path, it reports the folder where the file was preserved.
During a robotics preview upgrade, Setup stops if an incoming preview file
would replace a file whose contents do not match the previous package inventory.
The error names the file. Move it to your project folder before trying again.
Use **Settings → Apps → Installed apps → VulkanSceneRenderer → Uninstall**
to remove the application. For a portable upgrade, extract the newer ZIP
into a separate folder and open your existing project from there.

## Capture and review a dataset

Run these commands from the installed or extracted package folder. They
copy the example to a fresh project under your user profile. The example
records a red drive plate, a cyan mount plate, and a nearer unlabelled
occluder in a single calibrated 128 × 96 frame.

```powershell
$runtime = (Get-Location).Path
$capture = Join-Path $runtime 'ContainerCapture.exe'
$renderer = Join-Path $runtime 'VulkanSceneRenderer.exe'
$project = Join-Path $env:USERPROFILE "VulkanSceneRenderer-dataset-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $project | Out-Null
Copy-Item -LiteralPath (Join-Path $runtime 'examples/dataset') -Destination $project -Recurse
$recipe = Join-Path $project 'dataset/capture.json'
$batch = Join-Path $project 'capture'

& $capture diagnose --output (Join-Path $project 'diagnostics.json') `
  --recipe $recipe --dataset-output $batch
& $capture validate $recipe
& $capture run $recipe --output $batch
& $capture inspect $batch --samples
& $capture sample $batch 'assembly:0'
$sample = Join-Path $batch 'samples/source-assembly/00000000'
& $renderer --review-dataset $sample
```

`validate` prints the batch plan and identities of the input assets and
renderer. `run` captures offscreen by default. `inspect` shows the saved
batch status and the committed sample path. The sample contains
`dataset.json`, `labels.json`, frame calibration, and a scene-linear EXR
with RGB, axial depth in metres, world normals, and exact 32-bit class and
instance IDs.

The renderer opens **Dataset Review** at the sample directory containing
`dataset.json`. To open a sample manually, choose **View → Dataset Review**
and select that same directory. Choose RGB, Depth, Class ID, Instance ID,
or Normals. Use **Pixel probe** to inspect the aligned channels. The
unlabelled plate has valid depth and zero IDs.

To export the displayed RGB image as PNG plus COCO masks and boxes and
YOLO detection labels, run the bundled Python exporter:

```powershell
$annotations = Join-Path $project 'annotations'
python -B (Join-Path $runtime 'tools/export_sensor_annotations.py') `
  --dataset $sample --output $annotations
& $renderer --review-dataset $sample --review-annotations $annotations
```

Pass the annotations directory exported from that sample and enable
**Masks** or **Boxes**. In an open **Dataset Review** panel, use **Load
export** to open the export. Startup review uses the editor UI. The
bundled example, export, and review run offline once the prerequisites
are in place. The package includes the dataset guides below. Links to source
code and benchmark evidence open the package's revision on GitHub.
[Sensor-camera datasets](docs/sensor-camera-datasets.md) · [Annotation export](docs/sensor-annotation-export.md)

The bundled example uses the repository's MIT license. The batch plan
identifies source files by hash. External assets retain their source
license terms.

## Replay the bundled recipe

After the first capture completes, use the same PowerShell session to copy
the recipe and its input files to a separate project and capture into a
fresh batch directory.

```powershell
$replayProject = Join-Path $project "replay-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $replayProject -ErrorAction Stop | Out-Null
Copy-Item -LiteralPath (Split-Path -Parent $recipe) -Destination $replayProject -Recurse -ErrorAction Stop
$replayRecipe = Join-Path $replayProject 'dataset/capture.json'
$replayBatch = Join-Path $replayProject 'capture'

& $capture run $replayRecipe --output $replayBatch
if ($LASTEXITCODE -ne 0) { throw 'The replay capture failed.' }

$originalReceipt = & $capture sample $batch 'assembly:0'
if ($LASTEXITCODE -ne 0) { throw 'The original sample could not be verified.' }
$replayReceipt = & $capture sample $replayBatch 'assembly:0'
if ($LASTEXITCODE -ne 0) { throw 'The replayed sample could not be verified.' }
if (($originalReceipt -join "`n") -cne ($replayReceipt -join "`n")) {
    throw 'The replayed sample differs from the original.'
}

$replaySample = Join-Path $replayBatch 'samples/source-assembly/00000000'
```

`sample` verifies the saved file hashes before printing each receipt. Use
the same renderer and Vulkan device for the comparison. To review or export
the replayed frame, use `$replaySample` as the dataset path and choose a new
annotation export directory.

## Replay an equipment outage

The package includes `BimRoboticsTwin.exe` and a doorway with two equipment
channels. Use the [offline equipment example](examples/equipment/README.md)
to record the supplied readings, inspect the outage and recovery, and open the
replay in the editor. The example runs without a broker or Python.

## Check capture readiness

```text
ContainerCapture diagnose --output REPORT.json [--recipe RECIPE] [--dataset-output DIRECTORY] [--renderer FILE]
```

Use a new report filename under an existing writable parent. The command
records the capture CLI and renderer identities, the Vulkan device and
driver, and offscreen deferred raster readiness. Pass `--recipe` to validate
a version 1 capture recipe. Pass `--dataset-output` with a fresh batch path
to check whether its existing parent permits directory creation and file
publication. The check leaves the requested batch path untouched.

An exit code of `0` means the probe and requested checks passed. An exit
code of `1` indicates a failed check or an invalid invocation. A written
report identifies the failed check and gives a corrective action.
`captureApp.packageManifest` and `renderer.packageManifest` describe the
`build-info.json` beside each executable. If the file exists but cannot be
read or parsed as a package manifest, restore the complete matching package.
A damaged renderer manifest produces `invalid-package-manifest` before the
native probe. A development runtime can report `not-present` and still run
its native checks.
`startup-failed` indicates a Windows DLL or executable startup failure. It
includes the Windows exit status. Restore the complete Windows x64 package
and check the installed runtimes. `unsupported-loader` reports the required
and detected Vulkan loader versions when the version query succeeds. Use the
loader supplied with the package or update the installed Vulkan runtime.
`unsupported-device` points to a Vulkan driver or device capability failure.
`missing-runtime-dlls` and `invalid-runtime-dlls` list packaged DLLs that are
missing or fail verification in `renderer.runtimeDllInventory`. Restore the
matching package before launching the renderer. The bundled Vulkan loader is
checked when it is listed in the package inventory. For a system-loader
package, `unexpected-vulkan-loader` reports an app-local `vulkan-1.dll`.
Extract or reinstall the system-loader package into a fresh folder.
`missing-shaders` and `invalid-shaders` list the
affected files in `shaderInventory`. Restore `spv_shaders` from the matching
package. `mismatched-build` identifies a difference between the package's
recorded source revision or configuration and the renderer's embedded build.
`mismatched-executable` identifies renderer bytes that differ from the
package inventory. Check `captureApp.executableInventory` for the capture CLI
checksum. Reinstall or extract the complete matching package if either
executable fails its inventory check. The output status
`unwritable` identifies a problem with the
requested dataset path or its parent.
`--renderer` selects an explicit renderer executable from the matching
runtime. For a windowed capture on a desktop, use `--windowed` consistently
with `validate` and `run` or `resume`.

## Renderer examples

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

Double-click the executable to open the Cornell box local-light sample.
From PowerShell in the runtime folder:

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
`THIRD_PARTY_LICENSES`. Media-enabled packages include the FFmpeg
distribution notices and corresponding source in
`THIRD_PARTY_LICENSES/ffmpeg/`. See `THIRD_PARTY_NOTICES.md` for
dependency details and asset attribution.
