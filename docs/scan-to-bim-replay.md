# Scan-to-BIM replay on real sites

The Belval district case uses a 1.5 × 1.5 km capture with 8,736,795
full-resolution terrain splats. The [tile baker](gaussian-tile-manifest.md#reproduce-the-belval-flight)
preserves 1,859,199 measured elevations, interpolates the remaining heights
and samples the aerial photo at 0.5 m. The site frame is EPSG:2169
with EPSG:9895 heights. The editable IFC test sill is in that frame. The
district building shells preserve the source vertical-reference uncertainty.
The separate aerial photomesh contains roof and façade textures for the
surrounding area. [ACT LiDAR](https://data.public.lu/en/datasets/lidar-2024-releve-3d-du-territoire-luxembourgeois/) · [ACT aerial photomesh](https://data.public.lu/fr/datasets/maquette-3d-du-grand-duche-de-luxembourg/)

ETH3D Pipes uses a cropped local laser survey of a corridor. The proposal is
an authored IFC panel, and the synthetic project origin illustrates the
lighting workflow. The as-built splats use either original laser-scan color
or explicit material proxies. The camera-aligned Nikon photographs were
withheld when preparing both splat variants. [ETH3D dataset and license](https://www.eth3d.net/) · [Calibration and scan documentation](https://www.eth3d.net/documentation)

## Move and inspect the workspace

| Gaussian capture hidden | Gaussian capture visible |
| --- | --- |
| ![IFC shells at the overview camera](images/gaussian/district-hidden.png) | ![The same camera with the surveyed terrain enabled](images/gaussian/district-visible.png) |

The [tile replay](gaussian-tile-manifest.md#reproduce-the-belval-flight)
holds the camera and IFC visibility fixed. Enabling the ground capture
changed 20.13% of viewport pixels above a 3/255 threshold in this deferred
run of the original 1.5 m fixture (`--legacy`). That establishes a visible contribution. Use the
[independent survey checks](belval-capture-accuracy.md) to assess placement.

Open the streamed district with **IFC Sources → Workspace → Open workspace**.
Keep the `.vsrfederation`, tile hierarchy, IFC sources and other referenced
files in the same relative arrangement when moving the directory. Select a
calibrated view from the capture entry and save to keep that camera on the
next open. Imported capture poses are separate from the editor camera.

Use the IFC source visibility controls to distinguish the proposal from the
capture. Click the sill to inspect its IFC identifier. Use the source storey
plan and section plane to check the proposal. **Capture Coverage** shows
recorded opacity. **Capture Occlusion** shows capture support hidden by opaque
geometry in amber and visible support in cyan. Terrain holes and thin surface
boundaries warrant checking a second view. [Coverage and clipping controls](neural-site-captures.md#review-capture-coverage)

The real-site replay saves the selected calibrated view and proposal GUID,
physically moves the dependency directory, and opens it in a fresh renderer.
It also checks plan and section pixels, capture visibility, and fallback when
the saved camera's manifest is missing. In the 432 × 432 district view, the
Coverage and Occlusion masks each reached 0.99976 intersection-over-union
with the matched scan-on and scan-off visibility mask. Hiding the scan
cleared the Coverage view.

```powershell
python tests/validation/bim_belval_capture_workspace_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/belval-workspace-replay `
  --workspace F:/data/site-datasets/belval-district/gaussian-streaming/belval-streamed.vsrfederation
```

## Measure image and placement agreement

The outdoor test compares the fixed capture placement with ACT's 2023 aerial
imagery and independent 2019 LiDAR returns. It records horizontal landmark
differences, height residuals, and native viewport photography and coverage
metrics. The comparisons include changes across survey years. Published
survey monuments need matching physical observations for a monument-level
registration check. [Independent Belval checks](belval-capture-accuracy.md)

The indoor test compares scene-linear exports with three DSLR photographs and
the published laser depth raster at the same camera rays. The metric excludes
measurements outside the corridor crop. For the IFC panel occlusion check,
it compares the rendered panel with and without the scan on rays with measured
depth behind the panel, excluding its thin boundary. The depth reference
comes from the same laser survey as the proxy.

| DSLR view | Measured pixels in crop | sRGB PSNR | Covered rays behind the IFC panel | Occlusion misses |
| --- | ---: | ---: | ---: | ---: |
| DSC_0639 | 23,590 | 13.77 dB | 521 | 0 |
| DSC_0640 | 23,954 | 13.62 dB | 536 | 0 |
| DSC_0641 | 20,964 | 16.79 dB | 537 | 0 |

The comparison exposes scanner-vs-DSLR color differences and the missing
ceiling outside the crop. No camera or exposure fitting was used. The
occlusion miss threshold is a change greater than 0.03 in any linear RGB
channel versus the panel-only control.

Install NumPy, OpenCV, Pillow and `pycolmap==3.13.0`. Prepare the Pipes case
with `tools/prepare_relightable_site_examples.py`. Extract the published
undistorted, JPG calibration and depth archives. Only the JPG calibration is
needed from the distorted-photo archive. [ETH3D Pipes downloads](https://www.eth3d.net/datasets) · [Capture preparation](relightable-site-captures.md)

```powershell
$env:OPENCV_IO_ENABLE_OPENEXR = '1'
python tests/validation/bim_pipes_capture_accuracy_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/pipes-accuracy `
  --case fixtures/pipes --undistorted sources/pipes-undistorted `
  --reference sources/pipes-reference
```

## Play the camera route and export stills

Open the delivered `site-flight.gltf` at scale 1, then open the corresponding
IFC workspace. Select the **Site flight** camera and clip in **Animation / authored cameras**.
Use **Play**, **Pause** or **Time** to review the route in the live viewport.
The native flight replay records scene settings, asset bytes, captured GPU
frame times, sampled device-local allocations, scene coverage and transparency
budget status. The MP4 uses the same pose sequence. [Camera playback controls](current-editor-controls.md#play-animation-or-choose-an-authored-camera)

Both RTX 2080 SUPER replays recorded 97 distinct frames at 24 fps and
verified play, pause and three seeks in the native editor. The percentiles
below measure GPU graphics time for the exact submitted PNG frames. Peak
device memory is the sampled VMA-tracked allocation during the replay.

| Site | Deferred preview | GPU p50 / p95 / p99 | Peak sampled device memory | Gaussian file |
| --- | --- | --- | ---: | ---: |
| Belval entrance | 640 × 360 | 23.29 / 26.97 / 29.06 ms | 1.63 GiB | 2,396,362 bytes |
| ETH3D Pipes | 640 × 426 | 27.05 / 34.24 / 35.98 ms | 1.64 GiB | 2,475,826 bytes |

```powershell
python tests/validation/bim_scan_site_flight_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/site-flight `
  --case fixtures/belval/case.json --case fixtures/pipes/case.json `
  --hdr fixtures/shared-ambient.hdr
```

For high-quality stills, the paired mesh supplies the same measured surface
and authored material proxies to Reference Path Tracing. The reproducible
export uses 64 samples per pixel and keeps the selected camera, exposure,
sun and HDR. Gaussian transparency pressure can reduce coverage in dense
raster captures. The saved camera keeps a raster viewport and a later capture
aligned. [Relightable captures and export preset](relightable-site-captures.md)
