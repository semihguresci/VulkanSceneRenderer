# Surveyed neural site captures

To prepare calibrated imagery, record scan provenance and package a trained
export, follow the [offline site capture workflow](site-capture-packages.md).
For district-scale captures, use the [streamed Gaussian tile manifest](gaussian-tile-manifest.md).

Use **IFC Sources → Site frame** to establish the project coordinates and
height datum. In **Layer references → Neural site captures**, browse to a
survey registration JSON and choose **Register neural capture**. Graphdeco
PLY and SPZ captures draw over the IFC and terrain in Forward and Deferred
raster views. **Frame capture** moves the camera to the registered bounds.
Turn off **Visible in raster views** to inspect the design on its own.

Open the capture row to inspect the solved scale, individual horizontal and
vertical residuals, fit RMS, and withheld check RMS. Controls in the fit
should span the site. Keep independent surveyed observations in the withheld
set. A weak baseline or large withheld error warrants checking the
registration before using it for design review.

Use **Save workspace** to store the registration with the IFC, terrain and
orthophoto in the `.vsrfederation` project. Keep the referenced files together
when moving the workspace. Reopening checks their byte counts and SHA-256
fingerprints. The saved workspace contains the registration and camera
calibration, so the import JSON is optional after saving.
Registration manifests can be up to 2 MiB. A workspace can store up to
8 MiB of combined registration and calibration metadata. The Gaussian site
captures share a 512 MiB GPU asset budget.

## Registration JSON

The following example uses three fit controls and an independent check.
Replace the example survey readings, filename, byte count and SHA-256 with
values from your capture. Use the same projected horizontal CRS as the site.
The source axes may be `yUp` (right/up/back) or `zUp` (right/forward/up).
The survey axis order may be `eastingNorthingHeight` or
`northingEastingHeight`. All three survey coordinates use the declared
`metresPerSurveyUnit`. Source units are recorded as authored and the
registration determines their metric scale.

```json
{
  "format": "VulkanSceneRendererNeuralCapture",
  "version": 1,
  "key": "entrance-scan",
  "name": "Entrance scan",
  "representation": "gaussianSplats",
  "source": {
    "path": "scans/entrance.ply",
    "fingerprint": {"byteSize": 12345, "sha256": "<replace with lowercase SHA-256>"}
  },
  "sourceAxes": "yUp",
  "sourceUnits": "reconstructionUnits",
  "sourceOrigin": [0, 0, 0],
  "horizontalReference": "EPSG:25832",
  "verticalReference": "EPSG:5783",
  "axisOrder": "eastingNorthingHeight",
  "metresPerSurveyUnit": 1,
  "surveyTransform": null,
  "controls": [
    {"source": [0, 0, 0], "surveyTarget": [450037.5, 5409988.5, 35.4375], "checkOnly": false},
    {"source": [2, 0, 0], "surveyTarget": [450039, 5409988.5, 35.4375], "checkOnly": false},
    {"source": [0, 1, -2], "surveyTarget": [450037.5, 5409990, 36.1875], "checkOnly": false},
    {"source": [1, 0, -1], "surveyTarget": [450038.25, 5409989.25, 35.4575], "checkOnly": true}
  ],
  "provenance": {
    "captureId": "survey-entrance-01",
    "method": "photogrammetry",
    "capturedAt": "2026-10-08",
    "producer": "Site survey team",
    "notes": ""
  },
  "cameras": [],
  "dependencies": []
}
```

For a supplied placement, set `surveyTransform` to an object with `origin`
and `surveyFromRebasedSource`. The origin is a surveyed location in the
declared survey order and units. The transform is a column-major array of
16 numbers. It maps rebased source coordinates to East, Up and −North
offsets in metres from the surveyed origin. It must contain a proper
rotation, translation, and positive uniform scale. Fit controls may be
omitted by using an empty list. Include check controls to verify the
supplied transform against independent measurements.

Control points use raw source XYZ. For `zUp`, the canonical coordinates of
`[x, y, z]` are `[x, z, -y]`. Give `sourceOrigin` in those canonical axes,
near the capture. The supplied transform and camera poses also use
canonical axes. Source offsets and projected survey coordinates are
computed in double precision before the draw transform is sent to Vulkan.

A camera entry contains `id`, `width`, `height`, `fx`, `fy`, `cx`, `cy`,
and `sourceFromCamera`. The pose is a rigid column-major camera-to-source
matrix with right, down and forward camera axes. The `distortion` field is
`null` or an array of `[k1, k2, p1, p2, k3]`. Set `image` to `null` or to a
relative image path. Record each image and other referenced capture file in
`dependencies` using the same path and fingerprint structure as `source`.
Dependency paths are relative to the main capture file's directory.
The primary `source.path` is relative to the registration JSON.

Use `null` for an unresolved height datum. A capture with an unresolved or
different datum is saved for inspection with horizontal residuals. Raster
placement and vertical comparisons resume after registering consistently
converted survey observations. The `nerf` representation stores registration,
provenance and calibrated poses for a [neural radiance field](neural-radiance-fields.md).
Use a `.vsrnerf` source to render it in the BIM viewport.
