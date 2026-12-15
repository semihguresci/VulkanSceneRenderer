# Offline Belval district 3D map

The prepared Belval district dataset covers the university campus, the former
steelworks and surrounding neighbourhoods in Esch-sur-Alzette and Sanem.
It is available locally under `F:/data/site-datasets/belval-district` on the
demo system. The repository bundles the smaller [entrance section](belval-site-section.md)
for offline testing. The full district assets live outside the repository.

| Path-traced district workspace | ACT aerial photomesh |
| --- | --- |
| ![Surveyed terrain and selectable IFC buildings around the Belval campus](images/readme/belval-district-path-traced.jpg) | ![Textured roofs, façades and streets around the former Belval steelworks](images/readme/belval-aerial-photomesh.jpg) |

The district preview is a 32-sample viewport capture from the native path
tracer. The photomesh preview shows ACT's original aerial textures. Both
previews are JPEG copies of the renderer's PNG exports.

## Review the campus with its surroundings

In **View → IFC Sources**, set the workspace path to
`campus-and-district/belval-campus-and-district.vsrfederation` under the data
directory and choose **Open workspace**. Move the entire `campus-and-district`
folder when relocating the workspace so its five GeoTIFFs, two IFC files,
orthophoto and `.pgw` stay beside it.

The workspace covers about 1.5 × 1.5 km, nine times the area of the 500 × 500 m
entrance example. A 450 × 450 m campus inset uses 0.5 m ground samples. Four
surrounding tiles use 3 m ground samples. The inset's outermost samples
interpolate between shared district samples along each edge. The procedure
preserves 808,201 interior source heights and the source NoData mask. The
largest edge adjustment is 0.83 m. The 2025 orthophoto, resampled to 0.5 m
per pixel, drapes over the five terrain tiles.
[ACT 2024 LiDAR terrain](https://data.public.lu/en/datasets/lidar-2024-releve-3d-du-territoire-luxembourgeois/) ·
[ACT 2025 orthophoto](https://data.public.lu/en/datasets/orthophoto-officielle-du-grand-duche-de-luxembourg-edition-ete-2025/)

**View → Site Map** shows the map and terrain bounds from above. Pick a point
to locate it in the 3D viewport. In **IFC Sources → Site frame → Site section**,
use the saved A–B line to inspect the design sill. The terrain and authored
sill share EPSG:2169 horizontally and EPSG:9895 heights, with a local origin
at E 64,131 m, N 63,317 m, H 300 m. The 816 selectable LoD2.2 building shells
retain the official CityGML geometry and source heights. Their vertical
reference remains unresolved, so use them as visual context for elevation
review. [ACT 2023 buildings](https://data.public.lu/en/datasets/base-de-donnees-nationale-des-batiments-3d-2023/) ·
[Site Map controls](ifc-import.md#open-the-linked-site-map)

To inspect the campus plan with the drape visible, enable **Floor plan
overlay**, select **Source elevation**, and turn off **Floor plan depth
test** in **Lit**. At the test camera, terrain hid the depth-tested plan in
both Forward and Deferred. Turning off plan depth testing shows the linework
over the terrain at the same elevation. [Floor-plan controls](reference-path-tracing.md#bim-floor-plan-overlay)

The district folder contains `campus-and-district/screenshots/02-belval-campus-in-context.png`
and `campus-and-district/screenshots/05-belval-campus-and-district-path-traced.png`.
Open the workspace from **IFC Sources** and select **Path tracing** in **Scene
Controls**. Keep **Adaptive ray surface budget** enabled to size ray metadata
uploads against available GPU memory. If you have been using a fixed cap,
turn on adaptive mode to retry the open workspace from the current camera.
[Path tracing controls](reference-path-tracing.md)

For a scripted capture with a fixed budget, the RTX 2080 SUPER rendered this
district with a 512 MiB cap.

```powershell
.\out\build\windows-release\VulkanSceneRenderer.exe `
  --render-technique path-tracing --ddgi-surface-memory-mb 512
```

## Open the textured aerial map

Use **File → Open file…** to open `photomesh/belval-district-photomesh.glb`
from the data directory as a standalone model. The GLB covers about
2.09 × 2.08 km, with 218,307 textured triangles and 64 original JPEG atlases
from ACT's 2020 aerial photogrammetry. The roof and façade textures are
embedded. Its local X, Y and Z axes are east, up and south in metres from the
same origin. The model depicts the 2020 survey surface. The terrain in the
IFC workspace uses a 2024 bare-earth survey. At the design sill's map
coordinate, the mesh gives 308.488 m and the DTM gives 308.550 m.
[ACT aerial photomesh](https://data.public.lu/en/datasets/maquette-3d-du-grand-duche-de-luxembourg/)

The corresponding captures are `screenshots/04-belval-aerial-photomesh.png`
and `screenshots/05-belval-aerial-photomesh-detail.png`.

## Walk through the campus

Open `street-level/belval-campus-street.glb` with **File → Open file…**.
Choose **Forward raster**, **Lit** and a model scale of 1. The textures
already contain sunlight and shadows, so the GLB uses `KHR_materials_unlit`.

![Campus overview looking toward the red buildings and the former steelworks](images/belval/overview.png)

Find the red tower at the right and the blast furnace at the left. The
three cameras below stand 1.65 m above the reconstructed pavement at each
location. Their positions use the same local east, up and south axes as
the aerial map. Open an image to inspect a full-size viewport.

| [Tower approach](images/belval/tower.png) | [Furnace and red façade](images/belval/furnace.png) | [Industrial hall](images/belval/hall.png) |
| --- | --- | --- |
| ![Red tower between two campus buildings](images/belval/tower.png) | ![Steelwork above the street next to a red striped building](images/belval/furnace.png) | ![Painted lettering across the industrial hall](images/belval/hall.png) |
| X −86, Y 10.1483, Z −50 m | X −25, Y 10.1140, Z 116 m | X 111, Y 10.0488, Z 38 m |

These are views through the [ACT summer 2020 aerial reconstruction](https://data.public.lu/en/datasets/maquette-3d-du-grand-duche-de-luxembourg/).
The camera is at street height, while the photographs came from above.
Overhangs, trees, ground-floor windows and street furniture sometimes merge
into the pavement or adjacent walls. Use the images to review the skyline
and façade colors. Use survey controls or IFC geometry for measurements.

### Recreate these views

The [converter](../tools/prepare_belval_streets.py) reads the four ACT tile
groups around the campus. It keeps all 370 leaf tiles, 374 mesh primitives,
6,185,005 triangles and 370 distinct JPEG atlases. It verifies the local
frame and writes source fingerprints and output statistics to
`street-mesh.json`. The conversion requires Python 3.11+, NumPy, Pillow,
pyproj and curl. Allow about 650 MB for the cache and output. Running it
again reuses cached tiles. Skip conversion if you have the prepared GLB.

```powershell
$data = 'F:/data/site-datasets/belval-district/street-level'
python tools/prepare_belval_streets.py build/belval-act-cache $data
$cameras = (Resolve-Path docs/images/belval/campus-cameras.json).Path
$output = (New-Item -ItemType Directory -Force build/belval-street-views).FullName
.\out\build\windows-release\VulkanSceneRenderer.exe `
  --model "$data/belval-campus-street.glb" --import-scale 1 `
  --render-technique forward-raster --display-mode lit --msaa 4 `
  --hidden --no-ui --screenshot-viewport --validation --no-ray-query `
  --no-ddgi --no-taa --no-bloom --sky gradient --background-color .46 .54 .64 `
  --sky-horizon .65 .75 .85 --exposure 1.14 --tone-map neutral `
  --environment-intensity .76 --directional-intensity 1.4 --width 1280 --height 800 `
  --camera-fov 48 --camera-position 0 800 25 --camera-target 0 0 24 `
  --capture-sequence $cameras --screenshot "$output/campus.png"
```

The [camera sequence](images/belval/campus-cameras.json) clears the initial
selection in frame 1. Frames 2–5 produce the overview, tower, furnace and
hall in order. With the full 310,666,060-byte GLB, the RTX 2080 SUPER run
reported 1,622,489,600 resident texture bytes, 2,133,196,784 peak scene
asset bytes and zero rejected reservations. These values come from
`assetResidency` in the frame telemetry. They exclude other GPU consumers
such as render targets. The run used no [texture cap](gltf-texture-ingestion.md#loading-a-large-texture-set).

## Reproduce the local data

In the data directory, `TERRAIN-SOURCES.md` records the source windows and
exact orthophoto request. `BUILDING-SOURCES.md` and `belval-district-buildings.json`
record the CityGML archives, municipal counts and source IDs. The included
`campus-and-district/prepare_terrain.py` takes the parcel and district DTMs and
outputs the five mixed-resolution tiles. `campus-and-district/native-verification.json`
records the drape, loaded building count and one renderer elevation compared to
the corresponding raster sample on each tile.

Run the native replay from a Visual Studio developer shell with a Ninja Release
renderer build, the Vulkan validation layer and the Python packages NumPy,
Pillow and Rasterio. Set `$revision` to the clean commit used for the build.

```powershell
$data = 'F:/data/site-datasets/belval-district'
python tests/validation/bim_belval_district_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir build/belval-district-replay `
  --expected-revision $revision --path-trace `
  --workspace "$data/campus-and-district/belval-campus-and-district.vsrfederation" `
  --photomesh "$data/photomesh/belval-district-photomesh.glb"
```

The replay moves copies of both the entrance and district workspaces before
opening them. It compares elevations and validity with the source GeoTIFFs,
checks the same entrance profile in both workspaces, and writes viewport captures
and `district-replay.json`. Omit `--path-trace` to use Deferred Raster for the
district views. The path-traced replay verifies adaptive mode and checks both
captures for unsupported ray samples. Add `--recover-surface-budget` with
`--path-trace` to exercise the live editor change from 128 to 512 MiB and check
the viewport before and after the change.

The `photomesh` folder contains the fetch and conversion scripts and a
`PROVENANCE.md` with dependencies and commands. The converter reads the
selected legacy ACT tiles, transforms their vertices to the LUREF site frame
and packs the geometry and JPEG textures in the local GLB. The
`photomesh-verification.json` receipt records source checksums and output
bounds. [ACT source 3D Tiles index](https://acts3.geoportail.lu/3d-data/3d-tiles/mesh3D/mesh3D_2020_v2/Cesium/tileset.json)
