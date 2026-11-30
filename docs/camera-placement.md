# Compare calibrated camera positions

Open a directly loaded glTF or GLB assembly in the editor and choose
**View → Camera Placement**. Use Lit Deferred raster at native resolution,
with 1× MSAA and TAA disabled. This preview uses the same opaque and alpha-mask
triangle passes as [calibrated glTF capture](sensor-camera-datasets.md#capture-a-labelled-gltf-assembly).

1. In **Files**, open the assembly's glTF sensor label sidecar. Use
   `--write-sensor-gltf-labels` to create one and assign named classes and
   instance IDs before opening it.
2. In **3D overview**, position the perspective viewport and choose
   **Add viewport camera**. Repeat from a second position, or use
   **Add authored camera…** to copy an active glTF perspective camera.
   **Calibration** edits the candidate's name, pinhole intrinsics, and near and
   far distances. Use a new viewport candidate to try a different pose.
3. Select the labelled targets. The overview marks the selected occurrences
   and shows each candidate's calibrated viewing volume. Choose **Camera
   image** to see the selected view through the main renderer, or return to
   **3D overview** for the saved editor viewpoint.
4. Select a candidate and choose **Evaluate visibility**. Repeat for the
   other candidates to compare their counts in the same panel. Rendered
   counts cover the full framebuffer. Docked controls can cover a part of
   the displayed image, and the framebuffer dimensions determine the
   evaluated pixel grid. If the calibrated image size differs, focal lengths
   and principal point coordinates scale in each dimension to preserve the
   image rays. Evaluate again after resizing or changing the scene.

## Read visibility results

The **Pixels** column counts exact instance ID samples from the calibrated
raster after depth testing at pixel centres. Repeated glTF occurrences retain
their individual IDs across triangles, camera views and captures. An unlabelled
opaque surface can still hide a target and supply occlusion depth.

| Result | Evidence |
| --- | --- |
| Visible | At least one rendered pixel carries the target instance ID. The count can fall when only part of the target is visible. |
| Outside range | The target geometry misses the calibrated near and far depth interval. |
| Out of frame | The in-range target geometry falls outside the image rays. |
| Occluded | The target has zero labelled pixels, at least four candidate pixel centres, and a closer valid depth sample at every potential centre. |
| Ambiguous | Available evidence leaves a boundary case open. Causes include a small or grazing projection, a depth tie or missing sample, hidden geometry, and the geometry analysis limit. |

Depth is positive distance along the optical axis. To classify occlusion,
the nearest rendered surface must be closer than the target by more than
0.1 mm or 20 parts per million of target depth, whichever is greater. A zero
pixel count alone leaves the target's visibility unresolved.

## Save and capture

In **Files**, save the camera placement recipe to JSON. It stores the named
candidate poses and calibrations, selected instance IDs, and the canonical
label-map SHA-256. Reopen it against the same glTF source and labels to
continue the comparison. Stored `worldFromCamera` matrices use column-major
REP-103 metres, with camera axes +X right, +Y up and −Z forward.

Select a candidate and use **Export camera spec** to write a
`container.sensor-camera` file. The export uses the evaluated framebuffer
calibration when available and can be passed directly to `--sensor-camera`.
Use the same asset, scene, import scale, variant, and label sidecar for a
matching capture. If you edit the geometry or materials, save the updated
asset and refresh its label map before capturing it from the CLI.
`--sensor-output` takes a new directory.

```powershell
& $renderer --model assembly.gltf --sensor-camera clear-camera.json `
    --sensor-gltf-labels assembly-labels.json --sensor-output out/clear-camera `
    --render-technique deferred-raster --msaa 1 --no-taa
```

The project-owned Windows replay opens the docked tool with native input and
compares the clear and occluded views against exported EXR instance planes.
Run it in the Visual Studio developer shell with a Ninja Release build and
the Vulkan validation layer available.

```powershell
python -B tests/validation/camera_placement_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/camera-placement-proof
```
