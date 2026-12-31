# STEP IFC import coverage

The native implementation for [#61](https://github.com/semihguresci/VulkanSceneRenderer/issues/61)
adds conversion, solid operations and explicit import diagnostics. It is a
subset of IFC geometry, with a Manifold mesh Boolean kernel.

Mechanical CAD assemblies can be converted to portable GLB with the optional
[mechanical STEP importer](mechanical-step-import.md).

## Inspect a native STEP IFC model

| Tekla House · full structure | Tekla House · frame detail |
| --- | --- |
| ![Structural frame, roof, floor slabs and foundation piles of Tekla House](images/readme/bim-tekla-native-ifc.jpg) | ![Closer view of columns, diagonal bracing, floor edges and pile heads](images/readme/bim-tekla-detail.jpg) |

These are two views of the same `TeklaHouse.ifc` from
[buildingSMART's pinned example](https://github.com/buildingSMART/IFC5-development/tree/1a63082ada967c683cfacee2005f8f749c8e1b79/examples/Tekla%20House).
Use the STEP IFC file on its own. The companion IFCX is an alternative export
of the same structure. Loading both at the same placement duplicates geometry.
The source covers the structural frame and foundations. It omits furniture
and architectural finishes.

1. Leave **Import scale** at **1×** and choose **File → Open file…**. Select
   `TeklaHouse.ifc`. The importer applies the IFC length unit and converts
   the source up axis. From the command line, use `--model` to load this
   file as the main scene.
2. Check the import report against the [sample counts](#verified-sample-results-2026-10-05).
   This revision imported **10,042 of 10,042 represented products**. That
   count includes mapped instances. A product can also contain several shapes.
3. Use **Go to → BIM** and select a column or brace to inspect its IFC
   properties. Compare the pile heads in the detail view with the row along
   the base of the full structure.

The [gallery settings](images/readme/README.md#capture-and-reproduction)
use path tracing at 512 samples per pixel, OptiX display denoising and a
muted display grade. The gray ground is a shadow receiver added for the
capture. The [two camera positions](images/readme/grades/tekla-capture.json)
produce the full view at frame 40 and the detail at frame 80. For a view
with plan lines, see the [docked editor](current-editor-controls.md#find-a-tool).

## Read a floor plan in Rame Tower

Open `Rame_Tower.ifc` at **1×**. In **Scene Controls → BIM → Spatial Browser**,
choose **Plan** beside **Piano Primo**. Set the viewport camera to
**Orthographic** and **Top**. To see the linework through the slabs, turn
off **Floor plan depth test**. For this comparison the horizontal cut is
at 5.4 m, 1.3 m above the storey.

| Piano Primo before the import fixes | Same view with the fixes |
| --- | --- |
| ![Earlier first floor with interior partitions but missing stairs and side geometry](images/rame-tower/before.png) | ![First floor with stair flights, landings and recovered vault outlines](images/rame-tower/first-floor.png) |

Look for the stair treads in the lower right. The IFC assigns five flights
and four landings to this floor through their parent stairs. The importer
follows unambiguous assembly relationships and keeps direct assignments.
Both plans use the same camera, storey and teal 2.8 px lines in Deferred
raster with 4× MSAA. The overlay derives outlines from imported geometry.

| Exterior | Vertical section with plans |
| --- | --- |
| ![Rame Tower with arched entrance, balconies and roof parapet](images/rame-tower/exterior.png) | ![Cut through three vaults with teal lines at the floor levels](images/rame-tower/section.png) |

For the section, clear the storey filter and set **Floor plan elevation**
to **Source elevation**. The plans follow the IFC storey placements at
0, 4.1, 8.3, 12.55 and 13.7 m. A survey surface assigned to Piano Primo
extends below ground, so using the lowest vertex would place that plan
more than four metres too low. The renderer falls back to mesh heights
when it lacks a unique horizontal placement. The two perspective views
use path tracing at 512 samples per pixel with the curve layer hidden.

The native viewer now draws **1,113 of 1,113 represented products**, up
from 1,025. The report still says **Partial**. Twenty-six products include
surfaces that could not be verified as closed solids. The viewer keeps
readable faces and omits five self-crossing faces on three `Degrado` survey
objects. Those recovered surfaces cannot cut openings or act as Boolean
solids. Strict import continues to require the authored solid orientation.

To repeat the model checks, set `CONTAINER_RAME_TOWER_IFC` to the IFC file
and run the `ifc_tessellated_loader_tests` and `bim_relationship_graph_tests`
CTest targets. The checks cover unique mesh owners, stair membership and
the height of every vertex referenced by the five plan views.

### Inspect the roof

| Before | Corrected geometry, all layers | Structure view |
| --- | --- | --- |
| ![Wall profiles cross the roof and thin faces fill the gaps above the openings](images/rame-tower/roof-before.png) | ![Clear parapet openings with the pale survey overlay still visible at the front](images/rame-tower/roof-all.png) | ![The same parapet without overlapping survey surfaces](images/rame-tower/roof-structure.png) |

These are 4× MSAA captures from the same camera. Look at the gaps along the
tops of the parapet walls. Nearly flush Boolean cuts left opposing sheets
of material across some gaps. The display importer removes only the
overlapping parts from separate operands, within a tenth of the declared
precision and at most 10 µm. The solid used for further cuts stays intact.
The viewer also omits alternate 2D profiles, footprints and 2D axes where a
mesh body already exists. Curve-only drawings and 3D service axes remain.

To inspect the roof, load the tower at 1× and import
[the roof viewpoint](images/rame-tower/roof.bcfv). It hides 22 `Degrado`
survey proxies by IFC GUID. Some lie directly on the masonry, which causes
the pale flicker visible in the middle image. Opening the IFC normally
preserves these survey records.

The model regression checks wall `#220474`. Its bounds and volume were
already plausible with the unwanted sheets. Its surface area fell from
2.29552 m² to 2.00934 m², matching the reference within 0.001 m².
As a separate check, we projected the 274 non-proxy products extending
above 13.84 m into the 1080 × 1080 exterior camera. The two silhouette
masks differed at 702 pixels before the fix and two afterwards. This
comparison only measures the outline of products with geometry. Both
readers miss the same walls when an IFC export omits their shapes.

### Restore the four roof corners from the companion OBJ

| Published IFC | Display copy with OBJ surfaces |
| --- | --- |
| ![The front left corner has a floating moulding above a missing wall](images/rame-tower/corner-ifc.png) | ![Masonry joins the moulding and surrounds the narrow window](images/rame-tower/corner-restored.png) |

The IFC contains 32 `IfcWall` records without a shape. Sixteen belong to
the four roof corners. At the front left, `#216323` has a placement,
material and two openings, but its `Representation` is `$`. The companion
OBJ contains the crown in `Entity_53_Mesh_0`. The two notch positions and
the wall placement agree to within 0.001 mm. The shorter front parapet
between the corners is unchanged.

To reproduce the right-hand view, put the original IFC and OBJ from
[Zenodo](https://zenodo.org/records/10937432) together. With IfcOpenShell
and NumPy installed, run the following from the repository root, adjusting
the paths to the two inputs and choosing an unused output path.

```powershell
python tools/restore_rame_tower_corners.py Rame_Tower.ifc "Torre del Rame.obj" Rame_Tower_roof.ifc
```

The optional tool verifies both SHA-256 hashes before using the 16 known
matches. It writes the 733 triangles in each wall's local coordinates,
preserves the IFC identifiers and marks the eight existing notches as
[`Reference` openings](https://standards.buildingsmart.org/IFC/DEV/IFC4_3/HTML/lexical/IfcOpeningElement.html).
The renderer retains these relationships and subtracts only the openings
that need cutting. Open `Rame_Tower_roof.ifc` at 1× with the same
[roof viewpoint](images/rame-tower/roof.bcfv). The review copy draws
1,129 products and retains the same partial imports as the source. The added
faces have open edges. Use them for visual review only and exclude them
from solid volume calculations. The other 16 unrepresented walls stay
unchanged.

These captures use the IFC and, for the restored corner, the OBJ by Josefina
Garcia-Leon, Patrizia Murrieri and Manuel Torres Picazo,
[HBIM models in IFC and OBJ format](https://zenodo.org/records/10937432),
licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).

## What the public IFC samples cover

The display importer was exercised on the
[community sample files](https://github.com/buildingsmart-community/Community-Sample-Test-Files/tree/9246c02f479e39f928ce11545f89c9b53023a932)
and [IFC5 examples](https://github.com/buildingSMART/IFC5-development/tree/1a63082ada967c683cfacee2005f8f749c8e1b79/examples).
The CPU checks covered 181 standalone STEP files, 28 STEP files extracted
from archives, and 47 IFCX files. Extract archives before opening them.
Product counts include separate drawable products. The alignment's own
station profiles and terminal markers are evaluated with the parent curve.

Of the 209 STEP files, **190 produced drawables**, up from 189. Of those,
135 had no import diagnostics and 55 were partial. The additional drawable
comes from the air-terminal library object, which has a shape without a
product instance. Thirteen files with represented products produced no
geometry, and six had neither represented products nor drawables.
All 36 standalone IFCX scenes produced drawables. The remaining
11 are site, schema or dependent layers. These are import results. The
roof comparison above separately checks the shape of the rendered model.

| Sample | What to check in the viewer |
| --- | --- |
| Linear placement of signals | Both signals sit along the railway. The horizontal scene spans roughly 933 × 428 m. The projected survey offset remains available for coordinate readout. |
| Roadway | All 368 drawable products load. The report flags 226 recovered products. Lightly warped polygons retain their 3D vertices, and invalid faces remain omitted. |
| IFC Hero | All 48 STEP products produce geometry. Seven still have surface diagnostics. |
| Old Faithful interchange | All 303 products load. The 73 horizontal sectioned solids follow the road grades through the bends. The earlier import showed the alignment curves with these solids missing. |
| Air terminal | The hollow diffuser narrows to half its initial dimensions. The duct and diffuser both draw, including the opening through the diffuser. |
| Slab openings | `slab-openings.ifc` draws a single slab with a through opening and a recess. Its two `IfcOpeningStandardCase` records act as cutters and stay available for navigation. |
| Georeferencing TIN | The nine terrain examples preserve elevation. The common surface has 1,407 visible triangles and the one-hole variant has 1,356. Negative [IFC terrain flags](https://ifc43-docs.standards.buildingsmart.org/IFC/RELEASE/IFC4x3/HTML/lexical/IfcTriangulatedIrregularNetwork.htm) exclude faces without shifting the colours of later triangles. |
| Weka Hills GI | All eight borehole segments retain their native curves and 96 non-collapsed picking triangles in mesh space. |

The report distinguishes unsupported geometry from geometry drawn with
warnings. Some archived advanced faces have inconsistent trims, missing
surface references or invalid edges. If an omitted association has an
explicit 3D master curve, display import can use that curve after the
edge, trim and surface checks pass. The recovered faces remain excluded
from solid operations. Strict imports retain the original validation.

For the optional native regressions, point `CONTAINER_IFC_SAMPLE_ROOT` at
the IFC5 `examples` directory and `CONTAINER_IFC_BREP_SAMPLE_ROOT` at
`IFC 4.0.2.1 (IFC 4)/ISO Spec archive` in the community collection. Run
`ifc_tessellated_loader_tests` and `ifcx_loader_tests` with CTest.

## Review several IFC disciplines together

Open **View → IFC Sources**. Add the architectural or survey reference file
first, then add the other native `.ifc` files. Each row has its own visibility
and display name. Select a row and use **Reload source** to read its saved file
again. Expand **Relink source…** to choose a replacement file for that row.
Visibility and placement changes use the retained imports. A failed reload
keeps the last usable geometry and the selections in the other sources.

The first file defines the workspace's local engineering frame. For files with
valid `IfcMapConversion` evidence in the same coordinate reference system,
the renderer aligns each source in that frame using the authored units and
double-precision transforms. The source row explains when evidence is missing.
For an unplaced file, enter translation in project metres and rotation in
degrees in the placement controls. If its IFC length unit is unknown, also
enter metres per authored unit. Use `0.001` for millimetres and `1` for metres.
The viewport uses Y-up project axes. A placed source keeps its saved transform
on reload. Review its placement if the replacement changes its coordinate
frame.

Save a `.vsrfederation` workspace from the panel. It stores file references
relative to the workspace when possible, source keys, visibility, placement,
and the selected occurrence's source revision. Keep the same file layout when
moving the workspace. On open, a missing or modified file is reported on its
row. Use **Reload source** to accept its current revision or **Relink source…**
to use a new path.

Use **View → IFC quantity takeoff** to total authored quantities across
verified sources and inspect each contributing product.
[Try the two-wall example](ifc-quantity-takeoff.md#try-two-walls-with-the-same-globalid).

A saved [quantity takeoff](review-project-format.md#ifc-quantity-takeoff)
selects workspace version 13. Its required `takeoff` object preserves the
calculation definition, the input revisions and current and unresolved
product identities. Each input records the IFC file fingerprint under its
workspace source key. Relinking leaves the previous evidence intact.
Version 13 allows a null `site`, an optional terrain link on a map selection
and an optional calibrated `captureView`. Versions 1–12 open without a
takeoff and keep their original size limits. Version 13 uses the
[32 MiB default metadata budget](bounded-json.md#default-budgets).

BIM inspection shows the source name, authored STEP identifier, and IFC
GlobalId. Selection sets and editor BCF viewpoints retain the source-qualified
occurrence so models with matching GlobalIds can be reviewed independently.
BCF selections and visibility exceptions in a federation require the
source-qualified `AuthoringToolId` that the editor writes. Close the federation
before opening a standalone model or `.vsrproject` review.

Restoring a saved viewpoint or importing its BCF returns control to the
viewport camera and applies the saved view, including when a glTF camera is
selected.

### Register site layers and check alignment

Expand **Site frame** in **IFC Sources**. A verified projected map conversion
from the first IFC can supply the initial frame. Use **Apply site frame** to
set the projected reference, easting, northing, height, and +X orientation
from your survey control. Leave the height reference blank if it is unknown.
In the BIM inspector, pick a point to read its project position and projected
site coordinates. Verified heights are identified separately.

Under **Layer references**, register a terrain, imagery, or survey data file.
Provide its projected reference, easting/northing axis order, and metres per
input unit. For a different horizontal reference, reproject the data to the
site reference before registration. The registration records the file
fingerprint and the applied project transform for use by site layer importers.
For a layer in a different known height datum, enter a surveyed offset in
metres and document the conversion method.

When you change the site height datum, **Apply site frame** lists any layer
offsets tied to the previous datum. Confirm to clear those offsets and
apply the new frame. The workspace keeps its layer references, control
points and section settings. Layers in the new site datum use their
native heights. Layers in a different datum need a documented conversion
for verified height comparisons.

To update an existing registration, expand its row under **Layer references**
and open **Edit height offset**. Enter the offset in metres and its survey
method, then choose **Apply offset**. Use **Clear offset** to remove a stored
conversion. The edit updates the layer's qualified heights and its linked
section and control checks. Save the IFC workspace to keep the edit.

Under **Control checks**, use a viewport pick or enter the project position.
Enter the corresponding observed point in the layer's original axis order
and units. The check displays horizontal distance and signed easting and
northing residuals. A signed height residual appears when the references can
be compared. Save the workspace to keep the control points and their source
revisions. A changed layer file or IFC placement marks its saved checks stale.

For a Gaussian-splat scan with survey controls or a supplied metric placement,
open **Layer references → Neural site captures**. Follow the
[surveyed capture guide](neural-site-captures.md) to register and save it
with the IFC, terrain, and orthophoto.

### Open a terrain elevation window

In **Layer references**, choose **Terrain**, browse to a local `.tif` or
`.tiff`, and choose **Ground (DTM)** or **Surface (DSM)**. Register each model
with its own name and visibility. Enter a zero-based first column and row and
the crop's width and height. Leave the crop size at zero to load up to
256 × 256 samples from the requested start. Supply metres per elevation unit
when the file omits the elevation units. **Raster settings** updates the crop.
The workspace retains up to 1,048,576 source samples across its terrain crops,
with up to 1,024 samples along either axis of a crop.
The workspace saves the crop, raster metadata, and a SHA-256 receipt for the
metadata and selected samples. Reopening checks that receipt using the same
window reads.

The local reader supports tiled single-band projected GeoTIFF and COG
elevation rasters, including classic TIFF and BigTIFF, uncompressed and DEFLATE
tiles, declared NoData and an internal tiled validity mask. It reports
unsupported layouts at registration. To prepare another layout locally, use
an offline GDAL import or reprojection to produce a tiled, single-band,
DEFLATE GeoTIFF in the site's projected reference. Preserve the source NoData
and height reference when preparing it. [OGC GeoTIFF standard](https://docs.ogc.org/is/19-008r4/19-008r4.html) · [GDAL GeoTIFF driver](https://gdal.org/en/stable/drivers/raster/gtiff.html)

Terrain draws use stitched levels of detail with the crop and NoData edges
held fixed. A terrain pick intersects the original raster's centre-to-centre
triangles. Only cells with four valid samples participate. **Export terrain
samples** writes the original crop to a new CSV with the raw elevations,
units, sample coordinates, and validity flags. Picks and exports show a site
height only with a verified height reference or documented conversion.

### Compare existing and proposed ground

Register two **Ground (DTM)** crops in the same projected CRS and horizontal
units. Each crop needs a named height reference that matches the site datum
or has a documented constant offset to it. In **View → IFC Sources → Site
frame → Cut and fill**, assign the **Existing** and **Proposed** roles. Edit
the site boundary as a simple polygon in easting and northing metres. **Use
raster overlap** starts with the overlapping crop bounds. With rotated
rasters, the bounds can include areas outside the actual crop footprint.

Choose the reporting cell size in metres, and optionally set a vertical
tolerance. The north-up grid starts at the southwest corner of the boundary
bounds. The analysis clips both original piecewise-linear surfaces to the
boundary and reporting cells, including partial cells. It uses the same
triangles as a full-detail terrain pick. Both crops need four valid samples
in each contributing raster cell. Uncovered ground inside the boundary is
reported as unknown area and contributes no volume. Area uses the horizontal
projection in m². Changing the reporting cell size changes the map's
aggregation. Terrain visibility and render level of detail have no effect.

The map shows mean **proposed minus existing** elevation in metres over each
cell's covered area. Cut and fill volumes are integrated separately in m³,
and net volume is fill minus cut. At or within the optional tolerance, a
depth contributes zero volume. Outside the tolerance, the full depth counts.
The map's mean still shows the measured difference. A change to an input
crop or the site frame clears the current comparison. The JSON report
records the ordered inputs and crop SHA-256 receipts, coordinate references,
height conversion, boundary, grid, settings, and per-cell quantities.

The synthetic terrain tests check quantities to within 10⁻⁹ m² or m³ and
depths to within 10⁻⁹ m. The Windows GeoTIFF replay uses an absolute tolerance
of 10⁻⁸ in those units. These tolerances check numerical integration of the
fixtures. In practice, the survey accuracy, cell spacing in the source
rasters, and height datum conversion determine the confidence in the result.

### Open the linked Site Map

Set the site frame in **IFC Sources**, then open **View → Site Map**. Use
**Register overlay** to browse to a local PNG or GeoJSON file. Enter the
projected EPSG reference used by the site frame. Both file types use easting
and northing in metres. The optional source date and scale appear in the
layer legend.

- Use an 8-bit RGB or RGBA PNG with a same-name `.pgw` world file in the same
  folder. The six world-file values `A, D, B, E, C, F` locate pixel centres
  and support rotation and skew. Fully transparent pixels represent imagery
  NoData. Crop large images before import.
- Use a projected GeoJSON `FeatureCollection` with a named EPSG CRS in the
  top-level `crs` member. Give each feature a stable, unique string or numeric
  `id` in the feature or its properties. The map accepts points, lines and
  polygons, including multiparts. Feature attributes appear when you pick a
  matching feature.

Prepare files in the site CRS before import. For example, use GDAL locally
to reproject an 8-bit RGB orthophoto and a vector layer with stable `id`
values to EPSG:25832. Choose a crop and resolution that fit the map before
exporting. [GDAL PNG driver](https://gdal.org/en/stable/drivers/raster/png.html) ·
[GDAL GeoJSON driver](https://gdal.org/en/stable/drivers/vector/geojson.html)

```powershell
gdalwarp -t_srs EPSG:25832 -dstalpha input-rgb.tif orthophoto-utm.tif
gdal_translate -of PNG -co WORLDFILE=YES orthophoto-utm.tif orthophoto.png
Rename-Item -LiteralPath orthophoto.wld -NewName orthophoto.pgw
ogr2ogr -f GeoJSON mapped.geojson input.gpkg -t_srs EPSG:25832 -dim XY -lco RFC7946=NO -lco ID_FIELD=id
```

PNGs are limited to 4,096 pixels per side and 64 MiB per file. The workspace
can load up to 16,777,216 decoded orthophoto pixels. GeoJSON files are
limited to 16 MiB each, with up to 16,384 features and 100,000 coordinate
pairs across the workspace. When the combined extent exceeds 4,096 pixels per
side on the source-aligned grid, the map and terrain drape fit the full extent
within the display budget, reducing preview resolution as needed. Source
pixel picks still use the original images and their world files. When a
display pixel spans multiple source pixels, their covered areas contribute
to the preview color and opacity. Fully transparent source pixels represent
NoData and contribute neither.

Zoom and pan the plan, or use **Fit map** to return to the full extent.
**Centre on pick** brings the selected location back into view. The top
layer draws over layers below it. Expand a layer to change opacity and order.

Click the map to locate a point in the 3D viewport. Nearby visible vector
features can snap a map click to their geometry.
A point outside the visible viewport, including behind a dock or the floating
Site Map, is brought into view. The camera keeps its current zoom when it can
pan to the point at the current depth. A point without a terrain elevation uses
the site origin height for its hollow viewport marker.
A terrain pick in the viewport places the map point at the picked easting and
northing and reports the picked terrain layer's height. Saved workspaces retain
that layer with the map point. A direct map click samples ground terrain first.
The point readout shows the terrain source, imagery coverage, and elevation,
with the source pixel and feature attributes when available. Terrain draping
uses orthophotos and ordinary vector overlays. Layers marked **Regional geology
context** appear in the
Site Map and its feature picker. If the regional overlays exceed the map
drawing budget, the map and terrain keep the ordinary layers visible. Hide
or crop regional overlays to bring their features back into the preview.
Save the workspace to keep layer paths, presentation settings and the map
selection. Keep the PNG and its world file together when moving the workspace.

### Inspect a terrain and IFC site section

In **IFC Sources → Site frame → Site section**, expand **Section line** and
choose a registered terrain crop. Enter A and B as easting and northing in
metres, or pick a point on IFC or terrain in the viewport and use that point
for either endpoint. **Create section** shows the directed A–B line in the
viewport and opens the profile. Edit either endpoint and choose **Apply
section line** to move the cut. **Reverse section** swaps the endpoints and
measures from the other end. **Save workspace** stores the directed line and
terrain reference in the `.vsrfederation` file.

The profile shows station along the finite line and elevation in metres.
Terrain follows the original raster triangles, including gaps from NoData or
the crop boundary. IFC uses the original geometry that intersects the same
vertical plane. Click an IFC line to select its occurrence and mark the station
in the viewport. Click elsewhere in the profile to locate a station. The
profile reports IFC elevation minus terrain elevation only when both use a
verified common height reference and terrain is present at that station.
The displayed vertical exaggeration describes the chart scale. Resizing the
panel or changing viewport detail leaves the measured values in metres.

Open the ready-to-use 500 m terrain crop and IFC section in the
[offline Belval example](belval-site-section.md).

### Inspect boreholes and interpreted surfaces

Open **IFC Sources → Site frame → Site section** and expand **Geology
evidence** to register a local `.vsrgeology` file. The file and site must
use the same named projected CRS. Matching height references let the editor
place the evidence on the section. For a different named datum, enter a
documented constant conversion from source heights to the site datum. The
sources panel retains diagnostics and the file fingerprint for review.

Set the **Borehole corridor half-width** and apply it to the section. The
default includes collars up to 2 m on either side of the A–B line, including
both end stations and corridor edges. Positive lateral offset is to the
left when looking from A to B. Click a plotted record or choose it in the
evidence inspector to see measured depths, elevations and source metadata.
The station zoom and pan controls change the view of the same evidence.
Saving the workspace keeps the source references and corridor. On reopen,
a source with a changed SHA-256 generates a diagnostic.

Each vertical borehole column uses collar elevation minus measured depth.
An unlogged interval appears as a gap. Invalid or overlapping intervals
are excluded with diagnostics. Deviated holes retain their original log
metadata for inspection and are flagged as unsupported. Independently
interpreted surfaces are cut directly from their supplied triangle meshes
at the section's centre plane and clipped between A and B. The inspector
shows each surface's source, scale and vertical uncertainty when supplied.
Changing the corridor filters collars and leaves the supplied surface
intersections unchanged. Borehole observations remain separate columns.

The [synthetic entrance logs](../tests/fixtures/site-geology/entrance-geology.vsrgeology)
work with the [entrance IFC](../tests/fixtures/bim/site-section-entrance-millimetres.ifc)
and the [terrain raster](../tests/fixtures/terrain/ramp-cross-tile.tif).
Load a ground crop starting at column 12, row 4 with size 16 × 12. Place
the section from E 450027, N 5409984.5 to E 450043, N 5409984.5 with a
1 m borehole half-width. Both vertical logs, their observed and missing
intervals, and the independent horizon appear alongside the foundation.
The [synthetic regional unit](../tests/fixtures/site-geology/regional-geology.geojson)
can be registered in **View → Site Map** with **Regional geology context**.
The municipal catalogue contains separate regional map and borehole
layers. [Esch-sur-Alzette geodata catalogue](https://map.geoportail.lu/communes/Esch-sur-Alzette/?lang=fr)

#### Geology file format

Use JSON with `format` set to `VulkanSceneRendererSiteGeology` and
`version` set to `1`. Declare `horizontalReference`, `verticalReference`,
`horizontalMetresPerUnit`, `elevationMetresPerUnit` and
`depthMetresPerUnit`. Coordinate arrays are easting, northing and height.
Depth is positive down from the collar. Every record has a stable `id`
and a `source.reference` citation. Optional source fields are
`scaleDenominator` and `verticalUncertaintyMetres`.

- `boreholes` records contain `collar`, `direction` (`vertical` or
  `deviated`), optional `totalDepth`, and `intervals` with `from`, `to`
  and `lithology`. With no total depth, the log extent ends at the last
  reported depth. The section reports missing evidence only within that
  known extent.
- `surfaces` records have a `name`, `vertices` and `triangles`. Each
  triangle contains three zero-based vertex indices. Supply the original
  interpreted geometry and cite its source.

Files are limited to 8 MiB each and 32 MiB across loaded geology sources
in the workspace. The section clips mesh intersections with a 10⁻⁸ m
coordinate tolerance. This is a numerical tolerance for the geometry.
Field accuracy depends on the source evidence and datum alignment.

### Inspect survey observations in a site section

Register an XYZ survey against a placed IFC source, then open **IFC Sources →
Site frame → Site section**. Under **Section line**, set **Corridor half-width
(m)** and apply the line. The default accepts points within 0.5 m on either
side. The corridor includes both A–B endpoints and both side boundaries.
Station runs from A toward B. Positive lateral offset lies to the left when
looking toward B. Save the IFC workspace to keep the corridor with its line.

**Section layers** controls terrain, IFC intersections, measured points, and
IFC deviation evidence. The survey strip shows which station bins contain
accepted measurements. Empty bins remain unobserved, and gaps in the terrain
are marked separately. The chart previews up to 8,192 measured points and
independently previews up to 8,192 IFC matches. Pick a plotted point or enter
its original sample index to inspect its raw XYZ, station, elevation, and
lateral offset. The selected observation has a viewport marker. **Frame
measured sample** centres the 3D view on its original registered position.

The signed survey-minus-terrain residual uses the terrain at the point's
projected station on the section centreline. It is available when the survey
target and terrain share the site's verified vertical reference and that
station has valid terrain. The IFC deviation is an unsigned 3D distance
from the measured position to the matched design surface. Run **Analyze
deviations** in Survey Registration to add matches and ambiguous candidates.

In **Export section survey**, save a CSV with all observations in the current
corridor. When only the IFC deviation layer is enabled, the export includes
observations with at least one IFC candidate. The first record has type
`metadata` and carries JSON with the section, coordinate conventions,
registration, source fingerprints, terrain crop, and comparison settings.
Records of type `observation` contain the original sample and projected
coordinates, the two independent residual fields, and available IFC matches.
Rows with no qualified terrain at their station leave terrain fields empty.

### Register measured survey points

Open **View → Survey Registration** and choose the placed IFC model as
**Target IFC source**. In **Files**, browse or enter a local `.xyz` path.
Set the input axis order to **Easting, northing, height** or **XYZ with Y up**
and enter metres per source unit. Use `1` for metres or `0.001` for millimetres.
**Load XYZ** reads the file. Each data line contains whitespace-separated
finite `X Y Z` values, with optional integer `R G B` in the range 0 to 255.
Use a file up to 256 MiB, with at most 2,000,000 samples and 256 bytes per line.
The Registration tab shows the bound IFC source. Load the XYZ again to
register the same samples against a different source.

In **Registration**, choose **Add landmark** and enter the original sample's
zero-based index and its corresponding project XYZ in metres. You can pick
geometry on the target IFC and use **Use picked IFC point** to fill the
target. Add at least three non-collinear fit pairs and use **Fit landmarks**.
Mark independent pairs as **Held-out check** to evaluate alignment at those
locations. The rigid fit holds the entered unit scale fixed. The alignment
report shows fit and check RMS separately and gives the signed survey-minus-target
residual for each pair. [Horn's absolute orientation method](https://people.csail.mit.edu/bkph/papers/Absolute_Orientation.pdf)

To enter a known alignment, expand **Supplied pose**. Translation places the
first recorded sample in project metres. Rotation applies about the project X,
Y and Z axes in that order after rebasing and converting the input axes and
units. Use **Apply supplied pose** to use the entered transform. Any landmark
pairs entered with that pose provide residuals for review.

The editor rebases around the first sample in double precision. The viewport
displays up to 100,000 samples. **Point inspector** reads every original
sample by index and shows its recorded XYZ and, after alignment, its project
XYZ. **Frame sample** moves the viewport to the inspected location, including
samples outside the display subset. **Show survey points** controls the
point cloud's visibility. Use **Undo** and **Redo** for registration edits.

In **Files**, use **Save sidecar** to write the alignment to a `.vsrsurvey`
file up to 128 KiB. The sidecar records the cloud and IFC paths, their
fingerprints, the IFC placement, the units, the landmark pairs and the rigid
transform. Reopen it with the matching IFC source placed in **IFC Sources**.
If more than one placement matches, choose the intended target before
opening the sidecar.

### Compare measured points with IFC surfaces

Open **Survey Registration → Deviations** after applying a registered pose.
Enter the comparison settings in millimetres and select **Analyze deviations**.
The worker uses the bound IFC revision and placement, including a retained
target you have hidden. Each point is compared in project metres to the
closest point on an eligible IFC triangle within the search radius. The
distance is unsigned. The occurrence identity uses the workspace source and
the IFC occurrence in that recorded revision. If a different occurrence inside
the search radius is within the ambiguity margin of the closest distance,
both design points remain inspectable and
the sample is excluded from the per-occurrence distance statistics and
coverage. Samples outside the search radius remain unmatched.

Choose **Tolerance heatmap** to see how far measured points are from the
design. Choose **Surface coverage** to see design locations that have nearby
unique measured evidence for the same occurrence. A probe counts as observed
when that evidence is within the coverage radius in 3D. The comparison uses
deterministic area-weighted probes with nominal area `radius² / 4` and at least
one probe per eligible triangle. Large surfaces may use a coarser probe density
at the 2,000,000-probe limit, while the requested evidence radius still applies.
Coverage is a sampling estimate. A wall with zero observed probes reads as
**Unknown**. The solver accepts up to 1,000,000 source triangles and diagnoses
queries that exceed its distance-test limit.

Select an IFC occurrence to see unique and ambiguous sample counts, number
above tolerance, median, 95th percentile, maximum distance, and observed
coverage. **Isolate occurrence evidence** filters the preview points and
probes while the design stays visible for context. Inspect the largest
deviation or enter an original sample index to read the measured and design
positions. **Frame matched pair** locates them together in the viewport.
The viewport draws up to 100,000 preview points for the selected layer.
The inspector keeps access to every analyzed sample.

**Export deviation report** writes a JSON summary with both input fingerprints,
the registration and units, comparison settings, observed probe and area
counts, representative samples per occurrence, and the inspected sample when
selected. Keep the referenced XYZ and IFC files to reproduce the comparison.
Reports record runtime and estimated solver working memory. An accepted pose
edit or a change to the bound design revision, placement, or units clears
the comparison so it can be recomputed against the new state.

## Export a semantic scene for robotics

`BimRoboticsScene` reads native IFC STEP or IFCX on the CPU and writes a
versioned JSON manifest without opening a window. Build the tool and choose a
source namespace that stays stable for the dataset.

```powershell
cmake --build out/build/windows-release --config Release --target BimRoboticsScene
.\out\build\windows-release\BimRoboticsScene.exe "TeklaHouse.ifc" "tekla-robotics.json" "tekla-house"
```

The manifest includes authored GUIDs and source occurrence IDs, IFC classes,
product world placements, separate drawable representation placements, and
spatial relations. Project, site, building, storey, space, wall, slab, door,
and opening records can survive without drawable geometry. Native STEP
relations retain containment, aggregation, nesting, opening and filling
roles and physical space boundaries. Metric opening bounds are included when the
source cutter geometry and its placement are available. IFCX preserves explicit
composition links, unambiguous typed space-boundary references and any authored GUIDs. Its
stable IDs include the composition path, so repeated GUID instances stay
distinct as instances are added or removed. When a GUID is unavailable, the
ID uses the source occurrence.

Native STEP reads the project's supported length unit and composes nested
local placements. IFCX files such as Tekla House may contain neither authored
GUIDs nor length units. The manifest preserves that evidence and leaves
metric matrices `null` when the metre scale is unknown. For a source whose
scale you have verified, pass `--metres-per-renderer-unit N`. Missing or
unsupported product placements are also `null`. The loader reports unresolved
relations and ambiguous storeys under `diagnostics`. [Coordinate contract](coordinate-conventions.md#semantic-bim-export-for-robotics)

The manifest records source relationships and authoring gaps. For doorway
clearance and room connectivity, use the separate collision report.
[BIM room connectivity graph](physics-integration.md#export-a-bim-room-connectivity-graph)

Set `CONTAINER_IFC_SAMPLE_ROOT` to the buildingSMART examples directory to run
the optional Tekla checks within `bim_robotics_scene_tests`.

## Import results

`dotbim::Model::importReport` contains the STEP importer result. The BIM manager
retains it for the inspector, model-load status, logs and capture telemetry.

| Result | Meaning |
| --- | --- |
| Complete | Represented products produced drawable geometry without traversal/conversion warnings. |
| Partial | Usable geometry was retained, but some product shapes were omitted or could not be evaluated. |
| Failed | No drawable product geometry was produced. Loading fails with a diagnostic instead of opening an empty scene. |
| Unreported | Another loader did not supply this STEP coverage report; it does not imply completeness. |

Counts refer to products with a product definition shape, excluding opening
elements that are subtracted from their hosts. One product may generate several
color groups, and one representation may be instantiated by several products.
`importedProducts + skippedProducts = sourceProducts`; `partialProducts` is a
subset of imported products. Warning counts are distinct product/entity pairs,
not a count of unique source entities or missing rendered objects.

Each warning records the representation type, STEP entity ID, product ID, GUID
and reason. Failed extrusion diagnostics also identify their profile entity.
The inspector exposes all warnings in a scrolling list; screenshot/GFXReconstruct
telemetry contains aggregates to avoid copying thousands of diagnostics each
frame. The optional sample review test exports the full diagnostic inventory.

An entirely unsupported product cannot fall back to displaying its raw Boolean
operands as unplaced geometry. Existing prepared IFCX sidecar recovery remains
available after a failed STEP import, but the report explicitly identifies the
failed STEP import and the IFCX file being displayed.

Runtime failure checks verify both paths: a Boolean-only product with open, non-solid operands
exits with its shape/product IDs in the error; the same source with a prepared
sidecar displays IFCX geometry while retaining the failed STEP result. Both
checks are free of validation and synchronization errors.

## Representation coverage

| Representation | Coverage and limits |
| --- | --- |
| `IFCTRIANGULATEDFACESET` | Triangles, indexed colors and optional `PnIndex` remapping. Invalid coordinate/index rows reject the face set atomically. |
| `IFCPOLYGONALFACESET` | Planar convex/concave faces, indexed polygonal faces with voids, indexed colors, optional `PnIndex`. Authored outer-face winding is retained. |
| `IFCFACEBASEDSURFACEMODEL` | Connected face sets preserve holes, orientation and colors. Display import draws repeated references in a set once. For slightly warped fittings it can triangulate a projection within 0.5 mm and 2.5% of the face extent while retaining the original 3D points. The report gives the number of skipped faces or sets and the first reason. Valid neighboring faces remain visible. These surfaces cannot cut openings. |
| `IFCFACETEDBREP` | Connected closed shells with planar polyloop bounds, holes and per-face colors. Display import can reverse an inward outer shell if it passes the same closure, volume and connectivity checks. Invalid shells retain readable faces as flagged surfaces. |
| `IFCEXTRUDEDAREASOLIDTAPERED` | The end area must derive from the starting profile by positive uniform scaling and translation. Both caps share edge samples with the walls, including inner rings. |
| `IFCSECTIONEDSOLIDHORIZONTAL` | The supported IFC4.3 form uses matching closed polyline areas at increasing stations on a bounded 3D directrix, with default linear placements and no offsets. The loader interpolates sections by horizontal distance and validates the capped mesh before drawing it. |
| `IFCFACETEDBREPWITHVOIDS` | Faceted outer shells with inward-facing cavity shells. Cavities must be strictly enclosed, disjoint and unnested. Repeated shells/faces, open shells and incorrect winding reject atomically. |
| `IFCADVANCEDBREP`, `IFCADVANCEDBREPWITHVOIDS` | Planar and curved `IFCADVANCEDFACE` geometry on planes, cylinders, spheres, tori, explicit-knot polynomial/rational spline surfaces and supported extrusion/revolution surfaces. Shared `IFCEDGECURVE`/`IFCORIENTEDEDGE` topology, face holes, periodic bands with independent seams, seam curves and cavity validation are retained. Authored spline trims can use either periodic axis and primitive doubly periodic bands. Spherical pole vertex loops, pole-crossing edge loops and closed spherical faces with a single ordinary edge bound mesh through regular local charts. Edge vertices trim their native 3D curves. The importer checks SameSense, boundary orientation, surface membership and opposite edge reuse. |
| `IFCEXTRUDEDAREASOLID` | Arbitrary supported closed 2D curves with voids, sharp/rounded/hollow rectangles, circles/hollow circles, ellipses, trapezia, capped straight and circular-arc centerlines, disjoint area composites and L/U/I/asymmetric I/C/T/Z sections. Caps and side walls face outward, including negative extrusion directions. |
| Profile curves | Closed 2D polylines/indexed arcs, conics, B-splines, trims and composites use the shared curve evaluator, with at most 4,097 sampled points. Repeated consecutive polyline points are removed. Profiles must pass planarity, closure, intersection and triangulation checks. |
| `IfcDerivedProfileDef`, `IfcMirroredProfileDef` | Transform already-supported parent profiles after their 2D placement. Translation, rotation, uniform/non-uniform positive scales and axis mirroring are supported, including nested chains. Extruded profiles retain inner loops and outward winding; swept-surface curves retain source domains, periods and section tags. Parent/profile types must agree. |
| Opening relations | Analytic rectangular through-openings, with Manifold subtraction for supported closed solids including circular, rotated and overlapping cuts. Source placements/mapped transforms are applied in host coordinates. Failed cuts retain the original host with diagnostics; cut faces inherit the host material. |
| Mapped instances | Existing representation maps, local placements, uniform/non-uniform and mirrored transforms. Units, source IDs, GUIDs, semantic metadata and supported surface colors are retained. |
| Boolean/clipping results | Nested union/difference/intersection of supported closed, oriented mesh solids; plane, boxed and polygon-bounded half-space difference/intersection honors IFC agreement flags. Cycles, invalid operators, open/nonmanifold operands and unbounded unions are rejected with diagnostics. Styled results override operand colors; otherwise source face colors are retained. |
| `IfcSweptDiskSolid` | Solid/hollow disks on bounded 3D curves, including splines, closed loops and mitered C0 joins. Explicit extents retain the directrix's source parameter domain. Straight and open tangential line/arc paths retain their analytic conversion. Disconnected paths, detected tube overlaps, curvature folds, turns above 120 degrees and segments too short for their miters reject atomically. |
| `IfcSweptDiskSolidPolygonal` | Polyline or omitted-segment indexed-polycurve directrices, optional circular fillets, hollow walls and closed seams. Omitted fillets retain mitered joins. Radius/segment constraints and tangent-extent overlap are checked; adjacent fillets may meet exactly. |
| `IfcSectionedSurface` | Drawable open meshes and pcurves between placed open cross sections on a 3D directrix. Tagged breaklines can appear and disappear at authored zero-width tips. Guides can bind to open cross profiles, including a contiguous temporary tag run, or to indexed profile point tags. Compatible planar, nonplanar and curved sharp joins use shared half-angle miters. |
| `IfcSurfaceOfLinearExtrusion`, `IfcSurfaceOfRevolution` | Drawable open surface charts and pcurve/advanced-face bases. Centerlines, rounded rectangles, hollow circles and rectangles, and disjoint composite `CURVE` members retain their own domains and placements. A standalone revolution can include one certified smooth endpoint on the axis. |
| Auxiliary curves | Native lines and authored metric strokes for the concrete IFC 4.3 curve families listed below, including curves inside `IFCGEOMETRICCURVESET`. Closed paths retain their final segment; independent paths remain separate. Mapped instances, placements, units, source fonts, numeric model-space widths, colors and product identity are retained. Unbounded curves require explicit trims or segments. |

Polygon triangulation uses Mapbox Earcut 3.2.4, pinned by the `earcut-hpp` vcpkg
overlay. It is ISC licensed; Windows packages include
`Earcut-ISC.txt`. Before triangulation, the importer checks finite coordinates,
planarity, loop intersections and hole containment. Area checks reject an
incomplete triangulation. This is not a general IFC schema or solid-manifold
validator. Loop intersection checks are quadratic in the number of face vertices.

Solid operations use Manifold 3.5.4 (Apache-2.0) and its vcpkg dependency
Clipper2 2.0.1 (Boost-1.0). Flattened mesh positions are welded exactly before
Manifold validates topology. This does not repair arbitrary self-intersecting
input solids. IFC vertices are still stored as floats; intersection faces that
collapse to zero area at that precision have no drawable surface and are removed.
Unsupported or nonfinite geometry is rejected before buffer mutation.

A valid `Box` representation alongside a drawable `Body` supplies reference
bounds. It creates no mesh or warning. The importer still reports a lone
box, invalid dimensions or an unsupported body. It evaluates Boolean
dependencies iteratively so a long chain of clipping planes can finish
without exhausting the call stack. Cycles still fail.

For plain faceted shells, the importer can join nearly coincident edges
and split a long edge to match the opposite edge chain. Movement is
limited to the tightest declared precision and at most 0.1 mm. The joined
mesh must pass winding, closure, connectivity and volume checks. If it
fails, the default `SurfaceRecovery::Strict` loader rejects the solid.
The viewer and IFC federation use `SurfaceRecovery::Display` to retain
readable surfaces with diagnostics. This fallback excludes advanced
B-reps and shells with voids. It never supplies a solid Boolean operand.

B-rep validation retains source face colors and authored shell winding. Shared
advanced edges use a single cached sample sequence (at most 4,097 points per
edge, sampled at 0.5 mm to reserve rounding/chart interpolation margin within the
face's 1 mm chord target). Triangulation restores omitted collinear boundary
samples to prevent cracks between adjoining faces. Faceted face bounds are
unordered; an enclosing loop is identified geometrically when no outer bound
is explicitly marked. Conversion budgets allow
8,192 boundary vertices per face, one million shared edge samples, one million
triangles and 128 cavity shells. Cavities use solid containment and boundary-gap
checks with a clearance of at least 0.1 micrometres or one ten-millionth of the
outer-shell extent. This mesh validation does not certify arbitrary geometric
self-intersections.

Curved advanced faces reuse the pcurve surface evaluators. Elementary surfaces
have analytic coordinate inverses; bounded spline/revolution charts use a
multistart Newton projection with domain clamps and residual checks. Detected
ambiguous roots and singular parameters are diagnosed. Clamped and unclamped
polynomial or rational splines can wrap on either axis when its evaluated
boundary control traces agree. The native knot span defines the period.
`UClosed` and `VClosed` are informational. Rational trace weights may differ by
a common scale. Interior knots and periodic joins use one-sided normals where
the surface tangent traces differ.
Face bounds unwrap angular seams before constrained UV triangulation. Collinear
boundary samples are restored, and interior edge splits update both incident
triangles. Local edge flips improve triangle quality without moving source
boundaries. Quarter/centroid and knot-line probes target a 1 mm physical chord
error; this is a sampled error target rather than a universal spline certificate.
Curved faces store normalized surface differential normals per vertex, preserving
smooth shading independently of the triangulation. Planar/faceted faces retain
their flat normals.

A closed periodic band can omit an outer bound when its two loops wind once
in opposite directions. Their seam locations need not match: a possibly slanted
cut joins existing samples, with its two sides separated by exactly one period
in surface coordinates. Matching cyclic sampling uses an adaptively sampled
interior grid; unequal sample counts use a zipper triangulation. Artificial cut
edges refine in pairs with identical float positions on both sides. Either
surface axis can carry the period, and reversed surface sense is retained.
Explicit seam bounds require two distinct pcurves on the same surface and use
the curve's master representation. An authored spline chart checks bounded
pcurves against its exact shared edge samples. Trim crossings at sharp spline
knots add samples on the source edge before either incident face is meshed.
The importer locates these crossings with the authored pcurve or the lifted
surface inverse and gives all uses of the edge the same rounded 3D positions.
Both uses of a seam must follow
the same edge and differ by a certified period. An edge carried only by a 3D
curve can join authored pcurves when its cached samples have a consistent
surface inverse and the authored endpoints anchor its lift. The importer
checks intervening chord error and rejects half-period ties or inconsistent
anchors. A shared 3D seam must have opposite uses whose inferred lifts differ
by one certified period. An explicit face can also place an entirely inferred
outer bound or hole against its authored loops. The importer translates only
inferred loops by whole periods and requires a unique placement with all holes
strictly inside the outer bound and disjoint from one another. Doubly periodic
spline bands can follow a primitive winding on both axes, such as two U turns
and one V turn. The opposite trims can double back along their winding. Spline
bands on either single periodic axis and on both axes use a cut between existing
samples that stays between the ordered trim rails and avoids their periodic
copies. The importer checks for a single cover before refining the surface.
If a monotone band cannot cut from its first rail sample, a bounded search
tries other pairs of original rail samples. The companion of an authored
winding loop can use inferred coordinates throughout. Such a cut preserves the
original edge positions. Both copies of the artificial cut receive matching samples at
sharp knot crossings. The importer also rejects overlapping translated interiors in
explicit trims. Inconsistent lifts, intersecting periodic images and ambiguous
endpoints produce face and edge diagnostics.
Per-chart budgets allow 131,072 vertices,
524,288 triangle slots, four million surface evaluations and eight million
boundary/quality checks. Refinement that cannot meet the chord target at renderer
float precision is rejected atomically. Surface and periodic-face semantics follow
the buildingSMART [advanced-face definition](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcAdvancedFace.htm)
and [seam-curve definition](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSeamCurve.htm).

Spherical faces also accept one `IfcVertexLoop` at either placed surface pole.
A face with only that degenerate bound covers the closed sphere; an additional
edge loop describes a pole cap and must wind once monotonically around the
selected pole. Regular stereographic charts provide smooth pole normals without
singular angular derivatives. Closed spheres use two hemispheres with an exact
shared equator. Caps join their original ring to an interior latitude using a
periodic band, so caps extending past the equator retain their source edges.
The authored pole remains a mesh vertex. Placement, degree/millimetre units,
boundary orientation and inward cavity normals are preserved. The same shell
checks and one-million-triangle B-rep budget apply. Non-pole vertex loops and
multiple vertex-loop bounds remain diagnosed.
The source topology and angular/pole
semantics follow the buildingSMART [vertex-loop](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcVertexLoop.htm)
and [spherical-surface](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSphericalSurface.htm) definitions.

An ordinary spherical edge loop that crosses a placed pole uses an oriented
stereographic chart with its excluded point outside the trimmed region.
The B-rep edge cache inserts a pole inside a native trim when it can verify
the parameter with an analytic inverse or a bounded search of nearby native
intervals. Every incident face reads the same samples. The face chart preserves
source boundary positions and native angular pcurves. The importer tests up to
six candidate charts and validates loop orientation, hole containment, chord
error and closed-shell edge reuse before publishing geometry.
The same oriented chart handles a single ordinary bound on a closed sphere
without an explicit outer bound, even when the rim misses both poles. Face
orientation selects the retained side of the rim.

A full sphere can traverse a pole-to-pole meridian in both directions.
A trimmed cap can use a pole-to-rim meridian with a single monotone rim. In
both cases, the meridian may be split across several `IfcSeamCurve` edges.
Each edge must appear twice in opposite directions within the same face bound,
and the return path must use those edges in reverse order. The importer
verifies both native pcurves on every segment and preserves the source join
vertices. The mesher partitions the face using the source seam and a second
shared meridian. For a trimmed cap the
second cut ends at an existing rim vertex. The importer changes the generated
meridian when a hole obstructs the opposite cut. It checks projected hole
edges with their chord tolerance and keeps each hole within one chart. Holes
that meet the authored seam and faces with separate meridians remain diagnosed.

Run `ifc_spherical_edge_loops_gpu_regression` with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` to check shared-edge hemispheres, a
tilted cap, a sphere with a split seam and a disk filling its hole, and a
spherical face sharing its sole rim with a planar disk. The captures exercise
Forward and Deferred raster with TAA off and on.

Revolving an exact half-ellipse about a principal axis through its center gives
an analytic ellipsoid. Advanced faces on this surface use a scaled polar chart
for ordinary edge loops through either or both poles. The edge cache inserts
verified pole samples in the native trim and reuses them on both incident
faces. Analytic scaled normals preserve face sense and cavity winding. The
ellipsoid route supports ordinary edge bounds. Spherical vertex-loop and
authored meridian seam handling are described above. Run
`ifc_revolved_ellipsoid_gpu_regression` with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` for analytic depth and shared-pole checks
in forward and deferred raster with TAA off and on.
[IFC surface of revolution](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSurfaceOfRevolution.htm)

An advanced face on a surface of revolution can use a Cartesian chart at a
smooth axis endpoint. Clamped polynomial and positive-weight rational splines
qualify when their projected control points prove strictly monotone radius,
their interior knots retain a continuous tangent, and the axis endpoint has
a radial tangent. The chart uses
analytic derivatives at the apex, honors the native surface sense and keeps
the original angular and profile parameters for pcurves. The edge cache
retains an apex inside a shared trim when it can verify its native parameter.
Sector faces and rims preserve their source samples. An optional apex vertex
loop becomes an exact interior vertex, including on faces with holes.

A polar seam can join the apex to a monotone rim, including a chain of
segments with opposite uses and two verified native pcurves per segment.
The same cut construction as for spherical caps selects an original rim
vertex clear of the holes. Cusps, axis crossings,
nonmonotone meridians, unsupported spline creases and composite axis-touching
profiles remain outside this coverage.

A standalone revolution or its rectangular trim uses the same endpoint
certification. When the trim includes the endpoint, the mesh shares one apex
vertex with the analytic limiting normal. The angular seam uses identical
positions at both ends of a full revolution. Standalone surfaces stay open at
the rim and at both sides of a partial angular trim. Run
`ifc_standalone_revolution_axis_gpu_regression` with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` for analytic depth and coverage
comparisons in Forward and Deferred raster with TAA off and on.
Run `ifc_revolution_axis_gpu_regression` with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` for the multi-span rational paraboloid in
Forward and Deferred raster with TAA off and on.

Sloped L/U/I profiles keep their bounding-box-centred coordinate systems. L-leg
and U-flange thicknesses use the profile coordinate axes as reference stations;
symmetric I-flange thickness is specified at the free edges. The two sloped
inner L faces are intersected before applying tangent fillets. Project angle
units apply to slopes; circular arc construction uses radians internally.
The dimensions and slope semantics were checked against the buildingSMART
[L](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcLShapeProfileDef.htm),
[U](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcUShapeProfileDef.htm)
and [I](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcIShapeProfileDef.htm)
definitions and the reference
[conversion formulas](https://github.com/IfcOpenShell/IfcOpenShell/tree/v0.8.0/src/ifcgeom/mapping).
No additional library was introduced for these features.

### Extended area profiles

The C and Z sections retain lip or flange handedness and the authored
2D placement. The Z flange width includes the web thickness. An authored C
internal radius produces concentric outer bends and square free lip ends.
With an omitted radius, IFC4 uses sharp corners and IFC2X3 uses its zero
inside-radius default. A C section must have enough girth for both lips.
[C profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCShapeProfileDef.htm)
· [Z profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcZShapeProfileDef.htm)

The T section intersects the sloped web and flange before applying the root,
flange-tip and web-toe radii. The web thickness is measured on the horizontal
centreline and the flange thickness one quarter of the full flange width in
from each tip. The asymmetric I section retains independent top and bottom
widths, thicknesses, and IFC4 radii and slopes. IFC2X3 uses the bottom flange
values for omitted top thickness and fillet radius. Declare `FILE_SCHEMA`
for the twelve-field form when its final field is present so that the importer
can distinguish IFC2X3 centroid metadata from an IFC4 edge radius.
Signed slopes honor project angle units. When an I-section root fillet reaches
the web or flange limit, the coincident tangent stations use one vertex.
Folded sections and overlapping fillets produce profile diagnostics.
[T profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcTShapeProfileDef.htm)
· [I-section fillet limits](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcIShapeProfileDef.htm)
· [Asymmetric I profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcAsymmetricIShapeProfileDef.htm)

IFC2X3 A- and F-shaped crane rails use the authored head, web and foot stations
with straight segments between stations and the specified radius at the two crown
corners. Type F uses the common head and foot width shown in the IFC drawing.
The nominal profile is centered on the bounding box before the authored 2D
placement. Its centroid offset is metadata. Exact rolled geometry with additional
rounds or camber requires an explicit outline. Run
`ifc_legacy_crane_rails_gpu_regression` with `CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1`
to check both forms in forward and deferred raster with TAA off and on.
[IFC2X3 A rail](https://standards.buildingsmart.org/IFC/RELEASE/IFC2x3/TC1/HTML/ifcprofileresource/lexical/ifccranerailashapeprofiledef.htm)
· [IFC2X3 F rail](https://standards.buildingsmart.org/IFC/RELEASE/IFC2x3/TC1/HTML/ifcprofileresource/lexical/ifccranerailfshapeprofiledef.htm)

Hollow rectangles keep the inner and outer corner radii and the authored
wall thickness. Rounded rectangles allow radii up to the smaller half-extent.
Ellipse sampling uses the larger semiaxis for its chord bound. Trapezia keep
the signed offset of the top edge from the bottom edge's left end.
The 2D placement applies before any derived or mirrored transforms. The
curved-edge budget includes the IFC length unit and accumulated profile scales.
A later `IfcMappedItem` or user import scale scales the tessellated mesh.
[Hollow rectangle](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcRectangleHollowProfileDef.htm)
· [Trapezium](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcTrapeziumProfileDef.htm)

An AREA centerline uses a connected, open 2D curve made of straight segments
and circular arcs. Supported definitions include polylines, indexed
polylines with line and arc indices, trimmed lines and circles, and
composites of these curves. The importer forms a constant-width strip with
perpendicular ends. Straight joins can miter through a direction change of up
to 120°. Joins involving an arc must be tangent. Circular offset edges are
sampled to a 1 mm chord-error budget that includes the IFC length unit and
accumulated profile scales. The limits are 1,024 centerline points and 4,096
outline vertices. Closed or self-intersecting curves, collapsed or overlapping
offsets, and unsupported curve types produce a profile diagnostic.
[Centerline profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCenterLineProfileDef.htm)

An AREA composite may contain 2–64 distinct nonrecursive region definitions
and up to 16,384 boundary vertices. Each member retains its placement and
voids. An island can sit inside another member's void. Two simple members
may share one complete, oppositely directed edge if cancelling it leaves
a valid outer boundary. Partial overlaps, isolated contact between members
and crossings reject the extrusion. Within an individual arbitrary profile,
isolated vertex contacts require matching cap area and directed boundary
edges. A narrow retrace must lie on its adjacent edges within the declared
precision and 0.1 mm. The importer keeps a valid sibling representation on the same
product and reports the failed sweep and profile IDs.
[Composite profile](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCompositeProfileDef.htm)

Run the structural profile fixtures with
`ifc_tessellated_loader_tests --gtest_filter=IfcStructuralProfiles.*`.
The native fixture checks six rendered profiles and 17 depth samples in
Forward and Deferred raster, with TAA off and on. Enable it with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` and run
`ctest -R '^ifc_area_profiles_gpu_regression$' --output-on-failure`
from the configured build directory.
Run `ifc_structural_area_profiles_gpu_regression` with the same switch for
the C, Z, T and asymmetric I profiles and a 270° centerline extrusion. The
curved profile checks cap area, rim depth, the clear bore and the opening
between the ends.

The archived 2014 buildingSMART `basin-faceted-brep.ifc` now reports its invalid
closed shell (`#851`, B-rep `#852`). An independent inspection finds 120 repeated
directed boundary edges and three unmatched edges in both the source loops and
the resulting triangles. The strict importer retains that source winding
and rejects the solid. Its tessellated counterpart remains drawable. The optional regression
fixture uses `CONTAINER_IFC_BREP_SAMPLE_ROOT` with both basin files from
[the pinned community sample archive](https://github.com/buildingsmart-community/Community-Sample-Test-Files/tree/7ddf57a201f88a0c213d5322b02ed15e94a60a40).
The report identifies the source product and shell even when the viewer
can display individual faces.

Circular profiles and analytic sweep paths bound the sagitta by both 1 mm in
source physical units and 0.5% of radius, with 16–4096 segments per full circle
(rounded up to a multiple of four). Swept arcs use the outer sweep extent for
their chord budget. Excessive or malformed curves are rejected. Conversion-only
operands are removed from vertex/index buffers before upload, retaining shared
meshes used by mapped products. Native curve ranges are compacted alongside
triangle ranges, preserving the line indices.

General swept disks use parallel transport frames with adaptive centerline and
tangent sampling. Their chord target is at most 1 mm and 5% of the outer radius;
centerline probes and cross-section sagitta use a quarter of that target, with
the latter also capped at 0.5% of radius. Conversion allows at most 4,096 rings,
4,096 vertices per ring and one million triangles. Closed paths distribute frame
twist over arc distance and reuse the first ring exactly at the seam, without
end caps. Hollow paths retain inward-facing inner walls and annular open caps.
[IFC C0 joins](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSweptDiskSolid.htm)
use a bisector-plane miter; neighboring miter extents must fit their segment.
Curvature checks reject local folds, and nonlocal sampled-segment distance
checks reject detected overlaps. These checks are not an exact intersection
certificate for arbitrary composed curves and do not repair invalid solids.

[Polygonal fillets](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSweptDiskSolidPolygonal.htm)
replace corner intervals with tangent circular arcs in each bend's local plane,
including 3D bends and the closed seam. Their source segment-index domain is
retained: each removed corner interval maps monotonically onto its arc.
Explicit start/end parameters trim that modified path. Fillet radius must be
at least the disk radius and fit the specified terminal/interior segment limits.
The shared sweep builder also rejects curvature folds, including a fillet equal
to the disk radius when the inner surface collapses.

[Boxed half-space](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcBoxedHalfSpace.htm)
enclosures are validated search hints and do not impose an extra clip.
[Polygon-bounded half-spaces](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcPolygonalBoundedHalfSpace.htm)
intersect a closed boundary prism with the authored plane half-space. The prism
is oriented by its own placement and sized along its axis to cover the first
operand; its artificial ends cannot affect the Boolean result. Plane normals
must not be perpendicular to that extrusion axis. Invalid/open/intersecting
boundaries and invalid placements reject atomically. These half-spaces remain
Boolean operands rather than standalone drawable solids.

Polyline geometry uses a shared builder for IFC and IFCX. Default curves use
triangle pick proxies and native line lists. Default display width follows the
renderer setting, with a one-pixel fallback when the device lacks wide-line
support. Curve geometry stays outside surface and shadow passes, meshlet
estimates and solid opening operands.

[IFC model-space curve styles](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCurveStyle.htm)
resolve explicit font patterns, predefined fonts and scale factors from styled
items and presentation style assignments. Dashed, chain, chain double dash and
dotted use the predefined millimetre segment and gap lengths, converted to the
source units before placement and mapping. [IFC predefined curve fonts](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcDraughtingPreDefinedCurveFont.htm)
· [ISO segment and gap lengths](https://steptools.com/stds/smrl/data/resource_docs/visual_presentation/sys/6_schema.htm)

Dash phase follows sampled arc length across
curve vertices and restarts at each independent path. Source units and the
mapping transform apply to both dash length and stroke width. A shared source
can be instanced with different styles. A positive numeric width uses the same
triangle stroke for display, picking, hover and selection. This supports
width-defined dots, butt-ended dashes and rounded joins in forward and deferred
rendering on devices with or without Vulkan wide lines. Source colors remain
unlit and respect curve visibility, depth and section clipping.

An IFC presentation layer can provide the model-space stroke and color of a
curve, geometric set or mapped item. Each omitted or explicit `by layer` field
inherits its layer default. An item's own width, pattern or color overrides the
corresponding default. A direct `continuous` font clears a layer's dash pattern.
Each mapped occurrence uses its own layer and scale. Conflicting layer styles
for the same item are ignored. Layer visibility and editing flags are outside
this coverage. [IFC presentation layer](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcPresentationLayerWithStyle.htm)

Paper-space dimensions require a plot scale and use the default model stroke.
External font definitions use a solid pattern. Explicit zero-length dots require
an authored or inherited numeric width.
Invalid or over-budget optional style fields fall back independently where
possible. Indexed render curves are limited to 65,536 source/sample points.
Disconnected, invalid or nonfinite paths are rejected before buffer mutation.
Curve errors identify the family and source entity and reject that conversion
atomically; valid siblings can still be retained with a partial-import report.

### Service route centerlines

The service overlay uses supported STEP IFC `Axis` 3D curves on pipe,
cable, and cable carrier occurrences and their fittings. It uses the curve
samples before dash and stroke styling, with the occurrence placement and
model units applied. The IFCX importer uses supported linear basis curves
associated with the owning service occurrence. The inspector groups route
and body representations by their source occurrence and flags supported
service components without an imported centerline. [buildingSMART Axis representation](https://ifc43-docs.standards.buildingsmart.org/IFC/RELEASE/IFC4x3/HTML/lexical/IfcDistributionFlowElementType.htm)

## IFC 4.3 curve families

The native reader now has handlers for every concrete curve family in the
[IFC 4.3 curve hierarchy](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCurve.htm).
This is curve-family coverage, subject to the domains, input budgets and
basis-surface restrictions below; it is not complete IFC geometry conformance.
The implementation adds no curve-library dependency.

| Family | Implemented behavior |
| --- | --- |
| `IfcPolyline`, `IfcIndexedPolyCurve` | 2D/3D lines and three-point circular arcs, including the collinear fallback. |
| `IfcLine`, `IfcCircle`, `IfcEllipse` | Analytic source parameterization, placed planes, angular units and conic Cartesian inversion. Standalone lines need an authored finite extent. |
| `IfcBSplineCurveWithKnots`, `IfcRationalBSplineCurveWithKnots` | Explicit clamped/unclamped knots, positive rational weights, homogeneous de Boor evaluation and exact rational derivatives. |
| `IfcTrimmedCurve` | Parameter and Cartesian trims, master representation, reverse sense and periodic seam wrapping. Ambiguous Cartesian-only locations are rejected; a consistent authored parameter disambiguates them. |
| `IfcCompositeCurve`, `IfcCompositeCurveOnSurface`, `IfcBoundaryCurve`, `IfcOuterBoundaryCurve` | Composite/reparameterized segments, accumulated domains, reverse senses and checked positional/tangent joins. Boundary-curve subclasses retain closed-loop semantics and supply UV loops to bounded surfaces. |
| `IfcOffsetCurve2D`, `IfcOffsetCurve3D`, `IfcOffsetCurveByDistances` | Analytic tangent/normal offsets and physical-distance interpolation of lateral, vertical and longitudinal offsets. Undefined normals and tangent discontinuities are rejected. |
| `IfcPcurve`, `IfcSurfaceCurve`, `IfcIntersectionCurve`, `IfcSeamCurve` | Evaluate the authored 3D curve or preferred pcurve on the basis surfaces below. Seam curves validate distinct pcurves sharing their basis surface. Unsupported bases are diagnosed. No surface-intersection solver is provided. |
| `IfcPolynomialCurve` | Finite polynomial coefficients, analytic derivatives and bounded-interval Bezier conversion. |
| `IfcClothoid`, `IfcCosineSpiral`, `IfcSineSpiral` | IFC normalized clothoid parameters and signed curvature; sine/cosine terms use their authored segment extent. |
| `IfcSecondOrderPolynomialSpiral`, `IfcThirdOrderPolynomialSpiral`, `IfcSeventhOrderPolynomialSpiral` | Signed curvature-polynomial integration and length/parameter segment selects. These complete the six IFC 4.3 spiral classes. |
| `IfcGradientCurve`, `IfcSegmentedReferenceCurve` | Horizontal station conversion, vertical profiles, shared base domains, cant elevation/frame interpolation and end placements/markers. |
| `IfcCurveSegment` | Signed length/parameter extents, insertion placements and directed tangent normalization. `IfcAxis2PlacementLinear` uses the basis curve frame and distance-expression offsets. |

Calculations use doubles in source coordinates until conversion to renderer
floats. General render curves target a 1 mm physical chord error and at most
65,536 samples. Conics use an analytic sagitta bound; splines and polynomials use
Bezier control-hull subdivision, including collinear backtracking. Other
compositions use adaptive quarter/midpoint probes; periodic surface and spiral
guards prevent high-frequency turns from aliasing into a straight segment.
There is no universal error certificate for arbitrary surface/offset compositions.
Recursion is limited to 64 levels, traversal to 4,096 curve nodes, and source
points to 65,536. Spline degrees are limited to 32 and controls to 4,096.
Inputs exceeding evaluation, integration or sample budgets are diagnosed.

Cartesian trims use a 0.01 mm position tolerance. Composite joins allow 0.1 mm
of source rounding, below the chord target; this preserves the reviewed road
alignment's authored small gaps. Vertical polynomial coefficients retain their
station-axis grade, while other vertical segment families use their specified
length and insertion tangent. Road and railway fixtures exercise the
[gradient](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcGradientCurve.htm)
and [segmented reference](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSegmentedReferenceCurve.htm)
semantics. The same evaluator supplies native lines, profile outlines and
general swept-disk directrices.

### Pcurve basis surfaces

Basis evaluation supports planes, cylinders, spheres, tori, and explicit-knot
B-spline/rational B-spline surfaces. It also supports the following derived bases:

| Surface | Parameterization and limits |
| --- | --- |
| [IfcSurfaceOfLinearExtrusion](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSurfaceOfLinearExtrusion.htm) | `u` follows the profile; `v` scales the normalized extrusion direction multiplied by `Depth`. The `v` domain is unbounded. Surface placement is applied after evaluation. |
| [IfcSurfaceOfRevolution](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSurfaceOfRevolution.htm) | `u` rotates about the local `IfcAxis1Placement` axis using project angle units; `v` follows the profile. Surface placement is applied after rotation. |
| [IfcRectangularTrimmedSurface](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcRectangularTrimmedSurface.htm) | Local parameters start at zero and map to the authored basis ranges with their senses. Cyclic seams, degree units and nested bounded-base checks are retained. |
| [IfcCurveBoundedPlane](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCurveBoundedPlane.htm) | Evaluates within a closed outer UV loop and outside its inner loops. |
| [IfcCurveBoundedSurface](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCurveBoundedSurface.htm) | Boundary loops use pcurves on the matching basis. An explicit/inferred outer loop or a bounded implicit outer domain is supported, with inner holes. |
| [IfcSectionedSurface](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSectionedSurface.htm) | Native convention: `u` is the directrix source parameter and `v` runs from 0 to 1 along the aligned cross section. Profile coordinates and local axis directions interpolate by physical station along smooth spans; planar polygonal spans are ruled between source sections and shared miter anchors. Profiles share their family; untagged profiles also require matching normalized break topology. |

Swept-surface profiles support bounded arbitrary open and closed 2D curves,
circles, ellipses, sharp and rounded rectangles, hollow circles and rectangles,
and disjoint `CURVE` composites. A `CURVE` centerline uses its authored curve
and knot domain. Thickness applies to the separate swept-area solid path.
[Open cross profiles](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcOpenCrossProfileDef.htm)
retain their offset point, project angle units, and horizontal or along-slope
widths. Derived and mirrored wrappers preserve per-chart placement and domain.
Generated rounded-rectangle parameters count consecutive line and arc pieces.
Circle parameters use project angle units. Hollow boundaries and composite
members are separate charts and touching or crossing composite boundaries
produce source diagnostics. A composite accepts up to 64 members with 4,097
boundary samples per chart and 32,768 across the profile.

A multi-chart pcurve uses bounded UV geometry and the associated 3D curve or
3D topological vertices to establish a unique chart. Curve agreement uses
bidirectional chord-bounded samples and a capped search. Advanced faces use
their shared 3D edge samples to identify the chart, then honor `SameSense`.
Pcurves record sampled crossings of sharp profile joins. The face triangulation
constrains these joins and uses a normal from each side. An edge crossing a
join needs a sample at the join so adjoining faces can share its original
boundary exactly. Ambiguous or conflicting bounds identify the surface and
profile IDs in the diagnostic.

### Standalone swept surface meshes

Standalone extrusion displays one authored `Depth` along `v ∈ [0,1]`. An
explicit rectangular trim supplies its own interval. Regular revolutions
display one turn when untrimmed and use the project angle units. For standalone
display the revolution axis lies in the profile plane. The meridian stays clear
of the axis, and multi-component meridians remain on the same side. Older
single-chart pcurves can still evaluate other axis orientations. Standalone
linear sweeps require an extrusion direction out of the profile plane.
Open sheets have no end caps. Closed generating loops preserve exterior or
cavity winding after placement and reflection. Rectangular trim senses control
the parameter orientation of the resulting sheet.

The grid includes profile knots and full-period seams. It samples to a 0.25 mm
chord target and enforces evaluation, axis and triangle budgets. Unsupported or
collapsed charts reject the representation before mesh buffers change. A
standalone swept item may also appear inside an `IfcGeometricSet`.

Enable `CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` and run
`ctest -R '^ifc_swept_surface_gpu_regression$' --output-on-failure` in the build
directory. The fixture checks centerline creases, separated composite sheets,
a trimmed circular sheet and the inner and outer walls of a trimmed hollow
sweep in Forward and Deferred raster with TAA off and on.

### Derived and mirrored profiles

[Derived profiles](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcDerivedProfileDef.htm)
apply their operator after the parent's position and rotation, including parent
translations. The evaluator follows the formal
[2D base-axis rules](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcBaseAxis.htm):
Axis1 sets X and Axis2 sets the sense of its perpendicular Y; when only Axis2
is supplied, X is derived from it. Non-orthogonal authored directions supply
orientation and sense, rather than shear. Scale defaults to one; omitted Scale2
defaults to Scale. Both scales must be positive.
[Mirrored profiles](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcMirroredProfileDef.htm)
reflect X about the profile coordinate system's Y axis after the parent placement.
The Operator slot must be derived (`*` in STEP); the native parser treats omitted
and derived slots alike.

The same transform evaluator is used for swept-surface curves and extruded
profile loops. Nested transforms preserve source parameters and break points.
Cached speed, curvature and frame metadata are discarded when applying affine
transforms; derivatives transform with the scaled axes, and analytic inverses
apply their inverse. Parent sampling tolerance is divided by the largest axis
scale at each level, including circles,
structural fillets, splines and indexed arcs in area profiles. This retains the
physical chord target when profiles are enlarged. The existing reference-depth
and sampling budgets apply; invalid references/types, nonpositive scales and
nonfinite output positions reject before geometry buffers are changed.

### Sectioned profile interpolation and meshes

Sectioned surfaces allow up to 128 ordered cross sections with no position
offsets. The profile X axis faces left and Y follows the placed upward axis;
authored reference directions are retained. Widths must be nonnegative;
horizontal widths follow the direction of the slope angle and cannot use
vertical slopes. A zero-width segment retains its coincident source points.
Repeated tags form contiguous runs, and the union of their occurrence
fractions retains every authored corner during splits and merges.

An interior breakline can be absent where its first or last authored point
coincides with a unique neighboring retained occurrence. The corresponding
slot collapses onto that occurrence throughout the absence. Both tips of a
bounded absence must agree on the anchor. Reversing an entire authored row is
supported when its boundary tags and geometry establish the same orientation.
Labels may swap at a coincident tip when separated rows determine their order.
Ambiguous anchors, positive-width introductions, and crossings between
separated runs produce source profile diagnostics. [buildingSMART branching discussion](https://github.com/buildingSMART/IFC4.x-IF/issues/175)
· [Published branching pavement](https://github.com/RickBrice/IFC-Alignment-Geometry-Implementation-Guide/blob/bb522007f2adcb1e1f47a4b7934b8883c9df6036/examples/IfcSectionedSurface_with_branching.ifc)

Tagged `v` parameters rank the aligned columns uniformly from 0 to 1.
Pcurves retain birth and death stations as sampling breaks. The mesh omits
triangles collapsed across an authored section while sharing the surviving
edges with adjacent strips. The native UV convention supplies analytic
parameters for the IFC construction rules.

Tagged `IfcOffsetCurveByDistances` items bind by exact tag inside the same
product definition shape and representation frame, including its sibling
Axis or GeometricCurveSet representation. Mapped copies of an assembly use
the guides in their own matching frame. Unguided tags continue to interpolate
along the directrix. A guide on the directrix evaluates at its native station
parameter. An independent guide intersects the placed cross-section plane at
each station, with a unique transverse intersection and a consistent order
along the guide. Its authored breakpoints map back into the directrix domain
for both mesh and pcurve sampling. The published IFC authoring examples use
this representation scope. [IFC profile tags](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcOpenCrossProfileDef.htm)
· [Guide hosting and examples](https://github.com/RickBrice/IFC-Alignment-Geometry-Implementation-Guide/blob/main/10_Sectioned_Surfaces_and_Solids.md#1052-guide-curve-hosting-and-tag-resolution)

Guide anchors must match authored profile points within 1 mm. Accepted
rounding differences are blended between consecutive authored sections so
their positions remain exact. Contradictory anchors, duplicate matches, guides
in different frames, and detected folds, crossings or gaps produce diagnostics
with source IDs. A guide can control one point per cross section for each tag.
On a smooth directrix, an intermittent tag on an open cross profile can take a
guide on one contiguous run of at least two authored rows. The guide must match
the authored branch tips and acts only between rows carrying the tag. Outside
that span the collapsed breakline follows its retained anchor, including any
guide bound to that anchor.
Repeated tags and guides spanning disjoint runs remain outside this coverage.
There is a 128-guide limit per surface and a 4,097-sample limit per guide.
Independent guides on smooth directrices use chord-refined support and require
a monotone projection on the section normal.

An open profile backed by an indexed 2D polycurve can supply its tags in the
point list's `TagList`. The importer looks up labels by point index and matches
columns in curve traversal order. Segment endpoints shared by adjacent
segments occupy one column. Unused points contribute no columns, and empty
labels leave their columns unbound. All sections must have the same traversed
tag order, including unbound columns. An `IfcArcIndex` retains its analytic
curvature and assigns its through-point a column at the point's actual native
parameter. Over a guided curved span, the surface interpolates the guide
displacements between adjacent tagged points on top of that analytic shape.
Guided arcs at a sharp miter and branching indexed tag runs are outside this
coverage. [IFC point-list tags](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcCartesianPointList2D.htm)

Straight planar miters support guides where the authored profiles have fixed
lateral columns. The guide follows the planes of the ruled miter rows,
including the shared half-angle row at the bend. An independent guide can use
an unoffset polyline or a line-only indexed polycurve. It must reach each row
and cross its plane exactly once in consistent order. The importer checks
changes in the intersection at guide vertices and preserves those vertices as
sampling stations for the mesh and pcurves. Guides on the same horizontal
polyline directrix can use offsets that remain in the ruled section planes.
Changing lateral columns and explicit section directions at the corner remain
outside this planar guide construction.

Enable `CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` and run
`ctest -R '^ifc_sectioned_guides_gpu_regression$' --output-on-failure` in the
configured build directory. The fixed-camera fixture checks indexed guide
tags in scrambled storage order, a quarter-arc profile and the shared bend
edge of a guided planar miter. It runs Forward and Deferred raster with TAA
off and on.
Run `ifc_sectioned_tags_gpu_regression` with the same switch to check the
authored breakline tips, a temporarily guided lane and the shoulders in those modes.

Sharp joins use the half-angle miter prescribed by the
[sectioned-surface construction rules](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSectionedSurface.htm).
The shared row lies in the plane whose normal bisects the incident tangents.
The importer projects each incident profile to that plane along its tangent.
Compatible spatial joins preserve the shared row exactly and seed it in the
native mesh and pcurve domains, including where a branch tip meets a join.
Straight incident spans apply the correction linearly by arc length up to
the neighboring authored section or join. Constant frames with affine profile
variation produce ruled spans. Curved spans use a cubic correction over four
times the maximum offset displacement, with a small minimum based on the
chord tolerance. The native sweep resumes beyond that interval. Authored
sections limit the correction's extent.

The maximum half-angle extension factor is ten. The converter checks regular
incident tangents, authored frame compatibility, curvature, progress along
the join, and detected crossings of the directrix and the mesh. Both directrix
and triangle validation have eight-million pair budgets. The station and
profile axes are each limited to 4,097 samples. Incompatible or strongly
twisted authored join frames remain outside coverage.

Curved and spatial miters can follow independent guides on continuous profile
tags or on one contiguous authored run. Each tag uses its transported transverse
plane through the authored or mitered point. The guide must agree with the
authored stations and shared half-angle rows within its run, including any
branch tip at a join. Outside that run the collapsed column follows its retained
anchor. The mesh and pcurve retain the guide stations.

A guide on the directrix can use authored offsets when the curve stays
continuous through the join and its points lie on the transported section
planes. This includes a vertical crown through a horizontal bend and a lateral
offset that returns to the shared row before a bend. The importer compares
incident points at sharp joins, so a grade break that gives conflicting
positions for the same offset produces a source guide diagnostic.
[IFC offset directions](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcPointByDistanceExpression.htm)

Run `ifc_sectioned_miters_gpu_regression` with
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` to compare the spatial miter and the
curved miter with an independent outer rail and a shared-basis crown in Forward
and Deferred raster with TAA off and on.

Sectioned meshes seed the grid from curve samples, authored stations and profile
breaks. Adaptive quarter-point probes measure distance to the output triangles,
so a planar patch is not subdivided solely for tangential parameter warping.
Global grid refinement retains shared interior edges without T-junctions.
The physical chord target is 1 mm, with probes using a quarter of that target.
Limits are 4,097 samples per direction, 262,144 evaluations, 16 refinement rounds
and one million triangles. This is bounded adaptive sampling, not a universal
surface-intersection or chord-error certificate.

Bounded loops undergo closure, area, intersection, nesting and domain checks,
with a total boundary budget of 4,096 sampled points. Boundary points are valid;
hole interiors are excluded. UV steps are split at boundary crossings before
membership checks, preventing small holes from falling between ordinary probes.
Periodic angular guards propagate through trimmed and swept bases. Surface
recursion shares the curve traversal limits and rejects cycles.

## Verified sample results, 2026-10-05

Native Visual Studio Release, RTX 2080 SUPER, Vulkan 1.4.325, validation and
synchronization validation enabled. buildingSMART IFC5-development revision:
`1a63082ada967c683cfacee2005f8f749c8e1b79`.

| STEP sample | Represented products | Imported | Skipped | Partial among imported | Result |
| --- | ---: | ---: | ---: | ---: | --- |
| Hello Wall | 4 | 4 | 0 | 0 | Complete: wall/window bodies, openings, indexed axis and mapped curve sets; 11 native curve instances from 6 curve geometries. |
| Tekla House | 10,042 | 10,042 | 0 | 0 | Complete: all represented products and 43 native polyline instances from 22 curve geometries; no representation warnings. |

The first native increment imported 4,069 Tekla products and skipped 5,973.
Circular profiles, swept disks, structural profiles and Boolean conversion
recover those products. Native polylines and indexed curve sets remove the
remaining auxiliary-curve warnings.
Counts include mapped instances and differ from unique source shape occurrences.

Shared cameras for the STEP/IFCX capture pairs:

| Sample | Camera position | Target |
| --- | --- | --- |
| Hello Wall | `(12, 7, 14)` | `(5, 1.5, -2)` |
| Tekla House | `(108, 62, 70)` | `(31, 20, -15)` |

Both formats use deferred rendering, 960x540, MSAA 1, TAA/bloom off, directional
intensity 2, environment intensity 1 and exposure 0.25. Outputs are local under
`out/ifc-review/polyline-captures/`, with telemetry and logs. The four captures
complete without VUID or synchronization hazards; the existing unused vertex
attribute warnings remain. Six additional curve-only captures verify source
red/green/blue colors at zero light intensity in deferred and forward rendering,
with MSAA 1/4 and TAA (MSAA 1). Forward lighting now submits native point/curve
passes and initializes depth/color for primitive-only scenes. They also complete
without VUID or synchronization hazards. Tekla STEP now recovers the complete
represented building and closely matches the IFCX image. On this machine, its capture takes
15.02 seconds versus 8.53 seconds for IFCX; these are single-run timings including
startup, not a benchmark.

Large STEP models exposed quadratic relationship-graph insertion and synthetic
property-set lookup. Indexed edge deduplication, sorted identity merging and
label indexing limited to real objects reduce Tekla graph preparation to 1.78
seconds in the earlier review (1.86 seconds with native curves). The regression
includes 20,000 repeated identities/property sets,
duplicate relationships, distinct labels/kinds and rebuilding the graph.

Hello Wall's overall bounds differ because its authored STEP space envelope is
5 m deep while the IFCX envelope is 4 m deep, and IFCX includes auxiliary geometry.
This difference does not come from misplaced wall/window bodies. Material or
auxiliary-geometry equality is not asserted for the two files.

Independent fixture checks cover concave area, hole area and empty hole interiors,
vertical face normals, a faceted cube's area/volume/outward normals, hollow
extrusion area/volume in both directions, two wall openings, rectangle placement,
mapped mirrors/units/colors/identity, malformed indices and mixed/failed imports.
Polyline fixtures additionally check closure, path separation, mapped color
inheritance, 3D circular arc sense/middle points, collinear fallback, atomic
rejection, source identity, index compaction and opening subtraction with
auxiliary curves on both hosts and openings.
Further fixtures check circular/hollow and filleted profiles, trimmed/reversed
and circular/composite swept disks, nested Boolean volumes, half-space agreement
flags, intermediate/result styles, circular/rotated/overlapping openings and
conversion failure diagnostics. Unsupported-only runtime startup fails with an
entity/product diagnostic; prepared IFCX fallback records the failed STEP status
and sidecar source. Both checks remain free of validation hazards.
IFC, IFCX, dotbim and the available USD loader cases pass. The optional sample
review test was run separately. Ten USD cases needing additional sample assets
and the manifest sample regression case requiring the absent glTF collection
were skipped; those assets were not downloaded for this change.

The curve/surface/sweep/profile/B-rep increments pass all 138 importer/core cases with the optional
buildingSMART assets present, including every road/railway gradient curve in
the reviewed samples. Tests independently check rational ellipse-profile volume,
unclamped spline basis values, spline chord error, spiral integration, signed
segment insertion, offsets, surface parameterization, repeated-location trim
ambiguity, degree units, linear placements, source styles and malformed budgets.
New checks cover surface extrusion/revolution axes and parameters, cyclic
rectangular trims, bounded holes smaller than the probe spacing, boundary-curve
subclasses, and recursive surface rejection. Independent volume and paired-edge
checks cover solid/hollow torus seams, spline sweeps with non-unit knot domains,
nonplanar closed transport, and open/closed miter bends. Further regressions
cover curvature/overlap rejection and one-sided speed integration at C0 joins.
The filleted-sweep increment adds independent filleted sweep volumes and topology,
adjacent fillet equality, sectioned surface parameter/frame and analytic area
checks, shared mesh edges, exact terminal stations, rotated/reversed polygonal
half-space boundaries, oblique plane agreement and search-box independence.
The profile/B-rep increment adds analytic volumes for signed, unit-aware tapers
and fillets; shared line/polyline/spline edge subdivisions; unordered face bounds,
face holes and styles; millimetre-scaled cavities and Boolean operands; multiple
disjoint cavities; and rejection of incorrect orientation, broken connectivity
and touching/nested/outside void shells. The archived malformed basin has an
independent source-boundary inspection and a regression diagnostic check.
The curved-face increment adds independent cylinder/slab/torus/spline volumes,
paired shell edges, spherical and bilinear surface normals, degree/millimetre
units, non-unit knot domains, face holes, extrusion/revolution faces and explicit
seam curves. Invalid winding, off-surface boundaries, ambiguous chart inverses
and exhausted float precision reject without partial buffers. A large extruded
face checks the float rounding of its cached curve samples.
Independent seam regressions cover cylinders, near-pole spherical bands with
unequal ring sampling, annular torus caps, either periodic axis and both surface
senses; every original boundary segment remains present exactly. Pole regressions
check closed-sphere and cap volumes, rotated placements, degree/millimetre units,
paired edges, smooth pole normals and inward spherical cavities. Non-pole,
duplicate and malformed vertex loops reject atomically.
Spline seam regressions check U-closed and V-closed rational cylinders and
doubly periodic rational tori with non-unit knot domains, opposite face bounds
and authored pcurves. The cylinders also exercise bare 3D rims between authored
seam lifts. Independent volume, normal and exact-edge checks cover
complementary winding bands on the torus. A monotone band with a blocked first
cut anchor checks analytic area, exact rail edges and paired cut edges.
Conflicting lifts and periodic images
reject without leaving mesh buffers. Sharp-knot cases check that matching and
unequally sampled rings keep identical cut edges and one-sided normals.
Detached trim cases check both periodic axes, a bare outer bound or hole, and
the exact shared boundary and area of a separately styled patch.
Use
`CONTAINER_RUN_GPU_IFC_AREA_PROFILES=1` with CTest's
`ifc_periodic_spline_seams_gpu_regression` to verify depth, source colors and
the torus bore in forward/deferred with TAA off/on.
Curve style regressions check predefined and explicit dash lengths across metre
and millimetre imports, metric widths, reflected mapped placements, layer
inheritance and through-corner phase. With the same opt-in, run
`ifc_curve_style_gpu_regression` to compare projected stroke widths, direct
styles and inherited styles on a shared curve, and verify that viewport
selection follows visible dashes.
Sectioned branch regressions check split/merge and multiway source corners,
zero-width branch tips and constant collapsed strips,
metre/millimetre stations, sloped crowns and sampled triangle chord error,
curved annular area, reversed/rotated miters and combined branches at miters.
Exact-position edge uses, Euler count and a single degree-two boundary loop
independently check mesh connectivity. Spatial sharp-join regressions also
check shared rows, pcurves and analytic ribbon areas across changes of slope
and direction. An arc-to-line case checks the native centerline and radius
away from the joint. Reordered tags, unsafe angles, folded or intersecting
patches and incompatible tangent frames reject atomically.
Derived-profile regressions independently check placement/transform order,
axis defaults and reflected senses, nested/metre/millimetre bounds, signed
extrusion winding, analytic volumes and scaled circle/indexed-arc/spline chord
error. Tests also cover surface parameters and inverses, inherited section tags,
mirrored miter orientation, inner-wall normals and solid Boolean cuts through
derived structural/void profiles. Invalid and recursive profile chains reject
atomically.
The full model checks still report Hello Wall 4/4 and Tekla 10,042/10,042 complete.
All ten selected importer/BIM/forward test suites pass after relinking.

Four further captures exercise independently started cylinder/sphere/torus
boundaries, a spherical pole cap and a rotated closed sphere, plus a floor.
Deferred/forward rendering with TAA off/on at 1280x720, MSAA 1 and validation
enabled reports all six products complete and no VUID/synchronization hazards.
Camera position is `(14,14,23)`, target `(0,1,0)`, directional/environment
intensities are `2`/`0.2`, and exposure is `0.3`. Images, telemetry and results
are under `out/ifc-review/periodic-poles/`. Smooth poles, the toroidal opening
and source colors remain visible without cracks at the shared chart seams.

Four sectioned-surface captures display a split crown, a merging crown, a curved
branch and a branched polygonal miter, with four pcurve overlays and a floor.
All nine products import completely in deferred/forward rendering with TAA
off/on, 1280x720, MSAA 1 and validation enabled, without VUID/synchronization
hazards. Camera position is `(15,19,25)`, target `(0,1,0)`, directional/environment
intensities are `2`/`0.2`, and exposure is `0.3`. Shared branch tips and miter
corners remain continuous in the inspected images. Images, exported fixtures,
telemetry and results are local under `out/ifc-review/sectioned-gaps/`.

Four derived-profile captures display a mirrored structural Boolean cut, a
mirrored hollow ellipse, a mirrored sectioned miter, a derived sectioned surface,
two ellipse pcurves and a floor. All seven products import completely in
deferred/forward with TAA off/on at 1280x720, MSAA 1 and validation enabled,
without VUID/synchronization hazards. Camera position is `(29,31,44)`, target
`(0,5,0)`, directional/environment intensities are `2`/`0.2` and exposure
is `0.3`. Images and reports are under `out/ifc-review/derived-profiles/`.
This gallery exposed a forward lighting culling mismatch: the depth pass
rendered double-sided back faces while the lighting pass culled them. Forward
opaque lighting now uses matching single-sided, reflected and double-sided
pipelines for both scene and BIM draws. The opt-in
`forward_culling_gpu_regression` checks each visible material and hidden back
face separately in glTF/IFCX, deferred/forward and TAA off/on captures. Enable it
with `CONTAINER_RUN_GPU_FORWARD_CULLING=1` and run the named CTest; Pillow is
required.

Four additional runtime captures display an eight-panel curve gallery at
1280x720 in deferred/forward rendering: MSAA 1 in both, deferred MSAA 4, and
forward TAA with MSAA 1. Camera position is `(0,0,15)`, target `(0,0,0)`, lighting
intensities are zero and exposure is 1. All eight products import completely,
all panels remain visible with source colors, and no VUID/synchronization
hazards appear. Local images, telemetry, logs and results are under
`out/ifc-review/curve-families/`; these generated review artifacts are not packaged.

Four more captures exercise a six-product sweep gallery in deferred and forward
rendering, each with TAA off and on, at 1280x720 and MSAA 1. The scene contains
a hollow torus, a closed rational spline tube, an open 3D hollow
spline, a hollow right-angle miter, and a surface-extrusion pcurve helix. Camera
position is `(0,9,13)`, target `(0,0,2)`, directional/environment intensities are
2/1 and exposure is 0.5. All six products import completely, the sweeps remain
visible without seam caps, and no VUID/synchronization hazards appear. Local
images, telemetry, logs and results are under `out/ifc-review/remaining-curves/`.

The next-feature gallery adds closed and 3D hollow polygonal fillets, varying
and curved sectioned surface meshes, and an oblique polygon-bounded Boolean cut.
Four captures use deferred/forward rendering with TAA off/on, 1280x720, MSAA 1,
directional/environment intensities 2/1 and exposure 0.5. Camera position is
`(0,10,16)`, target `(0,0,-1)`. All six products import completely without
VUID/synchronization hazards. Evidence is local under `out/ifc-review/next-features/`.

The profile/B-rep gallery contains filleted sloped L/U/I sections, a cut-open
faceted cavity and a planar advanced B-rep with a through-hole. Four captures use
the same render settings as above, with camera `(0,11,17)` and target `(0,1,0)`.
All six products import completely in both techniques, with and without TAA,
and no VUID/synchronization hazards appear. Images, telemetry, logs and results
are local under `out/ifc-review/brep-profiles/`. The Visual Studio Release build
and ten selected suites pass; ten optional USD cases lack their sample assets.

The curved-face gallery displays cylindrical and spherical bands, an annular
toroidal band, a rational spline sector and a bilinear spline box. Four captures
use deferred/forward rendering with TAA off/on, 1280x720, MSAA 1, directional
intensity 2, environment intensity 0.2 and exposure 0.3. Camera position is
`(12,12,21)`, target `(0,1,0)`. All six products, including the floor, import
completely with no VUID/synchronization hazards. The surfaces shade smoothly,
the toroidal opening remains clear and the spline faces retain their curvature.
Images, telemetry, logs, exported fixtures and results are local under
`out/ifc-review/curved-brep/`.

## Reproduce

From a Visual Studio Developer Console, with manifest dependencies installed:

```powershell
cmake --build out/build/visual-studio --config Release --target VulkanSceneRenderer ifc_tessellated_loader_tests dotbim_loader_tests ifcx_loader_tests usd_loader_tests sample_model_regression_tests
ctest --test-dir out/build/visual-studio -C Release --output-on-failure -R '^(ifc_tessellated_loader_tests|dotbim_loader_tests|ifcx_loader_tests|usd_loader_tests|sample_model_regression_tests)$'
$env:CONTAINER_IFC_SAMPLE_ROOT = "$PWD/out/build/visual-studio/models/buildingSMART-IFC5-development/examples"
$env:CONTAINER_IFC_REVIEW_REPORT = "$PWD/out/ifc-review/import-review.json"
New-Item -ItemType Directory -Force out/ifc-review | Out-Null
& out/build/visual-studio/tests/ifc_tessellated_loader_tests.exe

# Optional: export the validated curved B-rep fixtures for interactive review.
$env:CONTAINER_IFC_CURVED_FIXTURE_ROOT = "$PWD/out/ifc-review/curved-brep/fixtures"
& out/build/visual-studio/tests/ifc_tessellated_loader_tests.exe --gtest_filter=IfcCurvedBrep.*

$env:CONTAINER_RUN_GPU_IFC_AREA_PROFILES = '1'
$env:CONTAINER_RUN_GPU_FORWARD_CULLING = '1'
ctest --test-dir out/build/visual-studio -C Release --output-on-failure -R '^(ifc_.*_gpu_regression|forward_culling_gpu_regression)$'

$exe = "$PWD/out/build/visual-studio/Release/VulkanSceneRenderer.exe"
$sample = "$env:CONTAINER_IFC_SAMPLE_ROOT/Hello Wall/hello-wall.ifc"
& $exe --model $sample --hidden --no-ui --no-taa --validation --msaa 1 --width 960 --height 540 --display-mode lit --no-bloom --directional-intensity 2 --environment-intensity 1 --exposure 0.25 --camera-position 12 7 14 --camera-target 5 1.5 -2 --screenshot "$PWD/out/ifc-review/hello-wall.png"
```

## Library choices

The native importer uses permissively licensed components. These are distinct
from a complete IFC schema and geometry conversion backend:

| Library | License | Role and tradeoff |
| --- | --- | --- |
| [Manifold](https://github.com/elalish/manifold/blob/v3.5.4/LICENSE) | Apache-2.0 | Integrated solid Boolean kernel. It requires closed, consistently oriented input meshes and does not parse IFC. |
| [Clipper2](https://github.com/AngusJohnson/Clipper2/blob/main/LICENSE) | Boost-1.0 | Integrated through Manifold for planar geometry operations. It is not an IFC reader. |
| [Mapbox Earcut](https://github.com/mapbox/earcut.hpp/blob/master/LICENSE) | ISC | Integrated planar polygon triangulation. |
| [Assimp](https://github.com/assimp/assimp/blob/master/LICENSE) | BSD-3-Clause | Has an [IFC importer](https://github.com/assimp/assimp/blob/master/code/AssetLib/IFC/IFCLoader.cpp). A possible fallback to evaluate against actual assets; its existence does not establish full modern IFC coverage or preservation of all BIM metadata. |
| [IFC++ / IfcPlusPlus](https://github.com/ifcquery/ifcplusplus/blob/master/LICENSE.txt) | MIT | An IFC reader and geometry stack. Its [maintainer describes it as largely archived](https://github.com/ifcquery/ifcplusplus), so adopting it would add maintenance work. Viewer dependencies and bundled components need review for the selected build configuration. |

[web-ifc](https://github.com/ThatOpen/engine_web-ifc/blob/main/LICENSE.md)
uses MPL-2.0 and [IfcOpenShell](https://github.com/IfcOpenShell/IfcOpenShell)
uses LGPL-3.0-or-later; these are copyleft rather than strictly permissive
licenses. The current choice keeps the renderer's native metadata/placement
handling and adds Manifold for the reviewed missing solid operations. It does
not claim complete IFC conformance.

## Remaining coverage and review

Scene Controls discovers both IFCX layers and native STEP IFC examples.
Native files have a `(STEP)` suffix in the sample picker, so the two formats
have distinct labels and ImGui IDs. Discovery includes the buildingSMART IFC
sample repository, rather than requiring tessellation/extrusion token hints.
Failed loads retain the detailed importer error in the UI and renderer log.
The previous scene is restored when an auxiliary load fails.
GitHub archive downloads can contain Git LFS pointer files. Asset generation
materializes IFC/IFCX payloads at the archive's recorded Git revision and verifies
their declared SHA-256 and byte size before replacing each pointer. Cached real
model files require no further LFS download. A failed or corrupt download keeps
the pointer intact and fails the asset target, so packaging cannot silently
include placeholder models.
BIM loads use an exterior camera overview. The interior hall heuristic remains
available for primary glTF scenes such as Sponza; applying it to a thin IFC wall
could start the camera inside the model's bounds and show a blank-looking view.

The native coverage review and its independent geometry and rendering criteria
are tracked in [#67](https://github.com/semihguresci/VulkanSceneRenderer/issues/67).

Ambiguous tag transitions, incompatible sharp joins, uncertified singular
charts and polar trims with separate meridians or holes meeting an authored seam
remain outside native coverage. Swept surface limits include standalone
revolutions with cusps or axis crossings and multi-chart boundaries without
enough 3D geometry to select their chart. IFC swept surfaces use
`CURVE` profiles. An arbitrary `AREA` profile with voids can be used with an
`IfcExtrudedAreaSolid`.
[Swept surface](https://standards.buildingsmart.org/IFC/RELEASE/IFC4_3/HTML/lexical/IfcSweptSurface.htm)
Swept-area solids cover the IFC4 parameterized profile families listed above.
IFC4 replaced the legacy crane-rail types with arbitrary closed or asymmetric I
profiles. [IFC4 profile changes](https://standards.buildingsmart.org/IFC/RELEASE/IFC4/FINAL/HTML/schema/ifcprofileresource/lexical/ifcparameterizedprofiledef.htm)

Periodic trims without a valid connector at shared samples, ambiguous chart
lifts and inputs that exceed the search budgets produce diagnostics. Each
omitted representation is reported.

The Hello Wall body surfaces agree across STEP/IFCX at sampled triangle corners,
edge midpoints and centroids in both directions within 0.01 mm, allowing
different triangulation. Tekla overall bounds agree within 0.01 mm. Representative
shared wall, column, beam, slab and footing bodies pass bidirectional corner and
centroid surface checks with a 2 mm combined chord-error budget. IFCX has no
reinforcing-bar meshes in this export; swept disks instead have independent
analytic volume and normal tests. These checks do not establish equivalence for
every product or material. The sampled recovery requirements from
[#61](https://github.com/semihguresci/VulkanSceneRenderer/issues/61) are implemented;
further native IFC coverage is tracked separately in #67.
