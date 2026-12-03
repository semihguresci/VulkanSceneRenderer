# Model coordination, survey and calibrated capture replays

These demonstrations exercise the native editor and renderer from [tracker
#472](https://github.com/semihguresci/VulkanSceneRenderer/issues/472). They use
local IFC, glTF and point-cloud fixtures. The commands below run in a Visual
Studio developer PowerShell with a Windows Ninja Release build, the Khronos
Vulkan validation layer and Python with NumPy, Pillow and OpenCV. The moving
door and optical flow exercises also use `BimRoboticsSim` from a build with
`ENABLE_PHYSICS=ON`. [Build and test](build-and-test.md)

```powershell
$bin = (Resolve-Path 'out/build/windows-release').Path
$renderer = Join-Path $bin 'VulkanSceneRenderer.exe'
$sim = Join-Path $bin 'BimRoboticsSim.exe'
$dataset = Join-Path $bin 'BimRoboticsDataset.exe'
$tests = 'tests/validation'
$revision = (git rev-parse HEAD).Trim()
```

## Review a clash and compare a registered survey

The coordination fixture opens an architectural IFC in millimetres and a
structural IFC in metres. The two walls share an IFC GUID and STEP entity ID.
Run the clash check using the source-qualified occurrences, select the result
in the viewport, and export a BCF viewpoint with both identities. The expected
intersection is 0.15625 m³. The exported `AuthoringToolId` fields disambiguate
the two components that share the same GUID.

The survey fixture fits a rigid alignment from three control points and tests
two held-out points in the same editor session. The source uses easting,
northing and height in millimetres. At a 10 mm tolerance, the report finds a
20 mm median discrepancy on the offset wall and a 6 mm median discrepancy on
the observed wall within tolerance. The unobserved wall has zero matched
points and no deviation estimate. The replay writes the fit, JSON comparison,
colored tolerance and coverage views, and the scoped BCF witness.

```powershell
python -B "$tests/bim_ifc_federation_windows_runtime_regression.py" `
  --build-dir $bin --output-dir out/coordination-proof `
  --expected-revision $revision --coordination-survey-only
```

For source reload and coordinate controls, run the IFC federation regression
without the workflow switch. The [IFC guide](ifc-import.md#review-several-ifc-disciplines-together),
[revision comparison](bim-revision-comparison.md), [IDS checks](bim-ids-validation.md)
and [clearance verification](bim-clearance.md#verification) cover those
reproductions and their supported IFC representations.

## Place cameras and verify calibrated ground truth

The placement replay compares an optimizer with an exhaustive small search
and a same-budget uniform placement. It exercises native visibility and
capture after saving and reopening the layout. The sensor replays separately
check camera and LiDAR on the same committed simulation ticks, rectified
stereo disparity and visibility for a moving rig, and bidirectional optical
flow against the known motion of an IFC door. The BOP replay reads exported
model geometry, object poses, amodal and visible masks through the independent
official toolkit. [Camera placement](camera-placement.md#replay-the-weighted-layout) ·
[Sensor datasets and BOP toolkit preparation](sensor-camera-datasets.md#export-6d-object-poses-for-bop)

Set `$toolkit` to the prepared BOP Toolkit source checkout before running the
export check. The dataset guide describes which visibility masks mark invalid
pixels for each capture.

```powershell
$env:CONTAINER_RUN_GPU_SENSOR_CAMERA = '1'
python -B "$tests/bim_weighted_camera_layout_windows_runtime_regression.py" `
  --build-dir $bin --output-dir out/weighted-camera-proof --expected-revision $revision
python -B "$tests/bim_moving_door_windows_runtime_regression.py" `
  --renderer $renderer --sim $sim --dataset $dataset --output out/moving-door-proof
python -B "$tests/bim_stereo_camera_windows_runtime_regression.py" `
  --renderer $renderer --output out/stereo-proof --expected-revision $revision
python -B "$tests/bim_optical_flow_windows_runtime_regression.py" `
  --renderer $renderer --sim $sim --output out/optical-flow-proof --expected-revision $revision
python -B "$tests/bop_sensor_dataset_windows_runtime_regression.py" `
  --renderer $renderer --output out/bop-proof --expected-revision $revision `
  --bop-toolkit $toolkit --require-toolkit
```

## Compare lighting and Gaussian filtering

The [ReSTIR benchmark](reference-restir-benchmark.md) compares four direct-light
samplers at matched GPU-time budgets, publishes the reference noise and
counterexamples, and describes the reference fallback. The [Gaussian validation
guide](gaussian-splats.md#validation) compares the pixel footprint filter with
4× references in Forward and Deferred. The portable suite duplicates the
Gaussian node, verifies independent transforms and residency, then reopens
relocated GLB and glTF exports and checks their linear EXRs.

```powershell
$env:CONTAINER_RUN_GPU_GAUSSIAN_SPLATS = '1'
$env:OPENCV_IO_ENABLE_OPENEXR = '1'
python -B "$tests/gaussian_splats_runtime_regression.py" `
  --renderer $renderer --validation-layer "$env:VULKAN_SDK/Bin" `
  --output out/gaussian-proof --suite footprint --suite portable
python -B "$tests/gaussian_splats_runtime_regression.py" `
  --renderer $renderer --validation-layer "$env:VULKAN_SDK/Bin" `
  --output out/gaussian-deferred-proof --suite portable --technique deferred-raster
```

## Verified Windows replay

The coordination, survey, sensor and Gaussian runs used the MSVC Release
renderer at `533fb1b42e82d4831cb6f757ddacf2426757a56e` on a GeForce RTX 2080
SUPER. Its executable SHA-256 was
`5f1bb3497c4a9ef077a656de20ad8ac1eadf712fe865e1c3db2c02b950923275`.
The ReSTIR benchmark was measured on the runtime-equivalent feature commit
documented in its report.

| Replay | Recorded result |
| --- | --- |
| Mixed-unit clash | One 0.15625 m³ intersection. Framing selected the architectural occurrence. The BCF retained both source-qualified components and their shared GUID. |
| Survey fit and surface comparison | Both held-out points agreed within 10 nm on the analytic fixture. The report separated the 20 mm offset, the 6 mm within-tolerance samples, and the unobserved wall. |
| Camera layout | The small case matched the exhaustive score of 4.453125. The larger equal-budget comparison scored 6.35625 with optimization and 6.140625 with uniform placement. |
| Moving door | The camera and LiDAR agreed within 0.04 mm on paired ticks 0, 6 and 12. The recorded dataset verified against replay and rejected two tampered inputs. |
| Stereo, BOP and flow | Stereo replay matched the mono left eye and detected asymmetric occlusion during rig motion. The official BOP reader checked ten annotations. The worst valid door-flow round trip was 0.00376 pixels. |
| Gaussian footprint and reopen | The filter reduced temporal luminance error by 87% at 192 × 144 and 86% at 256 × 192. Forward and Deferred reopened the relocated single-field and mixed GLB scenes and the glTF with zero linear RGB error. |

In both raster engines and filter modes, the footprint fixture used 29,712
bytes of resident splat data. The per-image transparency node pool depended
on the render extent. Median splat gather times are from nine camera poses.

| Native extent | Forward gather off → pixel (ms) | Deferred gather off → pixel (ms) | Native node pool (bytes) | 4× reference node pool (bytes) |
| --- | ---: | ---: | ---: | ---: |
| 192 × 144 | 0.0195 → 0.0299 | 0.0214 → 0.0289 | 1,769,472 | 28,311,552 |
| 256 × 192 | 0.0307 → 0.0410 | 0.0328 → 0.0437 | 3,145,728 | 50,331,648 |
