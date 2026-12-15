# BIM clearance review

Open a BIM model with known length units. In **BIM → Hard Clashes and
Clearance**, choose Group A and Group B using element categories or saved
selection sets. Set **Analysis** to **Clearance**, enter the minimum gap in
millimetres, and run the check. The inspector lists the pairs below that
minimum. Select a result or choose **Go to gap** to frame the pair and draw a
line between the closest surface points. Framing switches from a selected glTF
camera to the viewport camera. Deactivate a render setup that uses an authored
camera before framing. The clash layer controls the viewport markers. Use
**Save BCF viewpoint** to export the two element references, the focused camera,
the witness line, and the measured and required clearance.

The minimum is expressed in physical units and is independent of the model's
display import scale. Missing unit calibration prevents a metric check. The
existing **Hard clash** analysis continues to report positive-volume
intersection independently.

## Distance and tolerance

The check uses the imported BIM triangle surfaces. Element bounds prune the
cross-group candidates. A triangle hierarchy then finds the closest points.
Overlapping element bounds can still contain widely separated surfaces. Each
distinct A/B pair is considered once, even when the groups overlap.

The clearance limit is met when the surface gap is at least the requested
minimum minus a numerical tolerance. This tolerance is the smaller of
**0.001 mm** and **0.1% of the minimum**. A gap exactly at the requested minimum
passes.

- **Gap** reports the distance between the surface witnesses.
- **Contact** includes coincident surfaces, an open surface crossing, and gaps
  within the numerical tolerance. These results have zero free clearance.
- **Penetration** reports zero free clearance for positive-volume intersection
  of verified closed solids. For containment, the witness line connects the
  nearest boundaries and can span a positive surface distance even though the
  free clearance is zero.

Missing or invalid surface geometry appears in the skipped results. A failed
pair or a work limit leaves the run incomplete and is reported in the panel.
Cancelling clears the pending results. Changing the model or its placement
invalidates the live results. To keep the measurement and review decision,
[save a named check](bim-coordination.md) before running it.

![A 75 mm gap recorded on a second pass of a saved 100 mm clearance check](images/coordination/service-gap.png)

In the example, the cyan segment connects the closest surface points.
The gap is 25 mm short of the requirement. The orange outline marks the
selected element. The review remains open for a decision.

## Verification

The CPU tests cover closest points for parallel, skew, and rotated triangles,
open contact, closed penetration, containment, exact thresholds, and pruning
when element bounds overlap but the surfaces are farther apart. The sparse
fixture reports candidate and narrow-phase counts and elapsed time.

The Vulkan regression opens a generated IFC in millimetres at display scale 2.
It checks a 75 mm gap, contact, containment, and a pair exactly at the 100 mm
limit. It verifies that the BCF witness coordinates are in metres and that the
input model stays byte-identical.

```powershell
$env:CONTAINER_RUN_GPU_BIM_CLEARANCE = '1'
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
ctest --test-dir out/build/windows-release -C Release `
  -R '^bim_(hard_clash_tests|clearance_triangle_tests|clearance_gpu_regression)$' --output-on-failure
```

In a render capture sequence, set `minimumClearanceMeters` on a `bimClash`
`start` event to request clearance mode. The telemetry contains element IDs,
source IDs, witnesses in renderer world coordinates, the relation and the
measured and required clearances in metres. It also reports pruning and
narrow-phase counters.
