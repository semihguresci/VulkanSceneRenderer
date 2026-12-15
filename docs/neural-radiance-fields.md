# Neural radiance fields in IFC site workspaces

A `.vsrnerf` package stores a bounded, baked representation of a trained static
radiance field. It carries learned volume density and directional color
inside a local box. The asset can share the Forward or Deferred raster
viewport with surveyed terrain and proposed IFC geometry.

Open **IFC Sources → Site frame → Layer references → Neural site captures**.
Choose a [survey registration manifest](neural-site-captures.md) with
`"representation": "nerf"` and a fingerprinted `.vsrnerf` source. The
package’s training-to-source transform and the surveyed source-to-project
transform are applied in that order. The editor checks the version, bounds,
sample values, payload hash, and file fingerprint before applying the edit.
Use **Save workspace** to keep the registered source and placement with the IFC.

- Use **Frame capture** to move the viewport to the field's bounds and
  **Visible in raster views** to inspect the design by itself.
- Expand **Preview placement** to adjust offset, rotation, or uniform scale
  about the surveyed capture origin. These are editable scene offsets, so
  survey controls and their residuals still describe the original survey
  placement. **Restore surveyed placement** clears the offset. Preview
  offsets use edition 8 of the IFC workspace format.
- Select a **Calibrated camera** to see its recorded pose and pinhole
  projection. **Return to editor camera** restores the interactive view.
  The viewport uses the undistorted projection, so use undistorted
  reference photographs for image comparisons.
- The existing section plane and scene clip box clip the field. Opaque BIM
  and terrain depth cap the ray before volume integration. BIM selection
  still refers to underlying BIM geometry.

The raster pass integrates scene-linear radiance in metric ray intervals. It
reconstructs the depths of transparent mesh and Gaussian fragments on the same
ray and cuts the integral at those depths. Each interval contributes straight
scene-linear RGB, opacity `1 − transmittance`, and an opacity-weighted reverse-Z
depth inside that interval. The transparency resolve composites these entries
with the mesh and splat fragments, so glazing can lie between parts of a field.
Screen-space glass refraction still samples the opaque scene color buffer.

A ray uses up to seven cuts. Authored transparent surfaces take priority, with
remaining cuts available for splats. The existing per-pixel and frame-wide
transparency budgets also limit the number of cuts and retained contributions.
Multiple radiance fields use separate integrals, so overlapping volumes retain
an approximate ordering relative to each other. Empty rays contribute zero
opacity. The renderer uses single-sample transparency while a field is active.

Use the [capture diagnostics and exclusion regions](neural-site-captures.md#review-capture-coverage)
to inspect missing coverage or remove rebuilt features from a capture.
When a render technique has no field pass, the workspace still displays the
BIM scene and retains the field registration. Switch to a raster technique
to display the field.

## Bake and package a trained model

Sample a trained field in bounded Euclidean coordinates at the vertices of a
regular grid. Store the nonnegative volume density per training-space unit
and straight, scene-linear RGB. A view-dependent bake can fit real spherical
harmonic coefficients to model evaluations in several directions. Leave
unobserved regions transparent by giving them zero density. Models trained
in a nonlinear, contracted or camera-specific coordinate system need an
explicit conversion to Euclidean space and should be checked against
held-out images.

The packer accepts a NumPy `.npy` array with shape `(Z, Y, X, C)` and
`C` equal to 4, 13, or 28. The default transform maps training XYZ directly
to the raw XYZ declared by the survey manifest. Use
`--raw-source-from-training` with sixteen column-major values for a
different proper rotation, translation and positive uniform scale.

```powershell
python tools/pack_nerf_grid.py field.npy field.vsrnerf --bounds -1 -1 -1 1 1 1
```

In the manifest, give the package's byte count and lowercase SHA-256,
along with its source axes, survey observations or supplied registration,
and calibrated cameras. Keep the package near the workspace so its
relative path remains portable.

## Held-out validation

Use the direct CPU render to check the original network and camera calibration.
Compare the CPU grid with that source to measure what the bake loses. Compare
Vulkan with the CPU grid to check the renderer independently of bake quality.

### Prepare the same six views

Save the NerfBaselines TensoRF archives for
[Fortress](https://huggingface.co/nerfbaselines/nerfbaselines/resolve/main/tensorf/llff/fortress.zip)
and [Room](https://huggingface.co/nerfbaselines/nerfbaselines/resolve/main/tensorf/llff/room.zip)
as `data/fortress.zip` and `data/room.zip`. Run from the repository root.
The CPU checks used Python 3.13, CPU PyTorch 2.15, NumPy 2.4 and Pillow 12.

Each archive has six cameras. This PowerShell example uses Windows
`tar.exe` to extract just the three views per scene measured below.
Use new directories so other camera files do not change the numbering.

```powershell
$views = @{
    fortress = 'image000', 'image024', 'image040'
    room = 'DJI_20200226_143850_006', 'DJI_20200226_143926_241', 'DJI_20200226_143948_113'
}
foreach ($scene in $views.Keys) {
    $files = @('checkpoint/metadata.json', 'checkpoint/tensorf.th')
    foreach ($id in $views[$scene]) {
        $files += "predictions/cameras/images_4/$id.npz"
        $files += "predictions/color/images_4/$id.png", "predictions/gt-color/images_4/$id.png"
    }
    New-Item -ItemType Directory -Path "out/llff/$scene" -ErrorAction Stop
    tar.exe -xf "data/$scene.zip" -C "out/llff/$scene" @files
    if ($LASTEXITCODE -ne 0) { throw "Extraction failed for $scene" }
}
```

### Render the original TensoRF checkpoint

The [offline renderer](../tests/validation/render_llff_tensorf_reference.py)
evaluates the LLFF TensorVMSplit checkpoint at calibrated pixel centers. It
integrates along each ray in normalized device coordinates (NDC), passes
the ray direction to the color network and accumulates sRGB on black.
The published predictions and photographs are read only after rendering,
when `--compare` is set.

```powershell
python -B tests/validation/render_llff_tensorf_reference.py out/llff/fortress out/direct/fortress `
    --scene fortress --compare --threads 4
```

Open `held-out-2-direct.png` for `image024`. To render just that view, add
`--cameras 2` and use a new output directory. Camera indices start at one
in sorted file order. With the full archive, use `--cameras 1 4 6` for the
same three views. Lower `--chunk` from 96 rays to reduce working memory.

At 336 × 252 the three Fortress frames took 120–128 seconds each on four
CPU threads with 2,311 samples per ray. In `comparison.json`,
`nativePixelCentres` compares the float render with matching pixels in the
1008 × 756 predictions. Agreement was 52.89–52.91 dB PSNR. The main scores
use Lanczos reduction of the published images for consistency with the
grid benchmark. They were 34.39–36.97 dB against the predictions and
31.31–31.77 dB against the photos. Filtering the reference mixes neighboring
pixels, while the direct render traces one ray per output pixel.

### Bake for the IFC viewport

The [benchmark baker](../tests/validation/bake_llff_tensorf_reference.py)
writes a `.vsrnerf` field, `site.json`, CPU grid renders and `comparison.json`.
The manifest uses a synthetic site placement. The default 192 × 144 × 151
grid uses 63.70 MiB. To avoid dark fringes from trilinear filtering, the
baker assigns empty vertices a density-weighted average of the occupied
colors in their 3 × 3 × 3 neighborhood. This one-vertex halo leaves density
and occupied colors unchanged. `--legacy` restores black empty vertices and
the 152 × 112 × 192 default. `--dimensions X Y Z` overrides either resolution.

```powershell
foreach ($scene in 'fortress', 'room') {
    python -B tests/validation/bake_llff_tensorf_reference.py "out/llff/$scene" "out/grid/$scene" --scene $scene
    python -B tests/validation/bake_llff_tensorf_reference.py "out/llff/$scene" "out/legacy/$scene" --scene $scene --legacy
}
```

Run the [Windows Vulkan regression](../tests/validation/bim_nerf_windows_runtime_regression.py)
in a Visual Studio developer shell with a Ninja Release build, Vulkan
validation layers and Python OpenCV with OpenEXR support.

```powershell
python -B tests/validation/bim_nerf_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/nerf-proof `
    --technique forward-raster --benchmark out/grid/fortress --benchmark out/grid/room
```

Each scene's `gpu-comparison.json` records the results. Use
`--technique deferred-raster` to check the other path. The table shows
336 × 252 results from Forward raster on an RTX 2080 SUPER. Both CPU
columns measure PSNR against the published prediction. The GPU column
measures PSNR against the default CPU grid. Coverage counts pixels with
at least 95% accumulated opacity.

| Scene | View | Legacy CPU (dB) | Default CPU (dB) | GPU vs CPU (dB) | Coverage |
| --- | --- | ---: | ---: | ---: | ---: |
| Fortress | `image000` | 17.66 | 19.28 | 74.18 | 94.8% |
| Fortress | `image024` | 13.86 | 17.69 | 73.05 | 85.2% |
| Fortress | `image040` | 14.77 | 20.39 | 75.88 | 89.7% |
| Room | `DJI_20200226_143850_006` | 19.29 | 20.02 | 67.48 | 88.2% |
| Room | `DJI_20200226_143926_241` | 16.80 | 18.28 | 67.29 | 87.8% |
| Room | `DJI_20200226_143948_113` | 18.06 | 19.20 | 62.24 | 86.4% |

For `image024`, the CPU grid scored 21.29 dB on covered pixels alone.
The box spans `(-4, -3, -9)` to `(4, 3, -1)` in reconstruction units and
cuts off distant content. This bake also samples a single central viewing
direction and stores linear RGB. Fine detail and view-dependent appearance
can differ even where GPU and CPU grid renders agree closely.

With Vulkan validation enabled, median field pass times per view ranged
from 24.0 to 33.9 ms for Fortress and 19.8 to 25.5 ms for Room. Peak sampled
device-local allocation for the editor was 1.39 GiB. These timings describe
the validation run and can vary with other workloads.

## Version 1 package layout

All numbers are little-endian. The header occupies 248 bytes.

| Byte offset | Type | Field |
| --- | --- | --- |
| 0 | 8 bytes | ASCII `VSRNERF` followed by a zero byte |
| 8 | UInt32 × 6 | Version 1, flags 0, X/Y/Z grid sizes, SH degree 0–2 |
| 32 | UInt64 | Payload size in bytes |
| 40 | Float64 × 6 | Training-space minimum XYZ then maximum XYZ |
| 88 | Float64 × 16 | Column-major transform from training space to raw capture XYZ |
| 216 | 32 bytes | SHA-256 of the payload |
| 248 | Float32 array | Interleaved grid samples, with X varying fastest |

The data contains one density value followed by
`3 × (degree + 1)²` values per sample. The first RGB triplet is a direct
scene-linear constant. Subsequent triplets use the real SH basis in
increasing degree and order, evaluated on the camera-to-sample direction.
The loader uses trilinear interpolation on the closed bounds. It accepts
2–192 vertices per dimension and at most 64 MiB per field, with 256 MiB of
field samples across the workspace.
