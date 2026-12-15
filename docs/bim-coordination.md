# Track clash findings across IFC revisions

A named check remembers which products and settings to compare. Use it when
the same coordination question comes back after a model update. The viewport
only frames current geometry. Older observations stay available for review.

![The service gap on run 2. A cyan line spans the 75 mm gap. The panel shows a 100 mm minimum, one persistent finding and an In review disposition.](images/coordination/service-gap.png)

The two test solids are **25 mm too close**. The second run measured the same
75 mm gap. **Persistent** describes the measurement. **In review** records a
person's decision. Either can change independently.

## Save and rerun a check

1. Load a model with calibrated length units or place the disciplines in
   [IFC Sources](ifc-import.md#review-several-ifc-disciplines-together).
   In **BIM → Hard Clashes and Clearance**, choose a category or a saved
   selection set for each side. Category rules keep the source keys and
   match products again on each run. A selection set freezes its current members.
2. Choose **Hard clash** for positive-volume intersection of closed solids.
   For a surface separation rule choose **Clearance** and enter the minimum in
   millimetres. See [the numerical tolerance and contact rules](bim-clearance.md).
3. Enter a name, choose **Save named check**, then **Run saved check**.
   Reopen the panel from **View → Coordination checks**. **Manage** can
   rename the check, copy just its definition under a new ID, or delete it
   after confirmation. Create another check to change the groups or threshold.
4. Inspect **Coverage** before acting. **Scope and revisions** shows the
   saved scope, content hashes and placement revisions. Counts of tested
   pairs cover narrow-phase comparisons. Separated bounds also rule out
   clashes without a mesh intersection. Expand **Coverage details** for
   missing sources, ambiguous identifiers and unsupported geometry.
5. Filter by detection and review state. Select a row to compare its earlier
   and current values. Scroll the table horizontally in a narrow dock.
   **Frame pair** locates the products and shows the witness for a gap.
   Choose a disposition, enter a note and choose **Save review**.
6. Save the review project or the IFC workspace. After reopening, reload any
   changed discipline and run the saved check again. A restored report
   describes the last run. Fresh results are required for framing, reviewing
   and publishing a new viewpoint.

## Interpret the comparison

Each finding belongs to one check and an unordered pair of source keys and
IFC GlobalIds. Swapping the two sides, changing STEP numbers and reordering
meshes preserve identity. Duplicate GlobalIds in separate disciplines remain
distinct. Ambiguous identities within one source prevent a match.

| Detection | What changed | What to check |
| --- | --- | --- |
| New | The pair violates the rule for the first time or after an earlier resolution. | Inspect the current value and placement. |
| Persistent | The violation remains after a comparable rerun. | Compare the witnesses. The changed-evidence filter flags prior reviews that need another look. |
| Resolved | A comparable check successfully excluded this previously failing pair. | Confirm the expected model revision was loaded. |
| Not rechecked | The run could not establish that the pair passed. | Restore a missing or hidden source, fix the geometry or repeat an interrupted run. |

A partial run can contain reliable results for other pairs. Cancellation,
failure and work limits prevent inferring a resolution from missing hits.
The last complete run and the evidence attached to each review survive these
attempts. [Analysis ownership and cancellation](bim-analysis.md)

## Share evidence

**Export run report** writes a new JSON file with the definition, revisions,
coverage, findings and review history. Choose a new filename for each export.
The report records overlap in cubic metres and distances in metres.

For a selected live finding, open **Linked BCF archive**. Choose a destination
or an existing BCF 3.0 archive, then create or update the linked topic. Save
the project again to retain the link. The topic contains both source-qualified
components. A repeated export of identical evidence leaves the archive intact.
Changed evidence can add a viewpoint and comment under the same topic ID.
Existing attachments remain. Resolve conflicting returned edits through the
BCF archive merge workflow.

## Reproduce the results

The [stock Vulkan replay](../tests/validation/bim_coordination_runtime_regression.py)
generates the millimetre IFC fixture, captures the image above in
`witness/frame.png`, checks a 0.064 m³ intersection, reopens a saved review
and verifies the BCF archive and a cancelled run. Use a Release build with
Khronos validation installed. Replace the build folder if necessary.

```powershell
$build = "out/build/windows-release"
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
$env:CONTAINER_RUN_GPU_BIM_COORDINATION = '1'
ctest --test-dir $build -C Release --output-on-failure --no-tests=error `
    -R '^(bim_coordination_tests|bcf_coordination_tests|bim_coordination_gpu_regression)$'
```

The [two-source Windows replay](../tests/validation/bim_ifc_federation_windows_runtime_regression.py)
links a separate test executable against the Release objects. From a Visual
Studio developer shell with a Ninja build, run the following command.

```powershell
python -B tests/validation/bim_ifc_federation_windows_runtime_regression.py `
    --build-dir $build --output-dir build/coordination-evidence `
    --coordination-history-only --validation-layer-dir "$env:VULKAN_SDK/Bin"
```

The architectural wall and one structural beam share a GlobalId. In the revised
model the beam moves from STEP #27 to #57. Its intersection changes from
0.0625 to 0.046875 m³, which flags the old acceptance for review. The exported
`history/comparison.json` contains one finding in each of the four states.
One revised beam has too few triangles for a closed solid. The test checks
that its finding stays unverified, the linked BCF attachment survives and
neither cancellation nor a missing discipline silently clears the backlog.
