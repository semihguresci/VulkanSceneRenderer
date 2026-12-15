# Gaussian splats

Open a supported PLY, SPZ, glTF, or GLB through **File → Open file…** or pass it
to `--model`. Choose **Forward raster** or **Deferred raster**. A glTF
scene can contain both triangle meshes and Gaussian splats. An auxiliary
IFC, IFCX, or BIM model can share the viewport.

```powershell
.\VulkanSceneRenderer.exe --model "C:\Scans\room.ply" --bim-model "C:\BIM\room.ifc"
```

Select a splat's node in the **Scene Hierarchy** to inspect or frame it.
The visibility control applies to the whole node and its children. The
bounds include the ellipses out to three standard deviations.

Use [surveyed neural site captures](neural-site-captures.md) to place a
PLY or SPZ scan at verified coordinates alongside IFC and terrain.

| IFC buildings alone | Same viewpoint with terrain splats |
| --- | --- |
| ![Belval building shells with the capture hidden](images/gaussian/district-hidden.png) | ![Roads and surveyed ground visible under the same building shells](images/gaussian/district-visible.png) |

In the [Belval replay](gaussian-tile-manifest.md#reproduce-the-belval-flight),
the splats carry surveyed or interpolated terrain heights and orthophoto colors. Toggle the
capture to see roads, vegetation and parking areas appear under the IFC
geometry. The [street views](belval-district-map.md#walk-through-the-campus)
use a separate textured triangle mesh for the façades.

## File formats

- GraphDeco 3DGS PLY 1.0 with a vertex table in binary little-endian or
  ASCII. The position is XYZ in the asset's coordinate system. The
  loader expands the logged scales, converts logit opacity, and reads the
  WXYZ rotation and channel-major spherical harmonics. It uses the sRGB
  display color space for this profile.
- Uncompressed `KHR_gaussian_splatting` ellipse primitives in glTF 2.0
  and GLB. The loader reads linear scale and opacity, XYZW rotation,
  `srgb_rec709_display` or `lin_rec709_display`, and the glTF node
  transforms. It supports the extension's float and normalized attribute
  encodings.
- Standalone Niantic SPZ versions 2 and 3 (gzip) and version 4 (Zstandard).
  The default Right–Up–Back coordinates and original position units carry
  into the editor scene. The decoder expands the logged scales, reconstructs
  unit quaternions and interprets the spherical harmonics in sRGB/Rec.709
  display space. It reports unsupported versions and vendor extensions,
  including coordinate-system overrides. The SPZ antialias training flag
  leaves the editor's pixel footprint setting under user control.
- The supported profiles retain all RGB coefficients for spherical harmonic
  degrees 0–3. Each splat stores 1, 4, 9, or 16 RGB coefficients.

Local GPU imports check the packed data, decoded field layout and actual
Vulkan buffer requirements. Position and appearance data use separate
buffers. The pass splits large draws so shader offsets stay representable.
The standalone SPZ decoder retains a 512 MiB default for packed and decoded
storage and a 64 MiB Zstandard history limit. The importer checks stream
sizes and integrity before publication. [Niantic SPZ format](https://github.com/nianticlabs/spz)

The raster path depth-tests splats against opaque geometry. The transparent
resolve orders overlapping splat footprints and preserves the authored
transfer curve for sRGB splat compositing. The shared OIT node pool
[grows with available device memory](gaussian-tile-manifest.md#use-in-an-ifc-workspace).
The resolve retains up to 64 layers per pixel sample. Active volume passes convert
individual splat layers to linear color as part of media integration.
Viewport exposure and tone mapping apply to the combined image.

## Pixel footprint filtering

Set **Splat footprint filter** in **Scene Controls** to **Pixel footprint** for
fine or distant splats. **Off** is the default and preserves the original
projected footprint. Both raster engines use the same filter, including with
MSAA.

```powershell
.\VulkanSceneRenderer.exe --model "C:\Scans\room.ply" --gaussian-splat-filter pixel
```

The pixel mode adds `0.1 px²` to each eigenvalue of the projected covariance.
It scales peak opacity by `sqrt((λ₁ / (λ₁ + 0.1)) × (λ₂ / (λ₂ + 0.1)))` to
preserve the integrated opacity of an isolated splat. The eigenvectors keep
their orientation. A footprint approaching zero area also approaches zero
contribution. Degenerate or nonfinite footprints are skipped. The calculation
uses the current scene render target's pixel extent. Resizing or changing
display scale updates the projection when the framebuffer size changes. With
internal-resolution upscaling, the filter uses render pixels before upscaling.
[Mip-Splatting, sections 5.2 and 6.1](https://arxiv.org/html/2311.16493#S5.SS2)

The filter approximates pixel integration during rendering. Blending crowded
splats is nonlinear, so their combined brightness can still change. Fine
silhouettes can soften, and a larger footprint can consume more transparency
nodes. The asset supplies the original 3D covariance and appearance.

For capture replay, set `"gaussianSplatFilter": "pixel"` or `"off"` in a frame
event. Telemetry records the selection as `gaussianSplats.footprintFilter` when
a splat asset is loaded. Image receipts record the same field for frames with
raster splats.

## Duplicate and save

Select a splat node or its parent in **Scene Hierarchy** and use
**Duplicate subtree**. Both placements reference the same immutable splat
data and have independent node transforms and visibility. Undo and Redo
restore the placement bindings together with the hierarchy.

Use **Save As** for a portable `.glb` or `.gltf` scene. A GLB stores its
resources in one file. Keep the generated `.bin` beside its `.gltf` when
moving a text glTF export. The saved scene contains the splats and any
primary-scene triangles. A mixed source mesh keeps its splats and editable
triangle children in the same subtree.
Reopen the export to recover it independently of the original PLY, SPZ,
glTF or GLB. The CLI supports the same export with `--save-scene PATH`.

Export writes uncompressed Float32 splat positions, XYZW rotations, linear
scales, opacity, and spherical harmonic coefficients in
`KHR_gaussian_splatting` point primitives. It retains each field's color
space and the decoded source appearance. Quantization from the source file
carries through the round trip. Unsupported placements such as a sheared or
reflected splat transform fail before a portable file is published.

[Khronos Gaussian Splatting extension](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_gaussian_splatting/README.md)

## Validation

`gaussian_splat_asset_tests` and `spz_gaussian_splat_tests` check import and
malformed payloads. `gltf_scene_export_tests` checks portable GLB and glTF
round trips and rejection before file replacement.
`tests/validation/gaussian_splats_runtime_regression.py` checks
the assets in both raster engines, including the projected footprint, camera
orbit, depth occlusion, and capture. The runtime regression reports splat
buffer bytes and raster pass timing for the two generated scan sizes.

Use `--suite portable` with the same runtime script to check the SPZ fixture.
It exercises rejected imports, duplicate residency, independent transforms,
Undo and Redo, raw Float32 output, and reopen from a new directory. The
fixture round trip permits a maximum absolute attribute error of 0.000002
and a maximum linear EXR channel difference of 0.0003. Its JSON receipt
records disk sizes and renderer process wall times for the captured runs.

### Footprint filter comparison

```powershell
$env:CONTAINER_RUN_GPU_GAUSSIAN_SPLATS = '1'
$env:OPENCV_IO_ENABLE_OPENEXR = '1'
python -B tests/validation/gaussian_splats_runtime_regression.py `
    --renderer out/build/windows-release/VulkanSceneRenderer.exe `
    --validation-layer "$env:VULKAN_SDK/Bin" --output out/splat-footprint --suite footprint
```

The test repeats nine camera poses at 192 × 144 and 256 × 192. At each pose it
compares linear EXRs with a box average of an unfiltered image rendered at
four times the width and height. The report measures errors in the change
between consecutive frames, integrated luminance, silhouette spread, and GPU
timings for splat gathering and transparency resolve. The magnified silhouette
comparison shows the edge softening on a deliberately thin splat.

A Release run on the GeForce RTX 2080 SUPER with Vulkan synchronization
validation yielded identical Forward and Deferred EXRs for both modes. GPU
timings are medians of nine captured poses for the 495-splat fixture.

| Render extent | Mean frame-to-frame luminance error, Off → Pixel | Worst integrated luminance error, Pixel | Forward splat gather, Off → Pixel | Deferred splat gather, Off → Pixel |
| --- | --- | --- | --- | --- |
| 192 × 144 | 0.01162 → 0.00154 (87% lower) | 0.42% | 0.020 → 0.031 ms | 0.022 → 0.033 ms |
| 256 × 192 | 0.00840 → 0.00122 (86% lower) | 0.16% | 0.033 → 0.044 ms | 0.033 → 0.045 ms |

Median transparency resolve time was 0.023–0.025 ms across these runs. At
192 × 144 the filtered silhouette added 0.235 pixels of RMS spread around
its center relative to the box reference, which kept the probe in one pixel
row at the selected pose.

### Reference performance

The Release build at `4d650b9` rendered the generated SH degree 0 grids on an
NVIDIA GeForce RTX 2080 SUPER at 480 × 360 with 1× MSAA, three swapchain images,
and Khronos synchronization validation enabled. GPU frame time is the median
of 24 steady-state samples for each render technique. The transparency node
pool is shared with other transparent objects and sized per swapchain image.

| Splats | Resident splat buffers | Transparency pool per image | Forward GPU frame | Deferred GPU frame |
| ---: | ---: | ---: | ---: | ---: |
| 10,000 | 600,000 bytes | 27,178,208 bytes | 6.99 ms | 6.77 ms |
| 100,000 | 6,000,000 bytes | 47,926,592 bytes | 14.41 ms | 14.71 ms |
