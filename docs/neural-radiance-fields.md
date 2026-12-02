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

For a reproducible indoor and outdoor comparison, download the Room and
Fortress TensoRF output archives from [NerfBaselines LLFF](https://nerfbaselines.github.io/llff).
Extract each archive and use
[the benchmark baker](../tests/validation/bake_llff_tensorf_reference.py)
with `--scene room` or `--scene fortress`. The bake includes three calibrated
held-out views, their original network renders and photos, and CPU grid renders.
Pass the two output directories as repeated `--benchmark` arguments to
[the Windows Vulkan regression](../tests/validation/bim_nerf_windows_runtime_regression.py).
Run once for each `--technique` (`forward-raster` and `deferred-raster`).

At 336 × 252 on an RTX 2080 SUPER, both techniques agreed with the CPU
grid renderer to 54.2–59.2 dB PSNR for Room and 65.3–68.3 dB for Fortress.
Against the original TensoRF renders, PSNR was 16.8–19.3 dB for Room and
13.9–17.7 dB for Fortress, reflecting the finite grid and view-independent
bake. Measured field GPU time ranged from about 3–5 ms for Room and
11–13 ms for Fortress. Each field used 49.88 MiB of sample storage and
peak sampled device-local allocations for the editor were about 1.38 GiB.
The unsupported-direction test matched the BIM-only fallback. The analytic
fixture also checks extinction, opaque depth, clipping, BIM selection,
high-resolution camera calibration and workspace reopen.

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
