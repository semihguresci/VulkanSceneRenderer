# IFC quantity takeoff

Open **View → IFC quantity takeoff** to total one authored length, area,
volume or count across native STEP `.ifc` products. Select a group to inspect
the measurements behind its total. The panel also opens from **BIM →
Schedules and Quantities → Open IFC quantity takeoff**.

The schedule tables below that button count drawable rows and estimate
bounding-box area and volume in renderer units (`u²`, `u³`). The takeoff
reads the IFC quantities directly. A missing value stays missing, regardless
of the product's visible geometry or level of detail.

## Try two walls with the same GlobalId

1. In **View → IFC Sources**, use **Browse IFC…** to add
   [wall-m.ifc](../tests/fixtures/ifc-takeoff/wall-m.ifc) and then
   [wall-mm.ifc](../tests/fixtures/ifc-takeoff/wall-mm.ifc). Both files
   describe a 4 m × 3 m × 0.2 m wall with a 1 m × 2 m opening.
2. Open **IFC quantity takeoff** and let the source scan finish. Select
   **Qto_WallBaseQuantities / NetVolume**, group by **IFC class** and
   leave the product filter empty. Choose **Compute takeoff**.
3. Select the **IFCWALL** group. Expect two included products and **4 m³**
   in total. Both walls use STEP ID `#40` and the same GlobalId. Their
   source keys distinguish them. Each wall counts once across its two meshes.
4. Expand **Quantity and scope**, select **GrossVolume** in the same set
   and choose **Recompute**.
   The gross total is **4.8 m³**. The opening explains the difference.

| Input | Authored net volume | Canonical net volume |
| --- | ---: | ---: |
| `wall-m.ifc` | 2 m³ | 2 m³ |
| `wall-mm.ifc` | 2,000,000,000 mm³ | 2 m³ |

## Choose the scope and check coverage

Group by **Source**, **IFC class**, **Object type** or **Storey**. The
filter searches source key, STEP ID, GlobalId, class, type, storey and
product name, ignoring ASCII letter case. To restrict the scope further,
pick a product in the viewport and choose **Add picked product**. Repeat
for additional picks. **Use all products** clears the picks and keeps the
filter. Choose **Recompute** after changing the definition.

Verified hidden and unplaced IFC sources still contribute. Select a product
row to locate it in the viewport. If it has no drawable geometry, check
visibility and placement under [IFC Sources](ifc-import.md#review-several-ifc-disciplines-together).
Hover over a row for its diagnostic or the original value and unit source. Expand **Verified input revisions** to see byte counts and SHA-256
digests.

| Status | Meaning |
| --- | --- |
| Included | The exact set, name and dimension have one usable value. Zero counts as a value. |
| Missing | The product lacks the requested authored quantity. |
| Invalid | A declaration is ambiguous, has an incompatible dimension or lacks a usable value or unit. |
| Excluded | The product falls outside the picks or text filter. |
| Unresolved | A previously recorded occurrence has no unique current match. |

Only included products contribute to totals. A group with none shows
**Unavailable**. A partial scope means an input source is unavailable.
Resolve that source before exporting a report.

## Save and reopen

Save a standalone review with **File → Save Project As** (`.vsrproject`
v15 or later). For several sources use **View → IFC Sources → Federation workspace →
Save workspace** (`.vsrfederation` v13 or later). Adding
[named coordination checks](bim-coordination.md) alongside the takeoff
selects project v16 or workspace v14. Each document stores one takeoff
[definition, input revisions and occurrence history](review-project-format.md#ifc-quantity-takeoff).
Keep the IFC files with the document so the editor can rebuild the table.

When a source changes, inspect **Stale takeoff → Saved product references**.
Reload or relink the source and recompute the saved scope before editing it.
Across revisions the editor requires a unique GlobalId match in the same
source. A reused STEP number alone cannot restore a pick. Review unresolved
products before relying on the new total. **Clear takeoff** removes the
saved definition and references after confirmation. Save the document to
keep the change.

## Export and verify

Under **Export verified report**, enter a new destination without its
extension or choose **Browse folder**. **Save CSV** and **Save JSON** add
the extension and preserve existing files. The editor rechecks the input
fingerprints before export. Keep the report to preserve the unrounded
values from that revision.

Both formats carry the definition, source fingerprints, units, coverage,
group totals and product contributions. CSV uses `recordType` values
`summary`, `group` and `contribution`. The summary's `definition` and
`sources` cells contain JSON. Text that resembles a spreadsheet formula
gets a leading apostrophe in CSV. JSON preserves the original text and
uses zero-based indices into `contributions` for each group's members.

To check an exported `ifc-takeoff.json`, sum the included contributions once
and compare against the report's numeric tolerances.

```python
import json
import math
from pathlib import Path

report = json.loads(Path("ifc-takeoff.json").read_bytes())
assert report["schema"] == "container.bim-takeoff" and report["version"] == 1
values = [row["canonicalValue"] for row in report["contributions"]
          if row["status"] == "included"]
assert len(values) == report["coverage"]["included"]
if values:
    assert math.isclose(math.fsum(values), report["canonicalTotal"],
                        rel_tol=report["relativeTolerance"],
                        abs_tol=report["absoluteTolerance"])
else:
    assert report["canonicalTotal"] is None
```

## Supported quantities

The [STEP reader](../src/geometry/IfcQuantity.cpp) reads scalar quantities
in `IfcElementQuantity` sets for `IFC2X3`, `IFC2X3_TC1`, `IFC4`,
`IFC4_ADD2_TC1` and `IFC4X3_ADD2`.
A product declaration overrides the same set
and name inherited from its type. Nested complex quantities use a dotted
set path. In each path segment, `\.` escapes a literal dot and `\\` escapes a
backslash. Explicit quantity units take precedence over project units for
that dimension. Supported SI and conversion-based units resolve to `m`,
`m2` or `m3`. Counts are dimensionless. The reader does not infer a
missing volume unit from a length unit.

The reader uses direct storey containment. It skips unquantified openings
and unrepresented spatial containers without quantities. It checks up to
64 nested quantity levels, 16 unit levels and eight million relationship
and quantity visits per source. A failed traversal produces a diagnostic
instead of a partial total.

IFCX, dotBIM, pricing, formulas and material-layer breakdowns are outside
this workflow. See the [wall and unit tests](../tests/geometry/ifc_quantity_tests.cpp)
and [aggregation and export tests](../tests/utility/bim_takeoff_tests.cpp).

## Run the native regression

In a Windows desktop build with tests enabled, run the following in
PowerShell. Set `$build` to the build directory with the Release renderer.
The test requires Vulkan and the Khronos validation layer.

```powershell
$env:CONTAINER_RUN_GPU_BIM_TAKEOFF = '1'
ctest --test-dir $build -C Release -R '^bim_takeoff_gpu_regression$' -V
```

The test selects the split wall, saves and reopens a review, and checks
that a same-size edit to a copy of the IFC invalidates the takeoff. The
test log gives the directory containing PNGs, telemetry and `report.json`.
