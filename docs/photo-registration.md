# Register a site photograph to BIM

Open the IFC model or saved federation, then choose **View → Site Photograph**.
The panel also opens from **Register site photograph** in **IFC Sources**.
Use a local 8-bit RGB PNG or JPEG with a matching image calibration. Enter its width,
height, focal lengths `fx` and `fy`, and principal point `cx` and `cy` in
pixels. Supply Brown–Conrady coefficients `k1`, `k2`, `p1`, `p2` and `k3` for
a distorted photo. Use zero distortion for a previously rectified image with
its corresponding pinhole calibration.

The calibration describes the file's encoded pixel grid. The top-left image
edge is `(0, 0)`, and pixel centres are `(column + 0.5, row + 0.5)`. Use a
photo calibrated in its encoded orientation and at its current crop and
resolution. JPEG EXIF rotation is ignored. If preparing a different raster,
update the calibration to that raster's pixel coordinates before opening it.

## Pick landmarks and compare views

1. Pick a recognizable point on the BIM geometry in the viewport and click
   its matching location in the photograph panel. Choose **Add landmark
   pair**. Spread the pairs across the frame and across multiple depths.
2. Provide at least six noncoplanar fit pairs. Mark extra pairs as held out
   before solving. The solver excludes those points from fitting and uses
   them to report independent reprojection error.
3. Choose **Solve camera pose**, then inspect the projected positions,
   residuals and inlier state. A flagged fit pair may indicate a mismatched
   point. Correct mismatches before using the held-out error as a quality
   check. Repeated and degenerate landmark layouts are rejected.
4. Choose **Compare photo and model** and drag **Photo wipe** to assess edges
   and surfaces away from the landmarks. The preview rectifies lens distortion
   for comparison with the pinhole renderer. Per-point residuals use the
   original photo's pixel grid.

The preview uses a temporary camera. Closing the preview returns to the
previous editor view. Save the registration to keep it for later review.

## Save and reopen

The `.vsrphotoregistration` file records the SHA-256 and byte count of the
photo and the exact IFC or federation revision. It stores the image
calibration, the picked coordinates and IFC landmark labels, held-out flags,
the solved pose, and the per-point and aggregate residuals. Files on the same
root are referenced by paths relative to the registration file. Move them
together with the same folder structure and load the matching model before
opening the registration. Saving the registration writes a separate file.

The solve uses photo rays in the conventional right/down/forward camera
basis. The stored column-major `projectFromCamera` matrix is a proper rigid
transform from renderer right/up/back camera axes to the BIM project frame
in metres. The basis conversion is a 180° rotation about camera X. The BIM's
site reference continues to define any mapping to survey coordinates.
[Renderer and site coordinate conventions](coordinate-conventions.md#shared-site-reference)

## Verify the native workflow

Run the replay from a Visual Studio developer shell with a Ninja Release
build. It generates an IFC landmark fixture and a photograph with known
camera pose and Brown–Conrady calibration. The probe submits registration
actions and calls the renderer's native viewport pick handler at the fixture
coordinates. It checks an outlier and two withheld points, returns to the
original editor camera, and compares projections after moving and reopening
the saved files. The replay also checks the wipe after recreating renderer
resources from 1× to 4× MSAA on a supported device.

```powershell
python tests/validation/bim_photo_registration_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/photo-registration-replay
```

On the RTX 2080 SUPER replay, the six inliers recovered the synthetic
camera with 8.09 × 10⁻⁷ m translation error and 1.21 × 10⁻⁶° rotation error.
The two withheld points had 1.26 × 10⁻⁵ pixels RMS reprojection error. These
figures describe the generated scene with exact input calibration and
landmark locations. Switching the live comparison from 1× to 4× MSAA
preserved the pose and matched all three sampled photo colors. The receipt
stores both screenshots and the session's measured errors.
