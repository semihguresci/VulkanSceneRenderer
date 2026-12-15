# Surveyed neural site captures

To prepare calibrated imagery, record scan provenance and package a trained
export, follow the [offline site capture workflow](site-capture-packages.md).
For district-scale captures, use the [streamed Gaussian tile manifest](gaussian-tile-manifest.md).
For shared sun and environment lighting, see [relightable site captures](relightable-site-captures.md).
To align a single calibrated photograph using picked IFC landmarks, see
[site photograph registration](photo-registration.md).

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
Choose a view in the capture's **Calibrated cameras** menu to inspect it with
the original pose and lens. Saving while that view is active restores the
same camera on open. Choose **Return to editor camera** before saving if the
workspace should open in the fitted scene view. A missing capture file leaves
the workspace available with the editor camera and a diagnostic.
Registration manifests can be up to 2 MiB. A workspace can store up to
8 MiB of combined registration and calibration metadata. Gaussian buffers
use the device allocation limits. [Tiled captures](gaussian-tile-manifest.md)
admit requests based on available GPU memory and keep a parent visible
while finer tiles are pending.

See the [real-site replay guide](scan-to-bim-replay.md) for the Belval district
and ETH3D Pipes validation cases.

## Review capture coverage

In a Forward or Deferred raster viewport, open **Diagnostics** and use
**Capture Coverage** to inspect visible reconstruction opacity in grayscale.
Black includes gaps and areas hidden by opaque scene geometry. Toggle the
capture or the design layer to tell those cases apart. **Capture Overlap**
shows capture opacity in cyan and visible transparent mesh opacity in red.
Mixed colors indicate that both contributed to the same pixel. **Capture
Occlusion** shows capture opacity behind opaque scene geometry in amber and
exposed capture opacity in cyan. Hide other scene layers to inspect how a
specific proposal covers the scan.

| Lit viewport | Capture Coverage | Capture Overlap |
| --- | --- | --- |
| ![Orange radiance field crossing the left side of a blue glass pane in an IFC doorway](images/neural/doorway-viewport.png) | ![Grayscale field opacity fading to black partway across the doorway](images/neural/doorway-capture-coverage.png) | ![Cyan field, pale overlap in the middle and a red strip of glazing on the right](images/neural/doorway-capture-overlap.png) |

Follow the pane from left to right. The pink area in the lit view combines
the orange field and blue glazing. Where the field ends, the pane stays
blue. That strip is black in **Capture Coverage** and red in **Capture
Overlap** because only the transparent proposal contributes there.

These views report rendered opacity. The capture formats supply density or
splat opacity as a coverage signal. Use the registration controls and
independent check residuals to evaluate positional confidence. In a region
expected to contain surveyed surfaces, inspect low coverage from more than
one view before interpreting it as a scan hole.

Expand **Capture exclusion regions** on a registered capture to remove the
captured copy of a wall, terrain feature, or other replaced object. Add a box,
enter its minimum and maximum corners in project XYZ metres, and choose
**Apply exclusion regions**. Boxes stay in the project frame when you adjust
the capture's preview placement. The workspace stores up to eight boxes per
capture. The global section plane and scene clip box also clip the capture.
Selection and engineering measurements use their IFC or survey sources.

| Capture Occlusion | After excluding the field in front of the glass |
| --- | --- |
| ![Cyan exposed field with a pale vertical band over the opaque IFC wall](images/neural/doorway-capture-occlusion.png) | ![Darker cyan rectangle in the opening after removing only the foreground part of the field](images/neural/doorway-masked-capture-occlusion.png) |

The darker rectangle still has some cyan because the box stops at the glass.
Field samples behind the pane remain visible. The pale band on the left marks
the IFC wall, where some of the field is hidden by opaque geometry.

Registered Gaussian splats and transparent IFC/glTF geometry share a reverse-Z
depth order along each view ray. A splat uses the same billboard depth for
opaque-depth testing, transparency sorting, and clipping in project metres.
The gather decodes sRGB capture color to scene-linear RGB when the capture
uses that encoding. Splat opacity comes from the projected Gaussian footprint.
The resolve composites the capture and mesh colors with their opacity.

For a matching interactive view and still, select the same calibrated camera
and use the Forward or Deferred viewport capture at the desired resolution.
The saved alignment, layer visibility, and exclusion boxes apply to both. See
[radiance field composition](neural-radiance-fields.md) for depth and
transparency limits. Path tracing and Vulkan ray tracing retain the BIM scene
and the saved registration for later use in a raster view.

### Reproduce the doorway comparison

The five 480 × 360 images above come from the project's synthetic doorway
fixture in the Deferred raster viewport at revision `63044b0e`. The
[native replay](../tests/validation/bim_neural_compositing_windows_runtime_regression.py)
generates the IFC wall, glTF glass and a uniform radiance field with known
extinction. Run it from a Visual Studio developer shell with a Ninja Release
build, Vulkan validation layers, NumPy, Pillow and Python OpenCV with OpenEXR
support.

```powershell
python -B tests/validation/bim_neural_compositing_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/neural-compositing `
    --technique deferred-raster --case doorway
```

Open `deferred-raster/doorway/evidence.json` in the generated
`bim-neural-compositing-*` directory. For the middle camera,
`frames[1].doorwaySplitError` was 0.00028, the largest absolute linear RGB
channel error in a 3 × 3 patch where the glass cuts through the field.
Treating the whole field as foreground or background gave errors of 0.117
and 0.254 respectively. These checks use the linear EXRs. The viewport PNGs
show the corresponding display colors.

Omit `--technique` and `--case` to exercise both raster paths and the
outdoor glass and Gaussian foliage scene. The replay also checks the fixed
camera at twice the preview resolution, the saved exclusion box and the IFC
selection and measurement before and after the edit.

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
