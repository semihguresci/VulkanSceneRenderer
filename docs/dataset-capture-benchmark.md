# Vulkan dataset capture benchmark

This benchmark runs the calibrated sensor camera offscreen in the production
renderer. It uses two generated glTF fixtures owned by the project and
records scene-linear RGB, axial depth in metres, UINT instance and class IDs,
and REP-103 world normals. Both workloads use native-resolution deferred
raster with 1× MSAA. The baseline uses no ray queries, DDGI, TAA, denoising,
upscaling or sensor noise.

## Run and compare

Build `VulkanSceneRenderer` and run the benchmark with Python 3.10 or later.
The runner uses the Python standard library. `vulkaninfo` on `PATH` records
the available device inventory. The renderer reports the device it actually
used even when the inventory command is unavailable.

```powershell
cmake --build out/build/windows-release --config Release --target VulkanSceneRenderer
python -B tests/benchmarks/dataset_capture_benchmark.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --vendor nvidia --output out/dataset-benchmark-nvidia
```

The runner uses a fresh directory for each capture. It publishes
`results.json` with the exact render arguments, native stage reports,
fixture fingerprints, and analytic and repeat parity results. `summary.json`
contains the portable measurement summary. Keep the datasets alongside
`results.json` for comparisons. The defaults are two independent launches
per workload, four warm-up frames and 16 measured frames per launch.

Select the desired GPU through the system's Vulkan driver configuration.
For example, `VK_LOADER_DRIVERS_SELECT` can filter installed driver manifests
by filename. `--vendor amd` or `--vendor intel` verifies the actual device in
the native report. [Khronos Vulkan loader driver filtering](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderDriverInterface.md#driver-select-filtering)

To compare another machine, copy the first run's directory and pass its
`results.json` to `--reference` on the second run. Keep the fixture version
and frame counts the same. A parity failure returns a nonzero exit status
and retains the comparison in `results.json`.

```powershell
python -B tests/benchmarks/dataset_capture_benchmark.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --vendor amd --output out/dataset-benchmark-amd `
  --reference out/dataset-benchmark-nvidia/results.json
```

## Measurement and parity

End-to-end throughput is the number of exported frames divided by full
renderer process wall time. It includes startup, warm-up, rendering,
encoding, file publication, final drain and exit. It measures the native
multi-frame capture batch. Stage distributions use only frames after
warm-up. Each run records the nine channels and dataset bytes on disk,
including metadata.

GPU times come from timestamps in the calibrated graphics command buffer.
The scene time combines the interval before the depth/label pass and the
interval between the depth/label pass and the RGB capture. The `gpuCaptureMs`
span includes both readback intervals. The report gives CPU invalidate,
encoding and publication times separately. An unavailable GPU timestamp is
recorded as `null`.

Host memory uses the OS process high-water mark where available. Device
memory is the maximum sampled device-local Vulkan Memory Allocator (VMA)
allocation size at capture start, frame submissions and completion. It
represents allocator-managed resources at those instants. [VMA allocation statistics](https://gpuopen-librariesandsdks.github.io/VulkanMemoryAllocator/html/struct_vma_statistics.html)

Each fixture defines interior foreground and background pixels with expected
class IDs, instance IDs, depth, normals and color. The repeated-run and
optional cross-device comparisons check camera calibration and every
pixel. Class and instance IDs compare exactly as unsigned integers. Depth
has a 0.0003 m absolute tolerance. Scene-linear RGB and normal components
have a 0.003 absolute tolerance. These tolerances allow small floating-point
differences. The report identifies pixels and channels outside them for
investigation. ID differences are recorded separately.
