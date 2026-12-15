# Gaussian tile manifest

A `.vsrtiles` file describes one local replacement hierarchy. Every tile
has a fingerprinted payload, so the parent provides a usable coarse view
while its children are loading. Author child payloads to preserve the
parent's coverage at greater detail. The manifest load reads metadata only.
Tile sources are resolved and verified individually when requested.

## Version 1

The root JSON object contains `format: "VulkanSceneRendererGaussianTiles"`,
`version: 1`, the zero-based `root` tile index, `provenance`, and `tiles`.
Provenance records `captureId`, `method`, `capturedAt`, `producer`, and `notes`.
Each object in `tiles` has these fields.

| Field | Meaning |
| --- | --- |
| `id` | A unique stable string used for diagnostics. |
| `origin` | Three double-precision coordinates in canonical capture metres, in the right/up/back convention. |
| `boundsMin`, `boundsMax` | The tile-local AABB in metre offsets from `origin`. Enclose the rendered splat bounds. After applying origins, a child AABB fits inside its parent's AABB. |
| `geometricError` | A finite, nonnegative error in metres. It decreases at each refinement level. |
| `children` | An array of zero-based tile indices. A leaf has an empty array. |
| `source` | A portable relative `path` and a `fingerprint` with exact `byteSize` and lowercase `sha256`. |
| `gpuBytes` | Upper bound on the tile's packed GPU data. Sum `splatCount × (48 + 12 × coefficientCount)` across the tile's fields. |

Tile payloads can use supported Graphdeco PLY, SPZ, or self-contained
Gaussian glTF 2.0 (`.gltf` or `.glb`). Payload vertices are expressed in
tile-local coordinates. Apply the source registration to the double-precision
tile origin before converting to the renderer's coordinates. The IFC site
registration supplies the projected reference, absolute site placement and
height datum. [Native site registration](neural-site-captures.md) · [Khronos Gaussian splats](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_gaussian_splatting)

The format permits at most 4 MiB of manifest JSON, 4,096 tiles, 64 children
per tile, and 16 levels. Tile files and declared GPU data are each limited
to 16 MiB per tile. The version, fields, tree, bounds and receipts are
validated before the manifest becomes usable. Individual tile payloads
have distinct relative paths. Tile source resolution checks that the
resolved file remains inside the manifest directory.

## Use in an IFC workspace

In a [neural site registration](neural-site-captures.md), set `representation`
to `gaussianTiles`, `sourceAxes` to `yUp`, and `sourceUnits` to `metres`.
Point `source.path` at the `.vsrtiles` file and record its fingerprint.
Keep the manifest and its relative tile paths together when moving the
workspace. The registration supplies the survey transform, so the renderer
subtracts the large source origin in double precision before submitting local
tile transforms to Vulkan. A workspace that contains a tiled layer saves
as edition 9.

Use **Frame capture** to see the registered extent and **Visible in raster
views** to toggle coverage. Forward and Deferred reuse the normal Gaussian
splat pass, including opaque IFC and terrain depth. The layer shows its
visible, resident, and loading counts. A missing or corrupt child keeps its
parent visible for the affected region. Once the source files have been
restored, **Retry failed tiles** rechecks their fingerprints.

Tile requests are prioritized by visible screen-space error and respect
separate resident, pending and in-flight retirement accounting. The renderer
queries the largest device-local heap before admitting new tiles. When
available, `VK_EXT_memory_budget` supplies the current budget and usage.
Otherwise the Vulkan Memory Allocator provides an estimate. All layers share
the available space and respect a user-selected scene asset cap. Pending
requests reserve space for their payload and Vulkan allocation overhead.
At most two tiles decode concurrently and at most one uploads per frame.
The screen-space error target is two pixels. Coarse coverage stays in the
draw list until the visible children can replace it together. Evicted
allocations continue counting until the frame fences retire. In telemetry,
`drawTileSplats` counts the points in tiles submitted for drawing and
`residentSplats` includes cached tiles. A point can still be occluded or
culled before it contributes color to the viewport.

If the shared transparency pool overflows, the renderer samples the heap
backing its existing node buffers. It accounts for the extra nodes across
all swapchain images and the device's storage buffer range. If the pool
cannot grow, the renderer reports dropped transparent fragments.

The shader reserves nodes with a single atomic addition when the maximum
number of fragments per counter fits in 32 bits. For dense views, each
splat gets a smaller screen region where that bound still holds. Fragments
outside it use the slower saturating counter. Both paths use the same
depth ordering, color and opacity.

## Reproduce the Belval flight

The fixture uses the 1.5 km Belval district crop of ACT's 2024 LiDAR and
2025 orthophoto. It has 163 SPZ tiles at four sampling levels and a separate
full-resolution SPZ reference using the same leaf sample values. The district
IFC workspace gives the views real authored context. The Gaussians represent
the measured ground surface and its aerial color. The independent IFC geometry
represents buildings. [Belval site sources](belval-site-section.md)

| Grid spacing | Nonempty tiles | Gaussian count |
| --- | ---: | ---: |
| 6 m | 1 | 60,710 |
| 3 m | 4 | 242,739 |
| 1.5 m | 16 | 970,755 |
| 0.5 m | 142 | 8,736,795 |

The finest level has nine times as many samples as the historical flight.
Each uses a distinct orthophoto pixel. The baker uses the
[0.5 m campus survey](../examples/belval/belval-dtm2024.tif) in the central
500 m and the district's 1.5 m survey elsewhere. There are 1,859,199 measured
heights and 6,877,596 bilinearly interpolated heights. Survey gaps stay
empty. The full-resolution GPU payload is 524,207,700 bytes. Parent levels
provide replacements and are excluded from that count.

| Original 1.5 m ground layer · 970,755 splats | Dense 0.5 m ground layer · 8,736,795 splats |
| --- | --- |
| ![Original parking rows with blurred vehicle outlines](images/gaussian/belval-original.png) | ![Denser parking lot showing individual cars, markings and the crossing](images/gaussian/belval-dense.png) |

Both stills use the same camera at stop 8 and the full static SPZ for each
resolution. Compare the cars and lane markings in the foreground. The white
buildings are the same IFC shells in both images. For textured buildings
at eye level, [walk through the campus](belval-district-map.md#walk-through-the-campus).

![A flight from the district overview toward white IFC blocks on the surveyed terrain and back](images/gaussian/belval-flight.gif)

These 17 camera stops from the dense Deferred raster replay play at 4 fps
for inspection. Follow the road junctions as the camera descends. Parent
tiles stay visible until the finer tiles can replace them.

On an RTX 2080 SUPER at 640 × 360, the first terrain appeared in 53.2 ms.
The flight peaked at 6,760,999 resident splats and 3,259,316 submitted for
drawing. At stop 8 the renderer submitted 3,111,795 splats. The resulting
image matched the full 8,736,795-splat reference pixel for pixel.
Forward raster also matched its own reference at stop 8, with a peak of
3,486,795 submitted splats during its flight. Its 95th-percentile GPU
times were 19.3 ms streamed and 29.7 ms static.

| Deferred GPU graphics time, 95th percentile | Before the shader change | With bounded reservations |
| --- | ---: | ---: |
| Streamed, dense | 725.4 ms | 18.7 ms |
| Static, dense | 461.4 ms | 24.4 ms |

Both runs used the same route and dense input. All 17 static images were
identical across the two runs. No sampled pose reported an OIT overflow.
These timings include the frames recorded by the validation replay. Use
`gaussian-tile-flight.json` for the timings, per-pose tile counts and
streamed image differences on another GPU.

Use the [fixture baker](../tests/validation/bake_belval_gaussian_tiles.py)
with NumPy, Pillow and Rasterio. Append `--legacy` to the bake command to
reproduce the previous 85-tile hierarchy. Pass the district source folder containing
`belval-district-dtm2024.tif` and `belval-district-ortho2025.png`.

```powershell
python tests/validation/bake_belval_gaussian_tiles.py district belval-tiles
python tests/validation/bim_gaussian_tiles_windows_runtime_regression.py `
  --build-dir build/native --output-dir tile-flight --fixture belval-tiles `
  --workspace district/belval-district.vsrfederation --technique deferred-raster
```

Run the [Vulkan replay](../tests/validation/bim_gaussian_tiles_windows_runtime_regression.py)
from a Visual Studio developer shell against the Release build. It visits
the same overview, approach, and BIM close-up poses for both streamed and
static captures. It compares projected tile-seam neighborhoods with nearby
control samples. Differences between successive residual images measure
transitions separately from scene motion in the static reference. The report
also records first useful coverage, GPU frame time percentiles, VMA
device-local allocation samples, encoded bytes, and observed replacement and
eviction. Encoded transfer size counts each completed tile request's logical
payload once. Local verification and decoding can read those bytes more than
once.

## Open Geospatial Consortium 3D Tiles adapter evaluation

An explicit 3D Tiles 1.1 hierarchy with `REPLACE` refinement and local,
self-contained glTF 2.0 Gaussian content is the closest portable source.
An offline adapter could flatten nested tile transforms, convert or bound
oriented volumes in the site's projected metre coordinates, scale geometric
errors, and hash each resulting payload. Region volumes describe geodetic
positions and require their own conversion. `ADD` refinement, implicit
subtrees, external tilesets and remote content require separate traversal or
fetching rules. [OGC 3D Tiles 1.1](https://docs.ogc.org/cs/22-025r4/22-025r4.html)

Belval's official ACT photomesh is a practical test of the hierarchy and
placement problem. The national `Cesium/tileset.json` leads to a 19.7 MB
`pyramid/tileset.json`, both with `asset.version` set to `0.0`. The sampled
neighborhood content is a legacy b3dm containing glTF 1.0 textured
triangles with an ECEF `CESIUM_RTC` center. The existing district data
preparation converts selected tiles to a textured, georeferenced GLB
through the local LUREF frame. A Gaussian version needs its own splat
export or explicit surface-to-splat conversion with measured error.
For runtime streaming, the native manifest keeps the CRS transformation
in the surveyed registration and uses only the supported Gaussian payloads.
[ACT dataset](https://data.public.lu/en/datasets/maquette-3d-du-grand-duche-de-luxembourg/) · [Published ACT 3D Tiles index](https://acts3.geoportail.lu/3d-data/3d-tiles/mesh3D/mesh3D_2020_v2/Cesium/tileset.json)
