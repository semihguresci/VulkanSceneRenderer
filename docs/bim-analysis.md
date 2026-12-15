# BIM analysis ownership and cancellation

The renderer runs hard clash and clearance checks, direct sun studies and IDS
validation through the CPU-only `VulkanSceneRenderer_bim_analysis` target.
[The job owner](../include/Container/utility/BimAnalysisJob.h) has one slot per
analysis. Hard clashes and clearance share a slot. Sun hours and IDS each have
their own. A request number increases within that slot for every accepted
start. The number and its captured source revision travel with the completion.

[Named coordination checks](bim-coordination.md) keep a separate comparison
history. Invalidating a viewport result removes the live marker. If this
interrupts a named run, earlier findings without a verified comparison are
marked **Not rechecked**.

## Publication rules

The owner thread prepares the inputs, starts the worker and polls for completion.
A geometry worker receives an owned snapshot of the elements or triangles.
IDS receives paths and an expected IFC fingerprint. Workers cannot access the
live model, UI or GPU resources through these inputs. The owner checks the
current source again before publishing either a result or an exception.

The source revision includes the installed geometry asset ID and the geometry,
metadata and transform revisions. An installation gets a fresh asset ID even
when a replacement model has identical counters. IDS also checks the active IFC
path and fingerprint and the selected IDS path. Staging the same IDS path again
explicitly invalidates outstanding work.

| Event | Clash, clearance and sun studies | IDS validation |
| --- | --- | --- |
| Start | Poll once to retire a ready request. Reject a second start if work remains. Clear the result and selection before preparing the snapshot. | Require an active native IFC, a staged IDS file, no pending model load and an idle slot. Clear the previous report and selection upon successful launch. |
| Cancel | Remove the result and selection immediately. The panel shows that work is stopping until it retires, then shows the cancellation message. | Show cancellation in progress while the worker stops, then display the cancellation message. |
| Replace or unload the model | Drop the result, selection and any pending publication, then return the study to idle. | Drop the report, selection and stale diagnostic. Changing or clearing the IDS file also does this. |
| Finish | A completed clearance check may carry skipped geometry, failed pairs or a work limit. A cancelled result has no rows or heatmap. | A completed report can pass, fail, describe invalid IDS or indicate an unsupported evaluation. |

Cancellation revokes publication even if the worker has finished. While a
cancelled request is still stopping, the slot rejects replacement work.
Ordinary frame polling never waits for a worker. Explicit capture waits drain
the slot. Shutdown requests cancellation and waits for retirement before
releasing the worker's remaining data.

## Verification

The CPU profile includes the three lifecycle suites. They use barriers to
exercise late results, stale exceptions, cancellation and shutdown. Run them
alongside the model preparation ownership tests after building the CPU profile.

```sh
ctest --test-dir out/build/cpu-release --output-on-failure --no-tests=error -R '^(bim_(analysis_job|geometry_analysis|ids_analysis)|async_model_preparation)_tests$'
```

For the desktop regressions, use a Release build with the Vulkan validation
layer and the Python dependencies described in [Build and test](build-and-test.md).
Run from the repository root in PowerShell.

```powershell
$env:CONTAINER_RUN_GPU_BIM_HARD_CLASH = '1'
$env:CONTAINER_RUN_GPU_BIM_CLEARANCE = '1'
$env:CONTAINER_RUN_GPU_BIM_SUN_HOURS = '1'
ctest --test-dir out/build/windows-release -C Release --output-on-failure --no-tests=error -R '^bim_(hard_clash|clearance|sun_hours)_gpu_regression$'
```

The `bimClash` and `bimSunHours` telemetry sections record the last started
`requestId`, its `sourceRevision` while active, and `stopping`. A published
result carries `admittedRequestId` and `admittedSourceRevision`. An ID of zero
means there is no corresponding request or publication. The regressions compare
the published identity with the original request and the live scene provider.
The Windows IDS editor replay also holds a computed report until cancellation,
runs a different IDS file and checks the admitted IFC and IDS fingerprints.
