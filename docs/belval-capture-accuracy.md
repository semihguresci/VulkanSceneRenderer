# Independent Belval capture checks

The streamed Belval capture uses the 2024 ACT bare-earth elevations and 2025
ACT orthophoto colors. Its district bounds are E 63,381–64,881 m and N
62,567–64,067 m in EPSG:2169. The 2024 terrain heights use EPSG:9895. The
checks below keep the project's placement fixed and use data from two separate
acquisition years. These measurements use the original 1.5 m ground grid.
For a direct visual comparison with the newer 0.5 m layer, see the
[dense Belval flight](gaussian-tile-manifest.md#reproduce-the-belval-flight).

![Belval terrain splats and independently loaded IFC shells in the district replay](images/gaussian/district-visible.png)

The overview shows where the IFC shells cover the ground. For the image
comparison below, hide those shells and use the nearly vertical camera.
Otherwise a roof could be scored against the color of the ground beneath it.
See the [matched visibility test](scan-to-bim-replay.md#move-and-inspect-the-workspace).

| Data | Role | SHA-256 |
| --- | --- | --- |
| 2024 district DTM, 1.5 m cells | Source ground surface | `29214baa43c9af60b3ab695a2d650621c2a9e91b9c14f7d73816354b009ecb6e` |
| 2025 district orthophoto, 0.5 m output pixels | Source Gaussian colors | `709b7cd8f0e06f7d37a64f41059a5198ea7d8da24910b85c6c71ec9a62f6954b` |
| 2023 district orthophoto, 0.5 m output pixels | Withheld color and horizontal landmarks | `764f8f7bc1c41136513f12fa3c521e6fb7c01519a8d07e08ace615242b2c06ea` |
| 2019 parent LiDAR archive `C10_R4_LL63500_62500` | Independent ground returns | `a08c9ed165971c8def78208453b58927fa70fc4fad493286415184b29887b6b9` |

These ACT datasets are CC0 1.0. The independent imagery and reference returns
were withheld from the Gaussian terrain conversion. The 2019 parent archive
contains nine 500 m LAZ tiles. [2024 ACT LiDAR](https://data.public.lu/en/datasets/lidar-2024-releve-3d-du-territoire-luxembourgeois/) · [2025 orthophoto](https://data.public.lu/en/datasets/orthophoto-officielle-du-grand-duche-de-luxembourg-edition-ete-2025/) · [2023 orthophoto service](https://data.public.lu/en/datasets/bd-l-ortho-webservices-wms-et-wmts/) · [2019 survey and archive](https://data.public.lu/en/datasets/r/1ce7e27a-695f-429b-8261-5e4210a08147)

## Geometry and photography

The geometry check compares each 2019 class-2 return with a bilinear sample
of the 2024 DTM at the same easting and northing. The probe aggregates these
residuals into 20 m cells with at least 250 returns and gives each cell equal
weight in the statistics. ACT identifies the 2019 horizontal CRS as EPSG:2169.
The LAZ headers carry no explicit vertical CRS. The differences use the raw
2019 Z numbers. Differences greater than 1 m flag possible surface changes,
including land development, and areas that need review. The full sample is
reported alongside the thresholded results.

| Measurement | Samples | Result |
| --- | ---: | --- |
| 2019 selected ground returns | 17,796,463 | Match against valid 2024 terrain in the district overlap |
| All sufficiently sampled independent ground cells | 4,379 | Median 2024 minus 2019 +0.078 m, RMSE 0.688 m, absolute p95 1.187 m |
| Cells with absolute mean difference up to 1 m | 4,128 | RMSE 0.169 m, absolute p95 0.372 m |
| Cells with absolute mean difference over 1 m | 251 | Flagged for possible change |
| Reciprocal orthophoto landmark pairs within 6 m | 76 of 103 candidates | Median horizontal separation 1.356 m, RMSE 2.019 m, p95 3.370 m |
| Raw 2025 vs withheld 2023 orthophoto | 8,736,795 valid ground-grid pixels | 12.78 dB sRGB PSNR |

The horizontal check matches contrast-normalized SIFT features and retains
reciprocal neighbors with a 0.75 descriptor ratio. It reports easting and
northing separation in the published georeference without fitting a warp. The
6 m association gate keeps local matches. The measured offsets include
perspective shift at rooflines, and the pixel comparison includes construction,
vegetation, shadows, and acquisition color differences. These are area-wide
checks on two survey products. Individual survey monuments require a
matching observation of the physical reference mark.

## Native terrain view

The 432 × 432 Deferred view on the RTX 2080 SUPER recorded no dropped
transparency fragments. Toggling only the Gaussian layer changed 97.15% of
the frame and every one of the 180,744 pixels in the eroded valid-terrain
mask above the linear RGB threshold. The streamed Capture Coverage export was
black in this measurement run. A subsequent [workspace replay](scan-to-bim-replay.md#move-and-inspect-the-workspace)
verified the corrected diagnostic against the same visibility method. The camera-matched
visibility comparison uses the two scene-linear renders.

| Fixed projection and common support | sRGB PSNR | sRGB mean absolute error |
| --- | ---: | ---: |
| Native Gaussian view and 2025 color input | 18.39 dB | 0.0848 |
| Native Gaussian view and withheld 2023 orthophoto | 13.67 dB | 0.1656 |
| 2025 color input and withheld 2023 orthophoto | 13.24 dB | 0.1684 |

The reference pair captures differences between two flights and the native
view includes surfel filtering. Blur at building silhouettes, grid texture
on the ponds and missing data at the southwest corner are visible in the
comparison. The input photography supplies roof colors on a bare-earth
surface. The separate IFC buildings carry the modeled roof geometry.

## Reproduce the report

Install NumPy, OpenCV, Pillow, `laspy==2.6.1`, `lazrs==0.8.1` and
`tifffile==2025.10.16`. Use the 2025 capture inputs and the two independent
references to write a JSON receipt and the complete row-level CSV reports.
Fetch the 2023 image with the same district bounds and dimensions as the
2025 crop. [Exact ACT 2023 WMS request](https://wmts1.geoportail.lu/opendata/service?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS=ortho_2023&STYLES=&CRS=EPSG%3A2169&BBOX=62567,63381,64067,64881&WIDTH=3000&HEIGHT=3000&FORMAT=image%2Fpng&TRANSPARENT=FALSE)

```powershell
python tools/measure_belval_capture_accuracy.py `
  --terrain F:/data/site-datasets/belval-district/belval-district-dtm2024.tif `
  --color-source F:/data/site-datasets/belval-district/belval-district-ortho2025.png `
  --reference-photo references/belval-district-ortho2023.png `
  --reference-lidar references/ACT-2019-belval-lidar.zip `
  --output-dir build/belval-capture-accuracy
```

To compare the native viewport, append `--capture-exr` and `--capture-state`
with the scan-only near-nadir scene-linear frame and camera telemetry. Supply
`--capture-hidden-exr` for a second scene-linear capture with the Gaussian
layer hidden. The tool verifies `camera` and `hiddenCamera` in the same
telemetry file share the camera position and projection. On valid ground it
measures visible support where the maximum scene-linear RGB difference exceeds
3/255. A matching Capture Coverage PNG can also be supplied via
`--capture-coverage`, with an intensity threshold of 128 on the 0–255 scale.

Set `OPENCV_IO_ENABLE_OPENEXR=1` in the shell for OpenCV builds that require
it. The tool uses the renderer's orthographic matrix and measured elevation
to map the tilted near-nadir view rays to both source orthophotos. It records
the selected coverage test and maps possible ground changes beside the
maximum per-pixel RGB error. Scene-linear exports are clipped and encoded as
sRGB with no exposure fit.
