# Ray-traced Gaussian comparison for relightable sites

The optional comparison runs NVIDIA Vulkan Gaussian Splatting’s 3DGRT path on
the captures used by the native relighting replay. It loads a project-local
Gaussian PLY, an aligned proposal GLB, and the same Radiance HDR environment as
the native run. It uses the actual uploaded sun direction, color and intensity
from the native receipt. The replay holds the camera pose, perspective lens,
image size and exposure fixed for each view. [NVIDIA 3DGRT guide](https://nvpro-samples.github.io/vk_gaussian_splatting/deep-dives/ray_tracing_3d_gaussians/)

The vendor input `proxy-colors.ply` encodes proxy albedo as sRGB in the
degree-zero coefficients. The vendor renderer decodes those colors for PBR
shading and derives normals from particle geometry. The sample applies one
dielectric roughness value to each capture. In the native `relightable.ply`,
albedo is a separate linear attribute and the coefficients retain the
capture's original lighting. The vendor baked comparison reads `baked.ply`
with source-lit coefficients and an emissive material. The capture cases
retain their native registration, PBR geometry reference and BIM proposal for
independent inspection. [NVIDIA lighting guide](https://nvpro-samples.github.io/vk_gaussian_splatting/deep-dives/lighting_and_shadows/)

The two engines share the irradiance inputs and use their own lighting models.
3DGRT traces visibility and lets the proposal's secondary rays sample nearby
Gaussians, including emissive baked radiance. Deferred rendering evaluates the
native material attributes with shadow maps and image-based lighting. Proposal
brightness, shadow strength and indirect light can differ across these paths.

## Run the comparison

Install NumPy and Pillow. Extract the [official Windows 2026.2.12 archive](https://github.com/nvpro-samples/vk_gaussian_splatting/releases/tag/2026.2.12)
and retain the accompanying runtime files. The archive SHA-256 is
`8f2c145bd26879ef3c8648e63d5cd57166aff88a83d936dfaab9ecb46eccac8c`.
The wrapper verifies the executable from this archive. The renderer is
available under Apache-2.0 and uses vendor-supplied runtime components. The
comparison consumes local scan assets and their existing permissions.
[NVIDIA source license](https://github.com/nvpro-samples/vk_gaussian_splatting/blob/main/LICENSE)

Run the native replay first. Use its case recipe and `receipt.json` as input.
The recipe's `assets.proposalMesh`, `assets.vendorIntrinsicSplats`, and
`assets.vendorBakedSplats` paths resolve relative to the recipe file. Keep
the Graphdeco PLY and GLB in the same metric project frame. The pinned sample's
PLY importer converts RDF to RUB. The generated project applies the inverse
180° X rotation to the Gaussian instance to restore the project's original
coordinates. The tool verifies the recipe and shared Radiance HDR against the
fingerprints in the native receipt. [Pinned PLY loader](https://github.com/nvpro-samples/vk_gaussian_splatting/blob/2026.2.12/src/ply_loader_async.cpp)
Use the same centers, rotations, scales and opacity in the proxy and baked
variants so the two renders differ in how they handle color and illumination.

```powershell
python tools/compare_raytraced_site_capture.py fixtures/belval/case.json `
    --native-receipt results/native/belval/receipt.json `
    --vkgs C:/vkgs/vk_gaussian_splatting.exe `
    --output results/belval-3dgrt
```

The output includes the generated VKGS projects, benchmark scripts, float32
pre-tonemap RGB images, exposure-matched sRGB previews, and a receipt of inputs,
Vulkan timer windows, and vendor-reported allocations. Each light condition
renders the full camera path and returns to the first camera to measure
repeatability. The memory fields record reported allocations by vendor category.
Before collecting timing or image comparisons, the wrapper renders a primary-ray
Gaussian ID pass using the proxy-color PLY, the same camera path and the same
proposal. It requires Gaussian hits in at least 1% of each view and measures
their coverage at the same witness pixels used in the native replay. Coverage
images encode particle IDs and are saved alongside the previews.
The comparison supports one fixed vertical field of view and perspective
projection per case. Vendor previews apply exposure, clipping and sRGB
encoding. The native viewport PNG follows the case tone map, which can be
ACES. The numerical comparisons use the vendor RAW and native EXR values
before tone mapping. Preserve the original capture lighting when interpreting
the source photographs.

The Windows headless path ran on an RTX 2080 SUPER with 8 GiB VRAM and driver
610.88. It uses icosahedron particle bounds and evaluates opacity with a 3D
ellipsoidal kernel. The native raster pass evaluates opacity on projected
ellipses, so the two paths can produce different silhouettes and coverage.
The 3DGRT path uses the standard Vulkan ray-tracing pipeline and
acceleration-structure extensions with a Vulkan 1.4 runtime.
[NVIDIA raster and ray-traced alpha models](https://nvpro-samples.github.io/vk_gaussian_splatting/deep-dives/billboard_ray_tracing/)
The native Deferred path also supports hardware with raster rendering alone.
[NVIDIA runtime requirements](https://nvpro-samples.github.io/vk_gaussian_splatting/getting-started/)

## Replay results on RTX 2080 SUPER

Each case used two light conditions, three poses, 24 vendor frames per pose and
a 16-sample native path-traced mesh reference. The reference mesh and the
relightable capture use the same proxy palette. Mean absolute error is measured
in scene-linear RGB and averaged over the six full-frame comparisons.

| Case | Native Deferred relightable MAE | Native Deferred baked MAE | 3DGRT proxy MAE | 3DGRT baked MAE |
| --- | --- | --- | --- | --- |
| Belval entrance terrain | 0.01084 | 0.08690 | 0.01444 | 0.08793 |
| ETH3D Pipes | 0.01058 | 0.20560 | 0.01114 | 0.21038 |

| Case | Preview size | Gaussian primary hit pixels | 3DGRT proxy frame timing | 3DGRT baked frame timing | Reported device allocations |
| --- | --- | --- | --- | --- | --- |
| Belval entrance terrain | 640 × 360 | 68.2–75.9% | 7.75–7.81 ms | 1.91–1.93 ms | 5.67 MiB |
| ETH3D Pipes | 640 × 426 | 52.8–63.9% | 15.32–15.49 ms | 2.36–2.41 ms | 5.86 MiB |

The timing ranges span the average vendor GPU frame measurements from the two
light conditions. Allocations sum the categories reported by the vendor.
Returning to the first camera after the other two produced linear MAE of
0.00608–0.00764 in Belval and 0.00433–0.00449 in Pipes for the 3DGRT proxy.
This measures repeatability of a settled capture after a camera change.
At the center pose in Belval, the west ground was 77% as bright as the open
ground in the morning with 3DGRT proxy materials and 96% with the baked scan.
In Pipes, the relit west-floor witness was 35% as bright as the open floor
in the morning and 99% as bright in the afternoon. The baked floor ratio was
225% in both conditions. Stochastic noise is visible on the proposal and at
capture boundaries. The native Deferred transparency budget overflowed in the
three relightable afternoon Pipes previews. The path-traced mesh reference
provides a consistent comparison for those rows. This benchmark measures
consistency with a proxy-lit mesh using supplied geometry and materials from
these two cases.

## Research context

| Method | Inputs and execution scope |
| --- | --- |
| NVIDIA 3DGRT | The tested candidate traces explicit Gaussian particles and the GLB proposal. Supplied materials, the shared HDR, and a separately registered sun let the replay compare lighting changes without an inverse-rendering training step. [Primary paper and project](https://gaussiantracer.github.io/) |
| TRON | Reconstructs per-particle materials with diffusion priors and conditions a single-step video model on ray-traced shading and irradiance. NVIDIA reports Gaussian comparisons on an L40 and model training on eight A100 GPUs per phase. The project page lists code as forthcoming. [NVIDIA project](https://research.nvidia.com/labs/sil/projects/tron/) · [Paper and hardware setup](https://arxiv.org/html/2606.11314v1) |
| Discretized SDF | Trains per-particle geometry and material properties from calibrated imagery, with a sampled SDF to improve surface consistency. The published code and checkpoints are CC BY-NC 4.0. [Paper](https://openaccess.thecvf.com/content/ICCV2025/html/Zhu_Gaussian_Splatting_with_Discretized_SDF_for_Relightable_Assets_ICCV_2025_paper.html) · [Code license](https://github.com/NK-CS-ZZL/DiscretizedSDF/blob/main/LICENSE) · [Checkpoints](https://huggingface.co/lalala125/DiscreteSDF) |
| GS-IR | Uses multiple training and baking stages for normals, visibility, materials and illumination. The top-level implementation is MIT and needs separate CUDA extensions with their own terms. [Paper](https://openaccess.thecvf.com/content/CVPR2024/html/Liang_GS-IR_3D_Gaussian_Splatting_for_Inverse_Rendering_CVPR_2024_paper.html) · [Training recipe](https://github.com/lzhnb/GS-IR) |
| Relightable 3D Gaussians | The reported setup trains with geometric priors and CUDA BVH tracing on an RTX 3090 with 24 GB. The repository applies the Gaussian-Splatting research license. [Author instructions](https://github.com/NJU-3DV/Relightable3DGaussian) · [License](https://github.com/NJU-3DV/Relightable3DGaussian/blob/main/LICENSE.md) |
