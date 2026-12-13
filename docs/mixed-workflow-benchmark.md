# Mixed workflow benchmark

Use the [driver](../tests/benchmarks/mixed_workflow_benchmark.py) on the same
Windows host with an intact [candidate qualification](candidate-qualification.md)
directory. This measures a particular Release ZIP. A successful measurement
means the operations completed and produced evidence. Only a separate comparison
assesses performance. The normal product CTests run synthetic controls only.

## Reproduce

Run from the repository root with the same Python environment as qualification
(including NumPy and Pillow), assertions enabled, and no competing GPU workload.
Keep the application, drive, power settings and display configuration consistent.
The profile starts new processes with validation off and implicit Vulkan layers
disabled. It retains OS and driver caches. Use new output paths for every attempt.

```powershell
$tool = 'tests/benchmarks/mixed_workflow_benchmark.py'
$index = 'build/i991/q1/index.json'
foreach ($i in 1..4) {
    python -B $tool measure --qualification $index --output build/i992/run$i
    if ($LASTEXITCODE) { throw "Measurement $i failed" }
}
python -B $tool calibrate --initial --reason "Initial qualification on the local workstation" `
  --run build/i992/run1/run.json --run build/i992/run2/run.json `
  --run build/i992/run3/run.json --output build/i992/baseline.json
python -B $tool compare --baseline build/i992/baseline.json `
  --run build/i992/run4/run.json --output build/i992/comparison.json
```

The driver verifies the package payload, configured shader hashes, product
manifest, all three journey receipts and their fixtures before and after timing.
Keep each run directory with the original qualification. `run.json` identifies
the product, host, adapter UUID, driver, compiler, options, Python and benchmark
code. It records distributions, unavailable counters and paths and SHA-256
digests for each slice's `samples.json`. These files contain the inputs, raw
observations, metric series and terminal checkpoints. Native logs, telemetry,
timing reports, checkpoints, images and parity checks live beside them.
A failed attempt keeps its directory for diagnosis.

## Operations and boundaries

Each slice discards one complete warm-up cycle before six measured cycles.
Increase `--cycles` equally on every run for longer investigations. The counts
below describe the default.

* **Editor.** One hidden process imports the [plan fixture](../tests/validation/candidate_rendering.py)
  with the asset cache disabled. Initial scene time includes decode and upload.
  First submission also reflects initialization. Neither is an isolated driver
  compilation timer. Each 84-frame cycle loads a second wall height, projects the
  plan, switches Deferred to Forward, restores source elevations, resizes
  320×240 to 400×240 and back, restores Deferred, reloads the original and
  turns the plan off. The fixed camera and ten checkpoints per cycle are in
  the [sequence](../tests/benchmarks/mixed_rendering.py). Reload service time
  is the longest owner-thread tick per request. Whole intervals include async
  loading, frame submission, fence wait, PNG readback, encoding and output.
  Interval and cycle wall times use successive telemetry file timestamps.
  The screenshot phase combines wait through write. The final idle interval
  contributes eleven uncaptured frame times per cycle, with GPU timestamps
  matched by frame index. Cycle throughput includes checkpoints.
* **Retirement.** At every checkpoint all submitted loads and uploads must be
  published, with no pending model, texture, asset, analysis or environment
  jobs. At both final checkpoints the VMA totals, live Vulkan object counts
  and logical asset bytes must equal the warmed retained state. A mismatch
  fails measurement. Windows working set and private bytes are sampled every
  5 ms, using the last reading before each idle receipt. Compare the first,
  last and peak as well as the monotone-growth flags. A process working set
  includes caches and allocator pages. A peak alone cannot establish a leak.
* **Capture.** [Cancel and resume](../tests/benchmarks/mixed_capture.py)
  the two-sample packaged 128×96 recipe in fresh processes. Wall times include
  CLI startup, worker, publication, exit and receipt checks. Separate inspections
  verify the partial checkpoint, no rewrite of the first frame, complete
  publication, zero pending samples, no current job and no staged writes.
  Independently run the [small sensor workload](dataset-capture-benchmark.md).
  Its throughput uses all 20 frames including startup and drain. Per-frame
  distributions exclude four warm-up frames per process, leaving 96 samples
  each for scene rendering, RGB and depth/label readbacks, encoding and output.
  Verify parity, published sizes, final fence wait and 22 allocation readings.
  Memory here covers the sensor process. CLI worker memory and queue depth
  are unavailable. VMA reports allocation sizes before teardown, without
  physical GPU residency.
* **Optional media.** A decoder-enabled package also requires
  `--media-build <matching Release build> --video-fixtures <generated clips>`
  from the [media profile](build-and-test.md). The [driver](../tests/benchmarks/mixed_media.py)
  verifies the test report, build revision, DLLs and fixtures. Each fresh
  software decoder test process must finish all four cases and exit. GoogleTest
  times include checks and teardown for decode/drain, seek, bad input plus
  pre-cancellation and backward stepping. Process time includes startup, XML,
  exit and memory polling. There is no isolated stop timer, mid-flight cancellation
  measurement, retained decoder count or GPU decode qualification. A disabled
  decoder appears as unmeasured.

## Reading a comparison

Calibration takes at least three independent runs of one product and profile.
For each metric, compare run medians and, from 20 samples, nearest-rank p95.
Below 20, p95 equals the maximum and is descriptive only. Memory and counts
use maxima. Each limit starts at the median across runs. Its warning margin
is twice the largest observed absolute deviation, with a 10% floor for elapsed
time and throughput and 2% for process memory. This allows for desktop
scheduling, clock and page variation on these short workloads. Stable Vulkan
allocations and object counts have no added margin. Failure uses twice the
warning margin. Throughput falls on regression, other metrics rise.
These are screening thresholds for this profile, with no cross-device target.

Inspect `deltas` for actual and reference values, signed changes, percentages
and both limits. Only `passed` exits zero. Review a `warning` on an idle
machine. Investigate `failed` against the stored native evidence. Check
`incompatible` fields for profile differences, `missing` for absent inputs
and `invalid` for incomplete or inconsistent evidence. A calibration run
cannot serve as its own comparison. To test a different qualified binary or
shader set, supply `--build-change "reason"`. This never relaxes the host,
driver, compiler, options, workload, fixture, counter or sample-count checks.

For deliberate changes, keep the old baseline, its run folders and qualification
evidence. Repeat calibration with new runs, replacing `--initial` with
`--previous <old baseline.json>`, a specific `--reason` and a new output file.
The new record links the prior digest and subject, each source run and each
qualification. Direct limit edits fail verification. Run
`python -B tests/benchmarks/mixed_workflow_tests.py` for CPU controls.

## Recorded Windows result

On 13 December 2026 the [local candidate from #1030](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030)
at `8a411e5fc9fc60dc4572e6dfefcece01350db680` completed four runs on
Windows 11, Ryzen 9 3900X and RTX 2080 SUPER, Vulkan driver value 2559967232,
MSVC 19.51 Release. Decoding was disabled. The [measured summary](../tests/benchmarks/results/mixed-workflow-windows-nvidia.json)
contains calibration samples, thresholds and comparison values for all 39
checks. The fourth run passed with no warnings. For example, the cycle median
varied by at most 2.40 ms from the 535.28 ms center. File output p95 varied
by 3.89 ms around 19.18 ms, so the observed spread determined that limit.

| Metric | Calibration center | Independent run | Warn | Fail |
| --- | ---: | ---: | ---: | ---: |
| Editor cycle median, ms | 535.28 | 536.31 | 588.80 | 642.33 |
| Warm graphics p95, ms | 0.436 | 0.438 | 0.480 | 0.523 |
| Sensor throughput, frames/s | 12.49 | 12.49 | 11.24 | 10.00 |
| File write p95, ms | 19.18 | 17.42 | 26.97 | 34.75 |
| Editor peak working set, MiB | 330.40 | 330.09 | 337.01 | 343.61 |

All 24 measured cycles returned to 211 VMA allocations, 121 pipelines,
1,423,521,232 device-local allocation bytes and 3,600 logical asset bytes.
Private memory on the fourth run increased by 933,888 bytes through cycle
three and then stayed flat. The monotone flag includes plateaus. All 24
resumed batches drained with no staged writes. These short runs establish a
comparison point for these fixtures only.

The checked-in summary omits machine identifiers and local paths. The shader
list digest hashes the UTF-8 JSON object with sorted keys and compact separators.
Use your own complete local baseline and retain the original raw data for
comparison. Other adapters, decoder-enabled candidates and long sessions
require separate measurements.
