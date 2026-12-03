# ReSTIR direct-light benchmark

The Vulkan inline ray-query renderer ran on an **NVIDIA GeForce RTX 2080
SUPER** (8 GiB, NVIDIA driver 610.88, PCI ID `10de:1e81`) with the
MSVC Release build at `2913806e4d19c44b322825bf71e2ab34075882b6`. Vulkan
synchronization validation was enabled. Each dynamic capture uses a 192 × 96
viewport, one sample per frame, one bounce and no denoiser.

The workshop has 80 point lights and the gallery has 107. Each capture has 20
frames per lighting state. An opaque screen moves at frame 21 and eight point
lights move at frame 41. The saved camera then cuts at frame 65 to verify
invalidation. The benchmark independently checks the rendered light positions
against static glTF fixtures.

## Image quality

The reference for each scene state is the mean of two independent 16,384-SPP
captures from the reference sampler. Their half-difference estimates the noise
in the mean. All metrics use unclamped scene-linear RGB. Within each state,
the benchmark compares the last whole-frame result that fits each shared
cumulative Lighting GPU-time budget. It records both the budget and the time
actually spent by each mode. Estimated reference noise was 2.2–3.9% of the
reference RMS across the six states. The initial 1,024-SPP pairs had 8.3–14.7%
estimated noise. The higher-sample references use fresh seeds and the same
measured dynamic captures and time budgets.

At the largest shared budget in each state, the normalized RMS errors were
as follows. Each value divides the RGB error by that state's reference RMS.

| Scene and state | GPU budget (ms) | Reference | Candidates | Temporal | Spatiotemporal |
| --- | ---: | ---: | ---: | ---: | ---: |
| Workshop, initial | 5.384 | 1.009 | 0.435 | 0.595 | 0.339 |
| Workshop, screen moved | 5.326 | 1.008 | 0.401 | 0.394 | 0.250 |
| Workshop, lights moved | 5.342 | 0.860 | 0.393 | 0.643 | 0.332 |
| Gallery, initial | 5.426 | 1.583 | 0.668 | 1.052 | 0.541 |
| Gallery, screen moved | 5.844 | 1.509 | 0.692 | 0.851 | 0.496 |
| Gallery, lights moved | 5.431 | 1.520 | 1.092 | 0.935 | 0.541 |

Spatiotemporal reuse had the lowest error at all 18 measured budgets. At the
largest budgets it lowered error by 61–75% relative to the reference sampler.
The initial states are counterexamples for temporal reuse alone. At the same
budget its RMS error exceeded fresh candidates by 37% in the workshop and 58%
in the gallery. The workshop light move also favoured fresh candidates over
temporal reuse by 0.250 normalized RMS.

Flicker is the RMS difference between successive accumulated frames over a
stable region that excludes the screen at both positions. Normalized initial
flicker fell from 0.947 to 0.109 in the workshop and from 1.652 to 0.182 in the
gallery with spatiotemporal reuse.

Recovery tracks RMS error over the independently projected, newly uncovered
region. On those pixels the reference and spatiotemporal errors on the first
and twentieth frames after the screen moved were respectively 3.743 → 0.804
and 0.536 → 0.190 in the workshop, and 2.859 → 1.004 and 0.864 → 0.278 in the
gallery. Errors are normalized by the region's reference RMS. No mode met the
15% threshold for two consecutive frames in either 20-frame window.

Both history modes kept compatible reservoirs at frame 21 and reset them at
frames 41 and 65. On frame 21, spatiotemporal reuse rejected 2,900 temporal
matches in the workshop and 3,009 in the gallery, while accepting 15,532 and
15,423. Each selected light gets a fresh visibility test against the current
screen position.

## GPU time and memory

The ranges below cover all three lighting states. Each percentile is computed
from 20 retired `Lighting` GPU timestamps. The pass includes preparation and
shading for the modes that reuse history. Full graphics times and frame-level
timestamps are in `results.json`.

| Scene | Mode | Lighting p50 (ms) | Lighting p95 (ms) |
| --- | --- | ---: | ---: |
| Workshop | Reference | 0.278–0.281 | 0.281–0.295 |
| Workshop | Candidates | 0.373–0.378 | 0.381–1.030 |
| Workshop | Temporal | 0.451–0.456 | 0.480–1.071 |
| Workshop | Spatiotemporal | 0.534–0.561 | 0.566–1.248 |
| Gallery | Reference | 0.283–0.284 | 0.290–0.309 |
| Gallery | Candidates | 0.379–0.383 | 0.386–0.431 |
| Gallery | Temporal | 0.457–0.460 | 0.476–0.923 |
| Gallery | Spatiotemporal | 0.541–0.551 | 0.604–0.670 |

The reference path allocated 1,180,944 bytes at this extent. Candidates added
528 bytes and had no reservoir history. Each history mode added 1,769,952 bytes,
including 1,769,472 bytes for the two 48-byte records per pixel. The
spatiotemporal pass reads the current temporal records in place.

The reference sampler remains the default. Spatiotemporal reuse gave the best
quality at matched GPU budgets in these interiors. Its median Lighting time
was about 1.9× higher per frame, and the history costs 96 bytes per render
pixel. The measured benefit covers a one-bounce, point-lit workload. Use
`--path-restir spatiotemporal` to opt in on a compatible scene.

## Verify the replay

Use a Release renderer with inline ray queries, the Vulkan validation layer,
and Python with NumPy and OpenCV. Pass a new output directory. Set
`VK_LAYER_PATH` or pass `--validation-layer` if the loader cannot find the
Khronos validation layer. The script generates both scenes, records the native
commands and captures, and writes the timings and quality metrics to
`results.json`.

```powershell
python -B tests/validation/reference_restir_benchmark.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --output build/restir-benchmark --reference-samples 16384 `
  --reference-seeds 155921 196613
```
