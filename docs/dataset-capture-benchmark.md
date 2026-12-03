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

## Measured Windows run

The Release build at `96e5f2b0` ran on Windows 11 with an AMD Ryzen 9 3900X
and an NVIDIA GeForce RTX 2080 SUPER using driver 610.88. Each workload
ran twice and exported 20 frames per launch. The local Vulkan inventory
enumerated the NVIDIA device. AMD and Intel GPU results are untested.
[Machine-readable Windows results](../tests/benchmarks/results/dataset-capture-windows-nvidia.json)

| Workload | Image size | Labelled instances | Median dataset size | Median end-to-end rate |
| --- | ---: | ---: | ---: | ---: |
| Small | 320 × 240 | 3 | 52.86 MiB | 7.24 frames/s |
| Multi-instance | 640 × 480 | 768 | 211.22 MiB | 6.52 frames/s |

| Workload | Median GPU scene | Median GPU readback | Median CPU encode | Median publication |
| --- | ---: | ---: | ---: | ---: |
| Small | 0.46 ms | 10.61 ms | 8.91 ms | 16.20 ms |
| Multi-instance | 0.82 ms | 35.68 ms | 37.51 ms | 58.40 ms |

Peak process working sets were 461.63 MiB and 212.67 MiB. Sampled peaks for
device-local VMA allocations were 1.31 GiB and 1.40 GiB. Comparing the complete
repeated captures covered 7,680,000 pixels. Both workloads had zero class or
instance ID differences, zero calibration differences and zero numeric deltas
in the seven floating-point channels.
