# Compare IFC revisions

1. Open the earlier IFC and find **Model Compare** under **BIM inspection** in
   Scene Controls. Choose **Capture baseline**.
2. Choose **Load revised IFC…** and open the newer file. Set the **Length
   tolerance** in millimetres and optionally enter an exact property set name.
   Leave the property field blank to include all named sets.
3. Choose **Compare**, then select a finding to read its before and after values.
   **Frame finding** fits both versions in the viewport. It switches from a
   manually selected glTF camera to the viewport camera. Deactivate a render
   setup that supplies the authored camera, or exit an active camera preview,
   before framing. **Before**, **After**, and **Both** change the overlay
   without moving the camera. Amber marks the baseline and cyan marks the revision.
4. Enable **Isolate finding** to hide unrelated BIM geometry. Select **Before**
   to see the baseline wireframe alone. **After** and **Both** can also show the
   revised element's shaded geometry, subject to the current visibility filters.
   **Close overlay** restores the regular viewport and keeps the findings.
5. Enter a local `.json` path and choose **Export JSON**. The report records
   both source paths with SHA-256 and byte size, the tolerances, and the
   element identities and values for each finding. Keep both IFC files to
   reproduce the comparison.

The default length tolerance is 1 mm, with a 0.01° rotation tolerance. Placement
and shape lengths are normalized to metres, and named property sets are
compared using their authored values. The comparison uses unique IFC GlobalId
values. Duplicate or missing IDs are reported as ambiguous. STEP entity numbers
are included as file-local references. Placement, local tessellated shape, and
properties are evaluated independently. A moved element may also have different
world bounds. Triangle ordering and winding alone produce no shape finding.
Different tessellations of the same analytic surface can produce a shape finding.

Both files need a shared IFC coordinate frame. The comparison can use supported
IFC4 map conversion metadata when both revisions declare the same coordinate
reference. Files without a declared map conversion are compared in their
engineering coordinates. For projects that were registered independently,
align the IFC files in the authoring application first.

The baseline is held for the current editor session and survives loading the
revised IFC. The importer checks the exact source bytes against the loaded
revision. If the IFC changed on disk after it was opened, reload it before
capturing or comparing. A revision supports up to 128 MiB of STEP data, 250,000
products, and two million occurrence triangles. Shape checks report unavailable
geometry when the importer cannot produce comparable tessellation. The viewport
preview supports up to 100,000 triangles per side for the selected product.
