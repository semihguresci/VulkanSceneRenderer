# Offline Belval site section

The example follows a 60 m south-to-north section toward the **Auditoires**
entrance area of the University of Luxembourg's Maison du Savoir in Esch-sur-Alzette.
The university's published waypoint identifies the vicinity of the entrance.
The demo sill is project-authored geometry with a top at 308.80 m on the
terrain source's height reference. [University campus](https://www.uni.lu/en/about/campuses/belval-campus/) · [Auditoires directions and waypoint](https://math.uni.lu/sl2r/2019/info/?l=en)

## Open the example offline

Keep the files in [`examples/belval`](../examples/belval/) together. In
**View → IFC Sources**, choose **Open workspace** under **Workspace** and
open `belval-entrance.vsrfederation`. Expand **Site frame → Site section**.
The saved A–B line links the local terrain crop to the IFC section. Click the
test sill's cut line near station 45 m to locate it in the viewport.

The separate [Belval district 3D map](belval-district-map.md) retains the
entrance section and adds the wider terrain, aerial imagery and surrounding
3D buildings. It also includes an independent textured aerial model.

The workspace uses easting and northing in metres in LUREF / Luxembourg TM
(EPSG:2169), with a local project origin at E 64,131 m, N 63,317 m, H 300 m.
The crop's outer edges run from E 63,881 m to 64,381 m and N 63,067 m to
63,567 m. Section A is (64,072.25, 63,323.25) and B is
(64,072.25, 63,383.25). The demo sill is centred on the terrain sample at
(64,072.25, 63,368.25) and sits 0.25 m above that sample by construction.

## Reproduce the inputs

ACT collected the DTM in 2024 and published the source COG object on
23 December 2024. The INSPIRE catalogue revision of 14 October 2026 defines
the DTM sample height reference as EPSG:9895, the ellipsoidal height
component of LUREF / Luxembourg TM (3D). The source TIFF records EPSG:2169
for the horizontal grid. The workspace supplies the height reference and
metre units from the accompanying INSPIRE metadata. The DTM is CC0 1.0.
[ACT source dataset](https://data.public.lu/en/datasets/lidar-2024-releve-3d-du-territoire-luxembourgeois/) · [INSPIRE metadata](https://catalog.inspire.geoportail.lu/geonetwork/srv/api/records/ef31410a-41ec-440c-97a1-eebb6f6f0e58) · [INSPIRE grid and height reference](https://data.public.lu/en/datasets/r/dba381f8-5972-4601-9330-2bc092199830) · [ACT coordinate systems](https://coordinateconverter.geoportail.lu/)

To rebuild the terrain crop with GDAL, extract the specified full-resolution
source window as local tiled GeoTIFF. `/vsicurl/` reads ranges from the COG.
The national object is 40,131,787,860 bytes and had ETag
`fb8022fef143c4eef334fc495f938b0d-4785`. [GDAL virtual filesystems](https://gdal.org/en/stable/user/virtual_file_systems.html#vsicurl-http-https-ftp-files-random-access)

```powershell
$dtm = 'https://download.data.public.lu/resources/bd-l-lidar2024-releve-3d-du-territoire-luxembourgeois/20241223-093912/MNT_Lidar2024.tif'
gdal_translate --config GDAL_DISABLE_READDIR_ON_OPEN EMPTY_DIR `
  --config CPL_VSIL_CURL_ALLOWED_EXTENSIONS .tif `
  -srcwin 30001 150484 1000 1000 -ovr NONE -of GTiff `
  -co TILED=YES -co BLOCKXSIZE=128 -co BLOCKYSIZE=128 `
  -co COMPRESS=DEFLATE -co PREDICTOR=1 "/vsicurl/$dtm" belval-dtm2024.tif
```

The packaged crop preserves all 1,000,000 Float64 sample values and the
original NoData value of −9999. Its row-major sample data serialized as
little-endian Float64 has SHA-256
`78e5b1ceaf0f1427c1f268af232c348d0640cbff86459164ce8d6f879dc98e31`.
This sample hash can also verify a crop written with a different TIFF encoder.

The building context comes from ACT's CC0 1.0 BD-L-BATI3D Esch-sur-Alzette
CityGML, based on 2023 aerial imagery. The example pins the municipal archive
published on 25 March 2026. The converter keeps full shells for buildings
whose bounds intersect the crop. It converts their LoD2 geometry to IFC4
with `IfcMapConversion` for EPSG:2169. It reads the pinned member's
northing/easting/height tuples and places each building in local coordinates
under the shared project origin. The IFC keeps the source building IDs and
leaves their vertical reference unresolved. ACT2BIM also offers an
IFC4 export in global LUREF coordinates through its email delivery workflow.
[ACT building catalogue](https://data.public.lu/en/datasets/base-de-donnees-nationale-des-batiments-3d-2023/) · [Esch archive](https://data.public.lu/en/datasets/r/66fa94af-f84e-43ea-bbf4-f82dda8ff5bc) · [ACT2BIM](https://geoportal.lu/en/applications/act2bim/) · [IFC export options](https://act.public.lu/fr/actualites/2024/fevrier/update-act2bim.html)

Rebuild the context with [`prepare_belval_context.py`](../tools/prepare_belval_context.py).
Its input is the unpacked `ACT2023v2_bati3d_Esch_sur_Alzette.gml` member. To
retrieve only that member, use the range below from the pinned archive. The
converter verifies the exact source SHA-256 before reading the geometry.

```powershell
$archive = 'https://download.data.public.lu/resources/base-de-donnees-nationale-des-batiments-3d-2023/20260325-134753/act2023v2-bati3d-esch-sur-alzette.zip'
curl.exe --fail --location --range 67-73238593 --max-filesize 73238527 `
  --output act-esch-member.deflate $archive
@'
from pathlib import Path
import zlib

source = Path('act-esch-member.deflate')
if source.stat().st_size != 73238527:
    raise SystemExit('Unexpected compressed member size')
decoder = zlib.decompressobj(-15)
with source.open('rb') as compressed, open('ACT2023v2_bati3d_Esch_sur_Alzette.gml', 'wb') as gml:
    for block in iter(lambda: compressed.read(1024 * 1024), b''):
        gml.write(decoder.decompress(block))
    gml.write(decoder.flush())
if not decoder.eof:
    raise SystemExit('Incomplete compressed member')
'@ | python -
python tools/prepare_belval_context.py ACT2023v2_bati3d_Esch_sur_Alzette.gml belval-context.ifc
```

The Windows viewer rendered all 41 ACT context buildings and intersected
the Maison du Savoir geometry along A–B.
`belval-test-sill.ifc` is the project-owned reference geometry. For a
reprepared crop with different container bytes, register the new local
files and save a new workspace so it records their updated fingerprints.

## Check the section against the source raster

The five stations lie on original sample centres in column 382 of the local
crop. Row and column numbers are zero-based. All heights are in metres on the
source's EPSG:9895 ellipsoidal height reference.

| Station (m) | Source crop row | Source height (m) | Profile height (m) | Profile − source (m) |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 487 | 308.55 | 308.55 | 0.00 |
| 15 | 457 | 308.49 | 308.49 | 0.00 |
| 30 | 427 | 308.37 | 308.37 | 0.00 |
| 45 | 397 | 308.55 | 308.55 | 0.00 |
| 60 | 367 | 308.44 | 308.44 | 0.00 |

The native replay measured +0.2500 m clearance at the authored sill. Choosing
a contour from the ACT building context withheld clearance because its height
reference remains unresolved.

## Windows replay

The Release editor ran on Windows 11 build 26300 with an NVIDIA GeForce
RTX 2080 SUPER, Vulkan 1.4.341, and MSVC 19.51.36260.0. The instrumented
renderer revision was `cf8d3a4285e9b3c141f16a6ab1240a72489b8b55`.
The timings measure completed editor requests with a running editor.

| Request | Elapsed |
| --- | ---: |
| Add authored sill IFC | 0.29 s |
| Add ACT building context IFC | 0.22 s |
| Load 1,000 × 1,000 terrain samples and install mesh | 0.51 s |
| Evaluate and publish the section | 0.22 s |
| Reopen the complete workspace from a relocated copy | 0.66 s |

The raster reader recorded a peak of 18,000,589 bytes and read 64 local
tiles. Peak editor working set was 954,916,864 bytes during creation and
895,021,056 bytes during the reopen in a fresh editor. The replay reopened
all four files from the relocated directory and repeated the profile and
selection checks with Vulkan synchronization validation enabled.
[Machine-readable replay evidence](../examples/belval/belval-replay-evidence.json)

## Measurement scope

The profile comparison checks source consistency. The ACT 2026 GNSS control
catalogue and December 2022 national levelling export contained zero points
inside the crop. A same-position independent ground checkpoint and a surveyed
entrance sill are missing for this example. The small project-owned entrance and
analytic raster remain available for network-free regression testing in
`bim_ifc_federation_windows_runtime_regression.py --section-only` and the
`geotiff_elevation_tests`, `terrain_surface_tests`, `ifc_federation_workspace_tests`,
and `bim_section_cap_builder_tests` suites.
[ACT GNSS control catalogue](https://data.public.lu/fr/datasets/rig-reference-points-for-indirect-georeferencing/) · [ACT levelling catalogue](https://data.public.lu/fr/datasets/points-de-reference-altimetriques/)

## Replay the project-owned site review

Use the native Windows replay to check the same source-aware review in one
offline workspace with an analytic DTM, an orthophoto, two IFC sources and
subsurface evidence. The test renames the entire dependency folder and opens
the workspace in a fresh editor. The map and section recover the same ground
sample and keep the terrain gap and unresolved IFC height visible as such.

```powershell
python tests/validation/bim_ifc_federation_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir build/site-review `
  --expected-revision $revision --site-review-only
```

The standard federation replay also covers survey observations, individual map
tools, and cut and fill. The separate outdoor camera replay checks ground and
surface obstructions with recorded acquisition dates and uncovered terrain.
[Wider Belval map replay](belval-district-map.md#reproduce-the-local-data)
