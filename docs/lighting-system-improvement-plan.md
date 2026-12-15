# Lighting validation record

Use [PBR implementation](pbr-implementation.md) for material and lighting
math, [area shadows](area-shadows.md) for emitter visibility,
[environment generation](environment-generation.md) for HDR and sky
lighting, and [display and image export](display-and-image-export.md)
for exposure and output. The [2025 plan](https://github.com/semihguresci/VulkanSceneRenderer/blob/d99bd97f81c03cbc93b7e59c8aa55b2d53f2061f/docs/lighting-system-improvement-plan.md)
retains the initial design, implementation history and references.

## Decisions and evidence

The work introduced a shared BRDF, changed G-buffer packing, added
directional shadow cascades and tiled light culling, and integrated
image-based lighting, ambient occlusion, GPU culling and bloom. Keep
the [coordinate conventions](coordinate-conventions.md) consistent across
shadow, raster and transparency passes. Preserve access to cascade views,
the tile heat map and the frozen culling camera when changing diagnostics.

The original G-buffer checkpoint recorded 82 passing tests. Later shadow,
tiled lighting and environment checkpoints reported 84. The culling review
recorded one or two draw calls per pass for the cases it examined. Current
draw routing depends on geometry, sidedness, transparency and technique.
See [Architecture](architecture.md#vulkan-14-rendering) for that scope.

## Outstanding comparisons from the original plan

These targets are hypotheses to measure. Publish the exact scene, revision,
device, driver, resolution, settings and [timing evidence](renderer-telemetry.md)
with any result.

| Check | Original target or observable result |
| --- | --- |
| Directional shadows | Measure the added shadow-pass cost against 2 ms with four 2048 × 2048 cascades. |
| Tiled visibility | Compare a scene with up to four lights against the per-light stencil reference. Inspect tile boundaries for missing lights. |
| Light throughput | Measure sustained frame rate at 1920 × 1080 against 60 FPS with at least 256 lights. |
| Combined culling and shading | Measure 64, 256, 1,024 and 4,096 lights against 0.5, 1.5, 4 and 10 ms respectively. |
| Environment lighting | Under one fixed HDR, compare reflections on metal and diffuse irradiance on rough dielectrics. |
| Ambient occlusion | Compare concavities and contact edges with occlusion enabled and disabled. Inspect silhouettes for halos. |

Use the [visual regression workflow](development-guide.md#compare-rendered-images)
for controlled captures and [reference calibration](reference-calibration.md)
for comparisons against converged radiance.
