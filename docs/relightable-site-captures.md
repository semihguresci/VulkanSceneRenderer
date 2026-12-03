# Relightable site captures

Use a registered material PLY to preview how scan geometry responds to a common
sun and HDR environment with proposed IFC or glTF geometry. The prototype
supports Forward and Deferred. Ordinary Graphdeco PLY and SPZ retain their
captured lighting. Keep a mesh proxy from the same reconstruction for the
native reference path tracer.

In **IFC Sources → Site frame → Layer references → Neural site captures**,
register the material PLY with the existing Gaussian capture manifest. The
layer shows **Relightable Gaussian splats**. Save the IFC workspace with the
PLY and the rest of the site package. Keep the same surveyed placement when
opening the paired PBR mesh proxy. The workspace keeps IFC selection and
measurement on their authored geometry. [Capture registration workflow](neural-site-captures.md)

## Material PLY version 1

Start with a Graphdeco PLY. Add the exact line `comment VSR_relightable_1`
and the following vertex properties. Baked spherical harmonics can remain in
the source package for comparison. An ordinary copy with the marker removed
renders the baked payload.

| Vertex properties | Meaning |
| --- | --- |
| `nx`, `ny`, `nz` | Source-space surface normal from a geometry proxy. The reader normalizes each nonzero vector. |
| `albedo_0`, `albedo_1`, `albedo_2` | Linear Rec.709 base reflectance, in the range [0, 1]. |
| `roughness` | Perceptual roughness in the range [0, 1]. |
| `metallic` | Metallic weight in the range [0, 1]. |

Provide a complete set for every splat. The mesh and PLY should use the same
axes, scale and material assignments. In the examples, reflectance and
roughness are assigned model values. The laser or aerial inputs provide the
geometry. Original photographs and orthophotos show the lighting at capture
time. Save the paired PBR surface as glTF for mesh-based rendering, and keep
the material PLY in the IFC workspace to preserve its relighting data.

## Lighting and render paths

The raster shader uses the renderer's directional light, cascaded mesh shadows,
diffuse irradiance cubemap and prefiltered specular cubemap. These inputs match
the authored mesh pass. A splat receives lighting at its projected billboard
depth. The raster approximation is suitable for testing how the proposal casts
shadows onto a capture and how the capture responds to the HDR environment.

| Path | Capture representation and visibility |
| --- | --- |
| Forward or Deferred raster | Relightable PLY with directional shadows from opaque meshes and image-based diffuse and specular lighting. Uses the existing Vulkan Gaussian path without ray-query acceleration. |
| Reference Path Tracing | Paired PBR mesh proxy and authored BIM. The mesh casts and receives shadows, contributes to reflections and supports light transport through the existing reference renderer. |
| Optional ray-traced Gaussian comparison | Runs the external pinned NVIDIA Gaussian sample and its own material and visibility model. It uses standard Vulkan ray-tracing pipelines with icosahedral particle bounds. [Comparison runner](raytraced-gaussian-comparison.md) |

Splat billboards approximate surface depth and normal variation within a
footprint. Native raster splats receive mesh shadows. For coupled shadows and
indirect light, render the PBR proxy with the reference path tracer. Prefer the
original baked capture for views that need to reproduce its recorded lighting.

Fit the camera clip range to the site shown in the render. Cascaded shadow
map texel size and receiver bias depend on this range. The Belval recipe uses
0.1–250 m and the ETH3D Pipes recipe uses 0.1–30 m. The replay keeps the range
fixed across renderers at each camera position.

The external comparison is a separate process. NVIDIA TRON describes a
research architecture for reconstructing relightable dynamic scenes. The
Discretized SDF method optimizes a per-scene surface representation for
relighting. The prototype uses authored material proxies so it can operate
without an inverse-rendering training run. [NVIDIA TRON](https://research.nvidia.com/labs/sil/projects/tron/) ·
[Discretized SDF paper](https://openaccess.thecvf.com/content/ICCV2025/papers/Zhu_Gaussian_Splatting_with_Discretized_SDF_for_Relightable_Assets_ICCV_2025_paper.pdf) ·
[NVIDIA Vulkan Gaussian sample](https://github.com/nvpro-samples/vk_gaussian_splatting)

## Replay and export

Generate the two case packages from local source data with the
[example preparation tool](../tools/prepare_relightable_site_examples.py).
The outdoor case uses measured LiDAR terrain and aerial imagery from Belval.
The indoor case uses an ETH3D Pipes laser-derived surface and a local benchmark
sun station. The capture's actual geographic location and time of day are
unspecified. The package records its survey frame assumptions, texture or
material provenance, original photo fingerprints and redistribution terms.

Run the [native replay](../tests/validation/bim_relightable_site_windows_runtime_regression.py)
from a Visual Studio Developer Shell with a Ninja Release build and the Vulkan
validation layer on `VK_LAYER_PATH`. Use NumPy, Pillow and OpenCV for image
encoding and analysis.

```powershell
python tests/validation/bim_relightable_site_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/relighting-evidence `
  --case fixtures/belval/case.json --case fixtures/pipes/case.json `
  --save-workspaces
```

The `case.json` recipe specifies the survey frame, camera positions and
vertical field of view, near and far clips in metres, local dates and times,
UTC offsets and manual exposure.
Its `export` settings specify the render size, tone mapper, path-tracing sample
count and bounce budget, and random seed. Use `export.pose` to select the still
camera. The replay otherwise uses the proposal inspection pose when present.
`--save-workspaces` writes a portable `relightable.vsrfederation` beside each
case. Keep the referenced files together. For the reference path tracer, the
replay pairs the same IFC proposal with the case's PBR mesh in project metres.

The native atmosphere calculates the solar direction and the attenuated beam
for each site and time. The replay transforms the incoming direction from east,
up and north to project XYZ, including the project heading. Sun color and
irradiance come from the native calibration. All comparison paths then use
that explicit solar beam and the same disk-free, linear-sRGB Radiance HDR dome.
The receipt fingerprints the HDR file. Pass `--cached-solar-dir` with a
previous evidence root to reuse its validated per-case `solar.json` files.
Use `--preview-only` to run the camera route without writing the larger stills.
Use `--still-only --export-light morning --still-samples 64` with the cached
evidence root to export one light condition, at a higher sample budget, and
check the camera projection against the previous preview.

Large splat footprints can reach the Gaussian transparency pool limit. The
replay reports dropped fragments for these captures. For a smaller raster
still, set `--raster-still-size WIDTH HEIGHT` at the case's aspect ratio and
use `--require-clean-raster-stills` to check the pool limit. Use
`--still-only --mode reference` for a high-resolution PBR mesh export on a
ray-query device. The reference mesh keeps the calibrated camera and IFC
proposal and renders without the Gaussian transparency pool.

The receipt includes raw linear EXRs, display PNGs, camera projections, actual
lighting, contact-shadow witnesses, and frame-time percentiles and sampled
device-local allocations. The frame-time samples include editor settling and
idle frames, including frames after the reference path reaches its sample
limit. Pose readiness records wall time from the pose request until the
renderer responds with the requested accumulation. The replay verifies that
an export has the preview's camera projection and illumination. Compare the
indoor source photographs with the baked capture under its original colors.
Those photographs depict the acquisition lighting. The source comparison uses
an approximate camera roll. The synthetic time-of-day renders use the paired
PBR reference to compare relighting. [External comparison and runtime requirements](raytraced-gaussian-comparison.md)

Along the matched camera path, the change in the Deferred-to-reference error
between successive views was 0.0097–0.0138 linear RGB RMSE at Belval and
0.0165–0.0268 at Pipes for relightable scans. The baked controls measured
0.1133–0.1444 and 0.2130–0.2395 respectively. This includes changes in visible
surfaces between poses. The upper Pipes relightable values come from the
afternoon previews that exceeded the transparency budget.

## Verify the contact shadows

Use a far clip that encloses the measured geometry around the camera path.
The directional shadow atlas covers a larger world-space area with a wider
clip, which reduces its precision for small contact shadows. In the native
Belval afternoon test, hiding the proposal at the same camera and light kept
the open ground test patch at 0.11195 linear luminance. The proposal darkened
that patch by 7.6% with a 6,000 m far clip and by 20.6% with a 250 m far clip.
In the indoor morning case, a 30 m far clip gave 56.8% darkening at the same
floor witness. The 6,000 m clip showed no measurable darkening there.

The contact probe toggles proposal visibility at a fixed camera and reports
the resulting luminance ratio, shadow-pass status and cascade texel sizes.
For example, use the Belval afternoon light from a previous replay.

```powershell
python tests/validation/bim_relightable_site_windows_runtime_regression.py `
  --build-dir build/release --output-dir build/contact-evidence `
  --case fixtures/belval/case.json --cached-solar-dir build/native-run `
  --raster deferred-raster --export-light afternoon `
  --contact-probe-wide-metres 6000 --contact-probe-far-metres 250
```

The PBR proxy produces a sharper direct shadow along the measured test
patches. Splat footprint overlap, billboard depth, and the raster shadow
filter limit how sharply the Gaussian result can reproduce tight contacts.
