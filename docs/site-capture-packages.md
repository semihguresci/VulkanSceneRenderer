# From site photography to an IFC capture layer

Keep the calibrated source capture and the renderer export as separate
directories. The source package keeps the original images, cameras and survey
evidence. The export can travel with a BIM workspace without carrying the
original image set. Both use local relative paths and SHA-256 fingerprints.

## Calibrate and package source images

Use the registered sparse model from COLMAP 3.13.0. Preserve the image names
from calibration, including relative subfolders. The importer accepts both
binary and text COLMAP models. For a fresh dataset, use feature extraction,
matching and sparse reconstruction, then choose a connected reconstruction.
Sequential matching is appropriate for video or an ordered flight. Register
all images before splitting them for neural training. [COLMAP pipeline](https://colmap.github.io/legacy/3.13/tutorial.html) · [PyCOLMAP 3.13.0](https://pypi.org/project/pycolmap/3.13.0/)

For video, extract frames and retain the decoded presentation timestamp from
the original track in `timestampNanoseconds` with a `clock` name for that
track. Keep the source clock and GNSS reference when available. Choose held-out
views before training and exclude them from optimization. They can still be
calibrated against the same sparse reconstruction for image comparison.

Install the pinned COLMAP conversion dependency in a local Python environment.

```powershell
python -m pip install pycolmap==3.13.0 numpy Pillow
python tools/import_site_capture.py sparse/0 images source-metadata.json plaza-capture
python tools/site_capture_package.py plaza-capture/capture.json
```

For a small photo or drone batch with a single camera, this is a CPU-only
reconstruction using the same pinned package. Use a fresh `reconstruction`
directory for each new calibration.

```python
from pathlib import Path
import pycolmap as pc

Path("reconstruction").mkdir()
db = "reconstruction/database.db"
features = pc.FeatureExtractionOptions(max_image_size=1600, use_gpu=False)
matching = pc.FeatureMatchingOptions(use_gpu=False)
mapping = pc.IncrementalPipelineOptions(min_model_size=6, multiple_models=False)
mapping.mapper.init_min_tri_angle = 8
pc.extract_features(db, "images", camera_mode=pc.CameraMode.SINGLE,
                    camera_model="SIMPLE_RADIAL", extraction_options=features, device=pc.Device.cpu)
pc.match_exhaustive(db, matching_options=matching, device=pc.Device.cpu)
pc.incremental_mapping(db, "images", "reconstruction", options=mapping)
```

Pass the resulting registered model directory, such as `reconstruction/0`,
as the first argument to `import_site_capture.py`.

`source-metadata.json` declares the raw capture axes and optionally adds
per-frame metadata, survey observations or scan files beside it. Frame keys
match the COLMAP image names. This example mixes a ground photo with a drone
holdout and a frame from a video track.

```json
{
  "captureId": "plaza-capture-01",
  "sourceAxes": "yUp",
  "metricScale": {"status": "unknown", "metresPerSourceUnit": null},
  "defaultSource": "groundPhoto",
  "frames": {
    "drone/north-004.jpg": {"source": "dronePhoto", "split": "heldOut"},
    "video/frame-0201.png": {
      "source": "videoFrame",
      "timestampNanoseconds": 6700000000,
      "clock": "walkthrough-track-0"
    }
  }
}
```

The importer preserves the focal lengths, principal point and supported
Brown–Conrady distortion models. Use COLMAP image undistortion and its matching
camera model for unsupported projection models. `sourceFromColmap`, when
provided, is a proper rigid column-major map into the capture's canonical
Y-up frame. Without it, the COLMAP world is already treated as canonical.
If the orientation is estimated from cameras, record that method in provenance.

`conversion.json` shows occupied image grid cells, residuals from shared
sparse points and the train/held-out coverage. The exposure statistic compares
linear luminance at tracked points in overlapping images and reports the
absolute deviation from each point's median in EV. It reflects pose error,
view dependence and lighting changes as well as exposure. A bad calibration
that exceeds the per-image reprojection limit produces a rejected-view report
and no published output. Missing tracks, survey controls and held-out views
remain visible in the report. Image-grid coverage is a sparse diagnostic for
the available observations.

## Version 1 source package

Use `schema: "container.site-capture-package"` and `version: 1` in
`capture.json`. The validator checks decoded image dimensions, proper camera
and scan transforms, fingerprints and portable paths before an export is
packaged. A manifest is limited to 64 MiB with at most 100,000 frames and
100,000 scan entries. Each image is limited to 64 Mi pixels.

| Record | Content |
| --- | --- |
| Capture | `captureId`, raw `sourceAxes` (`yUp` or `zUp`), `metricScale`, `frames`, optional `scans`, `survey` and `provenance`. |
| Frame | Unique `id`, `source` (`groundPhoto`, `dronePhoto` or `videoFrame`), `split` (`train` or `heldOut`), image reference, pixel `width`, `height`, `fx`, `fy`, `cx`, `cy`, `distortion`, and `sourceFromCamera`. |
| Distortion and pose | `distortion` is null for a pinhole image or `[k1, k2, p1, p2, k3]`. The column-major rigid transform maps right/down/forward camera axes into the canonical right/up/back capture frame. |
| Time and GNSS | Optional `timestampNanoseconds` and `clock` are paired. `gnss` preserves WGS84 longitude/latitude and optional receiver height reference and accuracy. |
| Scan | `kind` is `lidar` or `photogrammetry`, `file` is fingerprinted, and `sourceFromScan` places its raw XYZ into the canonical capture with positive uniform scale. Optional `confidence` preserves the field name and bounds. Scan file paths in importer metadata resolve from the metadata directory. |
| Metric scale | `status` is `measured`, `estimated` or `unknown`. A known or estimated scale has a positive `metresPerSourceUnit`; the unknown scale value is null. An optional `method` explains the evidence. |
| Survey | A projected reference, vertical reference, native axis order, linear units and `controls`. Each control includes raw capture `source`, `surveyTarget` and `checkOnly`. A control outside the fit can measure the solved alignment independently. |
| File reference | `path` plus `fingerprint` with `byteSize` and lowercase `sha256`. |

The measured survey workflow also accepts native XYZ point evidence for direct
BIM inspection. Store a scan confidence field and its unmodified data when
the source supplies it. Survey placement uses the capture's raw XYZ
convention. Camera and scan poses use canonical Y-up even for a Z-up payload.
[Measured survey registration](ifc-import.md) · [Native neural site registration](neural-site-captures.md)

## Export and verify a renderer package

Train locally from the calibrated images and their recorded train split, or
use a published checkpoint with the exact camera export and training metadata.
Pin the training tool revision and keep its configuration file. A GraphDeco
Gaussian PLY or supported SPZ can be packaged directly. A trained NeRF can be
sampled into a bounded `.vsrnerf` using the grid packer. The TensoRF benchmark
baker demonstrates this for a pinned, published checkpoint. It reconstructs
the model's original camera convention for comparison. [NerfBaselines](https://github.com/nerfbaselines/nerfbaselines) · [NeRF format and benchmark bake](neural-radiance-fields.md)

```powershell
python tools/site_capture_outputs.py pack plaza-capture/capture.json point_cloud.ply plaza-export `
  --output-id plaza --training-tool NerfBaselines `
  --training-revision 1.2.8.dev10+gedf1f6f.d20250124 --training-method Taming-3DGS `
  --training-config nb-info.json --registration survey.json
python tools/site_capture_outputs.py verify plaza-export --capture plaza-capture/capture.json
```

`asset.json` records the model, capture metadata and training configuration
checksums, versioned format information and coverage. `capture-metadata.json`
is an audit snapshot. Verify with `--capture` to check the original images
and confirm the same capture fingerprint. For an export with a different
Gaussian basis, `--asset-from-capture` receives the proper canonical
capture-to-asset similarity. A NeRF's training-to-source transform is in the
`.vsrnerf` header.

To emit `site.json`, supply `survey.json` with the same projected reference,
axis order and unit keys as the source survey record. Include fit controls or
an explicit `surveyTransform` in the output asset frame. The packer includes
the matching held-out cameras by default. `--camera-id` can choose calibrated
preview cameras explicitly. The native viewport uses a pinhole projection.
Use the corresponding undistorted images to judge render alignment. Open the
result through **IFC Sources → Site frame → Layer references → Neural site
captures** and save the workspace.

## Fixture results

The Windows CPU conversion used pinned PyCOLMAP 3.13.0. The source captures
have unknown geographic scale. The fixture placement used for native loads
is synthetic. The original LLFF exports are documented by their publisher.
[LLFF source images and calibration](https://huggingface.co/datasets/nerfbaselines/nerfbaselines-data/tree/8bb6cf1/llff) · [LLFF benchmark](https://nerfbaselines.github.io/llff) · [ETH3D Courtyard](https://www.eth3d.net/datasets)

| Source | Train / held out | Worst per-image p95 reprojection | Median overlap exposure deviation | Package time |
| --- | ---: | ---: | ---: | ---: |
| LLFF Room | 38 / 3 | 2.89 px | 0.078 EV | 6.4 s |
| LLFF Fortress | 39 / 3 | 3.40 px | 0.077 EV | 9.3 s |
| ETH3D Courtyard | 33 / 5 | 3.30 px | 0.161 EV | 17.0 s |
| St. George Church UAV | 11 / 3 | 1.55 px | 0.076 EV | 1.1 s |

The St. George test reconstructed 14 consecutive UAV photos at 1,600 pixels
on the long edge. CPU feature extraction, matching and sparse reconstruction
took 37.7 seconds and recovered 5,303 sparse points. All 14 frames preserve
their original GNSS metadata. The saved pose-to-image mapping comes from this
reconstruction. The photogrammetry cloud also retains per-point reprojection
errors as a confidence field. [Heritage3DMtl St. George source images](https://zenodo.org/records/13370335)

Increasing the LLFF Room focal length by 18% while retaining its matched
points and poses rejected all 41 views. The per-view p95 residual ranged
from 312 to 396 pixels. A separate round trip exercises ground photos,
drone photos and timestamped video frames with GNSS, scan confidence and
survey controls.

The native loaders decoded all four exported assets and their three
matched cameras. NeRF bake times include CPU reference rendering. Gaussian
times measure packaging an already trained checkpoint. Image metrics compare
the published Gaussian renders or the bounded NeRF CPU grid to their
corresponding photos at held-out camera positions.

| Export | Asset size | Conversion | Held-out PSNR vs photos |
| --- | ---: | ---: | ---: |
| TensoRF LLFF Room, bounded NeRF | 49.88 MiB | 18.2 s CPU bake | 16.6–18.8 dB |
| TensoRF LLFF Fortress, bounded NeRF | 49.88 MiB | 14.8 s CPU bake | 13.8–17.6 dB |
| Taming-3DGS Mip-NeRF 360 Room | 53.24 MiB | 0.22 s packaging | 29.5–31.1 dB |
| Taming-3DGS Mip-NeRF 360 Garden | 464.40 MiB | 0.79 s packaging | 24.9–28.6 dB |

The Gaussian reference renders are within 0.07 EV of their held-out photos
in mean luminance. The finite LLFF bakes are darker by roughly 0.36–0.70 EV
in these views. The asset receipt records the inputs and tool revision for
repeating the comparison. The Taming-3DGS checkpoint use follows its source
license and the underlying GraphDeco research terms. [Pinned Gaussian releases](https://huggingface.co/nerfbaselines/nerfbaselines/commit/45370803a62cf87ec28c5c46b0552d9fa3608b60) · [Pinned TensoRF releases](https://huggingface.co/nerfbaselines/nerfbaselines/tree/b152c6b3a7c9ea1a7b5291f6a0048f9d0a64eb38/tensorf/llff) · [Taming-3DGS license](https://github.com/humansensinglab/taming-3dgs/blob/main/LICENSE.md)
