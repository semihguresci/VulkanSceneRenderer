# Gaussian splats

Open a supported PLY, glTF, or GLB through **File → Open model** or pass it
to `--model`. Choose **Forward raster** or **Deferred raster**. A glTF
scene can contain both triangle meshes and Gaussian splats. An auxiliary
IFC, IFCX, or BIM model can share the viewport.

```powershell
.\VulkanSceneRenderer.exe --model "C:\Scans\room.ply" --bim-model "C:\BIM\room.ifc"
```

Select a splat's node in the **Scene Hierarchy** to inspect or frame it.
The visibility control applies to the whole node and its children. The
bounds include the ellipses out to three standard deviations.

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
- Both formats support the complete sets for spherical harmonic degrees
  0–3. A set contains 1, 4, 9, or 16 RGB coefficients per splat.

The raster path depth-tests splats against opaque geometry. The transparent
resolve orders overlapping splat footprints and preserves the authored
transfer curve for sRGB splat compositing. It uses the existing OIT budget
and retains up to 64 layers per pixel sample. Active volume passes convert
individual splat layers to linear color as part of media integration.
Viewport exposure and tone mapping apply to the combined image.

Reopen the source PLY or glTF to load the dataset again. Portable scene export
for these assets requires a splat exporter. Subtree duplication currently
copies the node without its splat data.

[Khronos Gaussian Splatting extension](https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_gaussian_splatting/README.md)

## Validation

`gaussian_splat_asset_tests` checks the two import profiles and malformed
payloads. `tests/validation/gaussian_splats_runtime_regression.py` checks
the assets in both raster engines, including the projected footprint, camera
orbit, depth occlusion, and capture. The runtime regression reports splat
buffer bytes and raster pass timing for the two generated scan sizes.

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
